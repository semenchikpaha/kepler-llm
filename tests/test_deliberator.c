// test_deliberator — deterministic deliberator policy: presence detection,
// nearest/all speaker routing, direct microphone capture and contact actions.
#include "deliberator.h"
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

static int add_sensor(SensorRegistry *r, const char *kind, const char *alias,
                      const char *zone, const char *priv, int muted,
                      char *err, size_t cap) {
    SensorInfo s = {0};
    snprintf(s.kind, sizeof s.kind, "%s", kind);
    snprintf(s.alias, sizeof s.alias, "%s", alias);
    snprintf(s.zone, sizeof s.zone, "%s", zone);
    if (priv) snprintf(s.private_zones, sizeof s.private_zones, "%s", priv);
    s.muted = muted;
    return sensor_add(r, &s, err, cap);
}

static void make_ev(const SensorRegistry *reg, int idx, const char *modality,
                    const char *type, float conf, const char *zone,
                    long long wall, const char *detail, SensorEvent *ev) {
    memset(ev, 0, sizeof *ev);
    sensor_event_init(ev, &reg->sensors[idx], modality, type, conf);
    if (zone) snprintf(ev->zone, sizeof ev->zone, "%s", zone);
    ev->wall_ms = wall;
    ev->mono_ms = wall;
    if (detail) snprintf(ev->detail, sizeof ev->detail, "%s", detail);
}

typedef struct {
    int speaks;
    int mics;
    int messages;
    int calls;
    char log[1024];
} HookLog;

static void log_add(HookLog *h, const char *s) {
    size_t n = strlen(h->log);
    snprintf(h->log + n, sizeof h->log - n, "%s;", s);
}

static int h_speak(const char *speaker, const char *text, void *ctx) {
    (void)text;
    HookLog *h = (HookLog *)ctx;
    h->speaks++;
    char line[96];
    snprintf(line, sizeof line, "speak:%s", speaker);
    log_add(h, line);
    return 0;
}

static int h_mic(const char *mic, int seconds, void *ctx) {
    HookLog *h = (HookLog *)ctx;
    h->mics++;
    char line[96];
    snprintf(line, sizeof line, "mic:%s:%d", mic, seconds);
    log_add(h, line);
    return 0;
}

static int h_notify(int is_call, const char *target, const char *text,
                    void *ctx) {
    (void)text;
    HookLog *h = (HookLog *)ctx;
    if (is_call) h->calls++;
    else h->messages++;
    char line[96];
    snprintf(line, sizeof line, "%s:%s", is_call ? "call" : "msg", target);
    log_add(h, line);
    return 0;
}

static int h_fail_speak(const char *speaker, const char *text, void *ctx) {
    (void)speaker; (void)text; (void)ctx;
    return -1;
}

static int find_spk(const DeliberatorDecision *d, const char *alias) {
    for (int i = 0; i < d->nspeakers; i++)
        if (!strcmp(d->speakers[i], alias)) return 1;
    return 0;
}

int main(void) {
    char err[256] = "";
    SensorRegistry reg;
    memset(&reg, 0, sizeof reg);
    int i_kspk = add_sensor(&reg, "speaker", "kitchen-spk", "kitchen", NULL, 0,
                            err, sizeof err);
    int i_kmk = add_sensor(&reg, "mic", "kitchen-mic", "kitchen", NULL, 0, err,
                           sizeof err);
    int i_kcam = add_sensor(&reg, "camera", "kitchen-cam", "kitchen", NULL, 0,
                            err, sizeof err);
    int i_hspk = add_sensor(&reg, "speaker", "hall-spk", "hall", NULL, 0, err,
                            sizeof err);
    int i_hmk = add_sensor(&reg, "mic", "hall-mic", "hall", NULL, 0, err,
                           sizeof err);
    int i_hcam = add_sensor(&reg, "camera", "hall-cam", "hall", NULL, 0, err,
                            sizeof err);
    int i_bspk = add_sensor(&reg, "speaker", "bed-spk", "bedroom", NULL, 1, err,
                            sizeof err);
    int i_bmk = add_sensor(&reg, "mic", "bed-mic", "bedroom", "bedroom", 0,
                           err, sizeof err);
    int i_acam = add_sensor(&reg, "camera", "attic-cam", "attic", NULL, 0, err,
                            sizeof err);
    check(i_kspk >= 0 && i_kmk >= 0 && i_kcam >= 0 && i_hspk >= 0 &&
              i_hmk >= 0 && i_hcam >= 0 && i_bspk >= 0 && i_bmk >= 0 &&
              i_acam >= 0 && sensor_zone_link(&reg, "kitchen", "hall") == 0 &&
              sensor_zone_link(&reg, "hall", "attic") == 0,
          "deliberator registry with speakers/mics/zones built");

    long long t0 = 1700000100000LL;
    SensorEvent root, person;
    make_ev(&reg, i_kcam, "contact", "water", 0.9f, "kitchen", t0,
            "water on kitchen floor", &root);
    snprintf(root.event_id, sizeof root.event_id, "evt-water");

    SentinelEscalation esc;
    memset(&esc, 0, sizeof esc);
    DeliberatorPolicy pol;
    deliberator_policy_default(&pol);
    pol.mic_capture_sec = 6;
    DeliberatorDecision dec;

    // ---- no user: all speakers + call and message -------------------------
    snprintf(esc.escalation_id, sizeof esc.escalation_id, "esc-1");
    snprintf(esc.root_event_id, sizeof esc.root_event_id, "%s", root.event_id);
    snprintf(esc.category, sizeof esc.category, "water");
    esc.severity = 2;
    snprintf(esc.reason, sizeof esc.reason, "water/leak requires verification");
    esc.created_ms = t0;
    esc.window[0] = root;
    esc.window_count = 1;
    check(deliberator_decide(&reg, &esc, NULL, t0, &pol, &dec, err,
                             sizeof err) == 0 &&
              dec.notify == 1 && dec.severity == 2 &&
              !dec.user_found && dec.user_source == DELIB_USER_NONE &&
              dec.speaker_scope == DELIB_SPEAK_ALL && dec.nspeakers == 2 &&
              find_spk(&dec, "kitchen-spk") && find_spk(&dec, "hall-spk") &&
              !find_spk(&dec, "bed-spk") && !dec.mic_capture &&
              dec.contact_call == 1 && dec.contact_message == 1 &&
              !strcmp(dec.contact_target, "owner") &&
              strstr(dec.message, "[critical] water") &&
              strstr(dec.message, "kitchen"),
          "no user: all available speakers and call+message, muted skipped");

    // ---- user in window in same zone: nearest speaker + direct mic --------
    make_ev(&reg, i_kcam, "video", "person", 0.87f, "kitchen", t0 + 500,
            "owner seen in kitchen", &person);
    snprintf(person.event_id, sizeof person.event_id, "evt-person");
    esc.window[1] = person;
    esc.window_count = 2;
    check(deliberator_decide(&reg, &esc, NULL, t0 + 500, &pol, &dec, err,
                             sizeof err) == 0 &&
              dec.user_found && dec.user_source == DELIB_USER_WINDOW &&
              dec.speaker_scope == DELIB_SPEAK_NEAREST &&
              dec.nspeakers == 1 && !strcmp(dec.speaker, "kitchen-spk") &&
              dec.mic_capture == 1 && !strcmp(dec.mic, "kitchen-mic") &&
              dec.mic_seconds == 6 && dec.contact_call == 0 &&
              dec.contact_message == 0,
          "person in same zone: nearest speaker and direct microphone only");

    // ---- user in hall: same-zone hall speaker and mic ---------------------
    make_ev(&reg, i_hcam, "video", "person", 0.82f, "hall", t0 + 700,
            "owner seen in hall", &person);
    snprintf(person.event_id, sizeof person.event_id, "evt-person-hall");
    esc.window[1] = person;
    esc.window_count = 2;
    check(deliberator_decide(&reg, &esc, NULL, t0 + 700, &pol, &dec, err,
                             sizeof err) == 0 &&
              dec.user_found && !strcmp(dec.speaker, "hall-spk") &&
              dec.mic_capture && !strcmp(dec.mic, "hall-mic"),
          "person in hall: hall speaker and hall microphone selected");

    // ---- user in attic without local audio falls back to adjacent hall ----
    SensorEvent attic;
    make_ev(&reg, i_acam, "video", "face", 0.8f, "attic", t0 + 900,
            "owner seen in attic", &attic);
    snprintf(attic.event_id, sizeof attic.event_id, "evt-attic");
    esc.window[0] = attic;
    esc.root_event_id[0] = 0;
    esc.window_count = 1;
    check(deliberator_decide(&reg, &esc, NULL, t0 + 900, &pol, &dec, err,
                             sizeof err) == 0 &&
              dec.user_found && !strcmp(dec.speaker, "hall-spk") &&
              dec.mic_capture && !strcmp(dec.mic, "hall-mic"),
          "user in attic falls back to adjacent-zone speaker and mic");

    // ---- create a room with no adjacent speaker/mic: all speakers fallback -
    int i_gcam = add_sensor(&reg, "camera", "garage-cam", "garage", NULL, 0,
                            err, sizeof err);
    SensorEvent garage;
    make_ev(&reg, i_gcam, "video", "person", 0.9f, "garage", t0 + 1000,
            "person in garage", &garage);
    snprintf(garage.event_id, sizeof garage.event_id, "evt-garage");
    esc.window[0] = garage;
    esc.window_count = 1;
    check(deliberator_decide(&reg, &esc, NULL, t0 + 1000, &pol, &dec, err,
                             sizeof err) == 0 &&
              dec.user_found && dec.speaker_scope == DELIB_SPEAK_ALL &&
              dec.nspeakers == 2 && !dec.mic_capture &&
              dec.contact_call == 0,
          "user found with no local audio falls back to all speakers");

    // ---- private-zone person event is not a user --------------------------
    SensorEvent bed;
    make_ev(&reg, i_bmk, "video", "person", 0.9f, "bedroom", t0 + 1100,
            "bedroom private", &bed);
    snprintf(bed.event_id, sizeof bed.event_id, "evt-bed");
    esc.window[0] = bed;
    esc.window_count = 1;
    check(deliberator_decide(&reg, &esc, NULL, t0 + 1100, &pol, &dec, err,
                             sizeof err) == 0 &&
              !dec.user_found && dec.speaker_scope == DELIB_SPEAK_ALL &&
              dec.contact_call && dec.contact_message &&
              !dec.mic_capture,
          "person event from private/muted zone does not count as found");

    // ---- fresh presence snapshot identifies user without window person ---
    esc.window[0] = root;
    esc.window_count = 1;
    PresenceSnapshot ps;
    memset(&ps, 0, sizeof ps);
    ps.nfaces = 1;
    ps.faces[0].known = 1;
    ps.faces[0].track = 3;
    snprintf(ps.faces[0].name, sizeof ps.faces[0].name, "Alice");
    ps.faces[0].score = 0.9f;
    snprintf(ps.camera.source, sizeof ps.camera.source, "kitchen-cam");
    ps.camera.active = 1;
    check(deliberator_decide(&reg, &esc, &ps, t0 + 1200, &pol, &dec, err,
                             sizeof err) == 0 &&
              dec.user_found && dec.user_source == DELIB_USER_PRESENCE &&
              !strcmp(dec.user_name, "Alice") &&
              dec.mic_capture && !strcmp(dec.mic, "kitchen-mic"),
          "fresh presence snapshot supplies user identity and zone");

    // ---- require_owner_match rejects another face -------------------------
    DeliberatorPolicy owner = pol;
    snprintf(owner.owner_name, sizeof owner.owner_name, "Bob");
    owner.require_owner_match = 1;
    check(deliberator_decide(&reg, &esc, &ps, t0 + 1200, &owner, &dec, err,
                             sizeof err) == 0 &&
              !dec.user_found && dec.contact_call && dec.contact_message,
          "strict owner match rejects unknown face and escalates contact");

    // identified fresh voice can identify the owner when no faces exist
    memset(&ps, 0, sizeof ps);
    ps.voice.speaking = 1;
    ps.voice.identified = 1;
    snprintf(ps.voice.name, sizeof ps.voice.name, "Bob");
    ps.voice.updated_ms = t0 + 1150;
    check(deliberator_decide(&reg, &esc, &ps, t0 + 1200, &owner, &dec, err,
                             sizeof err) == 0 &&
              dec.user_found && dec.user_source == DELIB_USER_PRESENCE &&
              !strcmp(dec.user_name, "Bob"),
          "fresh identified voice matches owner");
    ps.voice.updated_ms = t0 - 200000;
    check(deliberator_decide(&reg, &esc, &ps, t0 + 1200, &owner, &dec, err,
                             sizeof err) == 0 &&
              !dec.user_found,
          "stale voice presence is ignored");

    // ---- execution hooks: user present --------------------------------
    HookLog log;
    memset(&log, 0, sizeof log);
    DeliberatorHooks hooks = { h_speak, h_mic, h_notify };
    DeliberatorReport rep;
    esc.window[0] = root;
    esc.window[1] = person; // hall person from earlier
    esc.window_count = 2;
    check(deliberator_execute(&reg, &esc, NULL, t0 + 700, &pol, &hooks, &log,
                              &dec, &rep, err, sizeof err) == 0 &&
              rep.spoken == 1 && rep.mic_started == 1 && rep.messages == 0 &&
              rep.calls == 0 && rep.failures == 0 && log.speaks == 1 &&
              log.mics == 1 && log.messages == 0 && log.calls == 0 &&
              !strcmp(log.log, "speak:hall-spk;mic:hall-mic:6;"),
          "execute with user present speaks nearest and starts direct mic");

    // ---- execution hooks: no user -------------------------------------
    memset(&log, 0, sizeof log);
    esc.window[0] = root;
    esc.window_count = 1;
    check(deliberator_execute(&reg, &esc, NULL, t0 + 700, &pol, &hooks, &log,
                              &dec, &rep, err, sizeof err) == 0 &&
              rep.spoken == 2 && rep.mic_started == 0 && rep.messages == 1 &&
              rep.calls == 1 && rep.failures == 0 && log.speaks == 2 &&
              log.mics == 0 && log.messages == 1 && log.calls == 1 &&
              strstr(log.log, "speak:kitchen-spk") &&
              strstr(log.log, "speak:hall-spk") &&
              strstr(log.log, "msg:owner") && strstr(log.log, "call:owner"),
          "execute without user speaks all, sends message and places call");

    // ---- hook failures are reported -----------------------------------
    memset(&log, 0, sizeof log);
    DeliberatorHooks bad = { h_fail_speak, NULL, NULL };
    check(deliberator_execute(&reg, &esc, NULL, t0 + 700, &pol, &bad, &log,
                              &dec, &rep, err, sizeof err) < 0 &&
              rep.failures == 2 && strlen(err) > 0,
          "failing speakers are counted and reported");

    // ---- escalation note for prompt -----------------------------------
    char note[2048];
    esc.window[0] = root;
    esc.window[1] = person;
    esc.window_count = 2;
    int nr = deliberator_escalation_note(&reg, &esc, note, sizeof note);
    check(nr > 0 && strstr(note, "ESCALATION water sev=2") &&
              strstr(note, "kitchen") && strstr(note, "hall") &&
              strstr(note, "camera"),
          "escalation note lists source-tagged events for prompt");

    check(deliberator_decide(NULL, &esc, NULL, t0, &pol, &dec, err,
                             sizeof err) < 0 && err[0],
          "invalid arguments are rejected with an error");

    printf("%s (%d failure%s)\n", fails ? "FAILED" : "PASSED", fails,
           fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
