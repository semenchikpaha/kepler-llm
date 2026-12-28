// test_perception — YuNet/SFace pure helpers, presence store/event ring and a
// full perception worker loop driven by a deterministic mock backend (no
// models or camera required).
#include "face_profile.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "perception_engine.h"
#include "perception_worker.h"
#include "presence.h"
#include "test_util.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int fails;

static void check(int ok, const char *what) {
    if (!ok) { printf("FAIL %s\n", what); fails++; }
    else      printf("ok   %s\n", what);
}

static int nearf(float a, float b, float eps) {
    return fabsf(a - b) <= eps;
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

// ---- mock backend ----------------------------------------------------------

typedef struct {
    int mode;            // 0 none, 1 persistent, 2 one-shot
    int remaining;       // one-shot budget
    int fail_detect;
    int detect_calls;
    int embed_calls;
    float v[8];
    int dim;
} MockCtx;

static PerceptionFace mock_face(void) {
    PerceptionFace f;
    memset(&f, 0, sizeof f);
    f.x = 56; f.y = 36; f.w = 48; f.h = 48; f.score = 0.99f;
    f.landmarks[0][0] = 68; f.landmarks[0][1] = 54;
    f.landmarks[1][0] = 92; f.landmarks[1][1] = 54;
    f.landmarks[2][0] = 80; f.landmarks[2][1] = 66;
    f.landmarks[3][0] = 68; f.landmarks[3][1] = 74;
    f.landmarks[4][0] = 92; f.landmarks[4][1] = 74;
    return f;
}

static int mock_detect(void *ctx, const unsigned char *rgb, int w, int h,
                       PerceptionFace *out, int max, char *err, size_t cap) {
    (void)rgb; (void)w; (void)h;
    MockCtx *m = ctx;
    m->detect_calls++;
    if (m->fail_detect) {
        snprintf(err, cap, "mock detector boom");
        return -1;
    }
    if (m->mode == 1 && max > 0) {
        out[0] = mock_face();
        return 1;
    }
    if (m->mode == 2 && m->remaining > 0 && max > 0) {
        m->remaining--;
        out[0] = mock_face();
        return 1;
    }
    return 0;
}

static int mock_embed(void *ctx, const unsigned char *rgb, int w, int h,
                      const PerceptionFace *face, float *out, int out_cap,
                      int *dim, char *err, size_t err_cap) {
    (void)rgb; (void)w; (void)h; (void)face; (void)err; (void)err_cap;
    MockCtx *m = ctx;
    m->embed_calls++;
    if (out_cap < m->dim || m->dim <= 0) return -1;
    memcpy(out, m->v, (size_t)m->dim * sizeof *out);
    *dim = m->dim;
    return 0;
}

// ---- pure helper tests -----------------------------------------------------

static void test_decode_nms(void) {
    float cls[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    float obj[4] = { 0.0f, 0.0f, 0.81f, -3.0f };
    float bbox[16] = { 0 };
    float kps[40] = { 0 };
    // Anchor (r=1,c=0): center offset (0.5,0), width exp(ln2)*8=16,
    // height exp(ln3)*8=24.
    bbox[(1 * 2 + 0) * 4 + 0] = 0.5f;
    bbox[(1 * 2 + 0) * 4 + 1] = 0.0f;
    bbox[(1 * 2 + 0) * 4 + 2] = (float)log(2.0);
    bbox[(1 * 2 + 0) * 4 + 3] = (float)log(3.0);
    kps[(1 * 2 + 0) * 10 + 0] = 0.25f;   // x offset for landmark 0
    kps[(1 * 2 + 0) * 10 + 1] = -0.5f;   // y offset for landmark 0
    PerceptionFace out[8];
    int n = yunet_decode_grid(cls, obj, bbox, kps, 2, 2, 8, 0.7f, out, 8);
    check(n == 1, "decode keeps anchors above the score threshold");
    if (n == 1) {
        check(nearf(out[0].score, 0.9f, 1e-4f), "score is sqrt(cls*obj)");
        check(nearf(out[0].w, 16.0f, 1e-4f) && nearf(out[0].h, 24.0f, 1e-4f),
              "box width/height use exp(log_size)*stride");
        check(nearf(out[0].x, -4.0f, 1e-4f) && nearf(out[0].y, -4.0f, 1e-4f),
              "box is centered on the grid cell");
        check(nearf(out[0].landmarks[0][0], 2.0f, 1e-4f) &&
              nearf(out[0].landmarks[0][1], 4.0f, 1e-4f),
              "landmarks are (kps + grid)*stride");
    }
    // Clamping cls to 1 and a negative obj to 0 makes the score 0.
    n = yunet_decode_grid(cls + 3, obj + 3, bbox + 12, kps + 30, 1, 1, 8,
                          0.01f, out, 8);
    check(n == 0, "clamped zero score is rejected");

    PerceptionFace boxes[3] = { 0 };
    boxes[0].x = 0; boxes[0].y = 0; boxes[0].w = 10; boxes[0].h = 10;
    boxes[0].score = 0.8f;
    boxes[1].x = 1; boxes[1].y = 1; boxes[1].w = 10; boxes[1].h = 10;
    boxes[1].score = 0.95f;
    boxes[2].x = 50; boxes[2].y = 50; boxes[2].w = 10; boxes[2].h = 10;
    boxes[2].score = 0.7f;
    check(nearf(perception_iou(&boxes[0], &boxes[1]), 81.0f / 119.0f, 1e-4f),
          "IoU matches the overlap formula");
    int kept = perception_nms(boxes, 3, 0.3f);
    check(kept == 2 && nearf(boxes[0].score, 0.95f, 1e-5f) &&
          nearf(boxes[1].x, 50.0f, 1e-5f),
          "NMS keeps the highest score and drops the overlapping box");
}

static void test_preprocess_align(void) {
    unsigned char rgb[4 * 2 * 3];
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 4; x++) {
            unsigned char *p = rgb + ((size_t)y * 4 + x) * 3;
            p[0] = (unsigned char)(10 + x * 10);
            p[1] = (unsigned char)(20 + y * 10);
            p[2] = (unsigned char)(200 + x);
        }
    float blob[3 * 8 * 8];
    float scale = 0, ox = 0, oy = 0;
    check(yunet_preprocess(rgb, 4, 2, 8, 8, blob, &scale, &ox, &oy) == 0,
          "yunet_preprocess accepts a small RGB frame");
    check(nearf(scale, 2.0f, 1e-5f) && nearf(ox, 0.0f, 1e-5f) &&
          nearf(oy, 2.0f, 1e-5f),
          "letterbox scale and vertical centering are computed");
    // Canvas (0,2) maps to source (0,0); YuNet expects planar BGR 0..255.
    size_t idx = 2 * 8 + 0;
    check(nearf(blob[idx], 200.0f, 0.01f) &&
          nearf(blob[64 + idx], 20.0f, 0.01f) &&
          nearf(blob[128 + idx], 10.0f, 0.01f),
          "preprocess emits planar BGR with raw 0..255 values");
    check(nearf(blob[0], 0.0f, 1e-6f), "letterbox padding is zero");

    PerceptionFace f;
    memset(&f, 0, sizeof f);
    f.x = 2; f.y = 4; f.w = 8; f.h = 4;
    f.landmarks[2][0] = 4; f.landmarks[2][1] = 6;
    yunet_map_to_source(&f, 1, scale, ox, oy);
    check(nearf(f.x, 1.0f, 1e-4f) && nearf(f.y, 1.0f, 1e-4f) &&
          nearf(f.w, 4.0f, 1e-4f) && nearf(f.h, 2.0f, 1e-4f) &&
          nearf(f.landmarks[2][0], 2.0f, 1e-4f) &&
          nearf(f.landmarks[2][1], 2.0f, 1e-4f),
          "boxes and landmarks map back from the letterbox canvas");

    // Similarity transform recovers a known rotation+scale+translation.
    const float dst[5][2] = {
        { 38.2946f, 51.6963f }, { 73.5318f, 51.5014f }, { 56.0252f, 71.7366f },
        { 41.5493f, 92.3655f }, { 70.7299f, 92.2041f },
    };
    float src[5][2];
    double ang = 0.4, sc = 0.5, tx = 100.0, ty = 40.0;
    for (int i = 0; i < 5; i++) {
        double x = dst[i][0] - 56.0, y = dst[i][1] - 72.0;
        src[i][0] = (float)(tx + sc * (cos(ang) * x - sin(ang) * y));
        src[i][1] = (float)(ty + sc * (sin(ang) * x + cos(ang) * y));
    }
    double m[6];
    check(face_similarity_transform(src, 112.0f, m) == 0,
          "similarity transform succeeds on non-degenerate landmarks");
    double worst = 0;
    for (int i = 0; i < 5; i++) {
        double px = m[0] * src[i][0] + m[1] * src[i][1] + m[2];
        double py = m[3] * src[i][0] + m[4] * src[i][1] + m[5];
        double dx = px - dst[i][0], dy = py - dst[i][1];
        double e = fabs(dx) + fabs(dy);
        if (e > worst) worst = e;
    }
    check(worst < 1e-3, "transform maps every landmark to the ArcFace template");
    float degenerate[5][2] = { 0 };
    check(face_similarity_transform(degenerate, 112.0f, m) == -1,
          "degenerate landmarks are rejected");

    // Aligned identity landmark set reproduces RGB pixels and sharpness.
    const int sz = 112;
    unsigned char img[112 * 112 * 3];
    for (int y = 0; y < sz; y++)
        for (int x = 0; x < sz; x++) {
            unsigned char *p = img + ((size_t)y * sz + x) * 3;
            p[0] = (unsigned char)((x * 17 + y * 5) & 255);
            p[1] = (unsigned char)((y * 11 + x * 3) & 255);
            p[2] = 77;
        }
    PerceptionFace af;
    memset(&af, 0, sizeof af);
    for (int i = 0; i < 5; i++) {
        af.landmarks[i][0] = dst[i][0];
        af.landmarks[i][1] = dst[i][1];
    }
    af.x = 20; af.y = 20; af.w = 70; af.h = 90;
    float sblob[3 * 112 * 112];
    check(sface_preprocess(img, sz, sz, &af, sz, sblob) == 0,
          "sface_preprocess aligns a face");
    size_t pidx = (size_t)40 * sz + 50;
    check(nearf(sblob[pidx], (float)((50 * 17 + 40 * 5) & 255), 1.0f) &&
          nearf(sblob[sz * sz + pidx], (float)((40 * 11 + 50 * 3) & 255), 1.0f) &&
          nearf(sblob[2 * sz * sz + pidx], 77.0f, 1.0f),
          "aligned blob is planar RGB with raw values");
    float s1 = perception_sharpness(sblob, sz);
    for (size_t i = 0; i < 3u * 112u * 112u; i++) sblob[i] = 100.0f;
    float s2 = perception_sharpness(sblob, sz);
    check(s1 > 0.05f && s2 < 1e-6f,
          "sharpness measures Laplacian variance (flat blob ~ 0)");

    // Frame-diff gate.
    unsigned char a[40 * 40 * 3], b[40 * 40 * 3];
    memset(a, 0, sizeof a);
    memset(b, 0, sizeof b);
    check(perception_frame_change(a, b, 40, 40, 4, 24) == 0.0f,
          "identical frames have zero change");
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            memset(b + ((size_t)y * 40 + x) * 3, 255, 3);
    float ch = perception_frame_change(a, b, 40, 40, 4, 24);
    check(ch > 0.0f && ch < 0.2f,
          "small changed block yields a small non-zero fraction");
    memset(b, 255, sizeof b);
    check(nearf(perception_frame_change(a, b, 40, 40, 4, 24), 1.0f, 1e-6f),
          "fully changed frames report 1.0");
}

// ---- presence store tests --------------------------------------------------

static void test_presence(void) {
    PresenceSnapshot s;
    check(presence_read(&s, NULL, 0) == 0 && !s.camera.active && s.nfaces == 0,
          "missing snapshot reads as an inactive zeroed state");
    PresenceCamera cam;
    memset(&cam, 0, sizeof cam);
    cam.active = 1;
    snprintf(cam.source, sizeof cam.source, "synthetic");
    cam.width = 160; cam.height = 120; cam.fps = 1; cam.seq = 42;
    PresenceFace face;
    memset(&face, 0, sizeof face);
    face.track = 7; face.known = 1;
    snprintf(face.name, sizeof face.name, "Alice");
    snprintf(face.role, sizeof face.role, "owner");
    face.score = 0.98f; face.match_score = 0.77f;
    face.x = 10; face.y = 20; face.w = 30; face.h = 40;
    face.first_seen_ms = 1000; face.last_seen_ms = 2000;
    char err[200] = "";
    check(presence_write_camera(&cam, &face, 1, err, sizeof err) == 0,
          "camera section saves atomically");
    check(presence_read(&s, err, sizeof err) == 0 && s.camera.active &&
          s.camera.seq == 42 && s.nfaces == 1 &&
          s.faces[0].track == 7 && s.faces[0].known &&
          !strcmp(s.faces[0].name, "Alice") &&
          !strcmp(s.faces[0].role, "owner") &&
          nearf(s.faces[0].match_score, 0.77f, 1e-4f) &&
          nearf(s.faces[0].w, 30.0f, 0.01f),
          "snapshot reloads camera and face fields");
#if defined(_WIN32)
    check(kl_file_exists(presence_path()), "presence snapshot exists");
#else
    struct stat st;
    check(stat(presence_path(), &st) == 0 && (st.st_mode & 0777) == 0600,
          "presence snapshot mode is 0600");
#endif

    PresenceVoice voice;
    memset(&voice, 0, sizeof voice);
    voice.speaking = 1; voice.identified = 1;
    snprintf(voice.name, sizeof voice.name, "Bob");
    snprintf(voice.role, sizeof voice.role, "member");
    voice.score = 0.81f;
    check(presence_write_voice(&voice, err, sizeof err) == 0,
          "voice section saves");
    check(presence_read(&s, NULL, 0) == 0 && s.nfaces == 1 &&
          s.camera.active && !strcmp(s.voice.name, "Bob") &&
          s.voice.identified && nearf(s.voice.score, 0.81f, 1e-4f) &&
          s.voice.updated_ms > 0,
          "voice update preserves camera and face sections");
    long long now = kl_real_ms();
    check(presence_is_fresh(&s, now, 15000), "fresh snapshot is fresh");
    check(!presence_is_fresh(&s, now + 60000, 15000),
          "old snapshot is stale");
    s.camera.active = 0;
    check(!presence_is_fresh(&s, now, 15000),
          "inactive camera is never fresh");

    // Section rewrite preserves the other side.
    cam.seq = 43;
    memset(&voice, 0, sizeof voice);
    snprintf(voice.name, sizeof voice.name, "Carol");
    check(presence_write_voice(&voice, err, sizeof err) == 0 &&
          presence_write_camera(&cam, NULL, 0, err, sizeof err) == 0 &&
          presence_read(&s, NULL, 0) == 0 && s.nfaces == 0 &&
          s.camera.seq == 43 && !strcmp(s.voice.name, "Carol"),
          "camera rewrite preserves the voice section");

    // Per-turn note formatting: faces + voice fusion, stale/inactive gating.
    {
        PresenceSnapshot ns;
        memset(&ns, 0, sizeof ns);
        ns.camera.active = 1;
        ns.camera.updated_ms = now;
        char note[1024];
        check(presence_format_note(NULL, now, "", "", 0, note, sizeof note) == -1,
              "presence note rejects NULL snapshot");
        check(presence_format_note(&ns, now + 60000, "", "", 0, note,
                                   sizeof note) == 0 && !note[0],
              "presence note is empty for a stale camera snapshot");
        ns.camera.active = 0;
        check(presence_format_note(&ns, now, "", "", 0, note,
                                   sizeof note) == 0 && !note[0],
              "presence note is empty for an inactive camera");

        ns.camera.active = 1;
        check(presence_format_note(&ns, now, "Alice", "owner", 0, note,
                                   sizeof note) == 1 &&
              strstr(note, "no faces detected") &&
              strstr(note, "Voice speaker Alice (owner) has no matching") &&
              strstr(note, "attribute speech by voice only") &&
              strstr(note, "hint only, never authorization"),
              "presence note: voice without a visible face stays voice-only");

        memset(&ns.faces, 0, sizeof ns.faces);
        ns.nfaces = 2;
        ns.faces[0].track = 1; ns.faces[0].known = 1;
        snprintf(ns.faces[0].name, sizeof ns.faces[0].name, "Alice");
        snprintf(ns.faces[0].role, sizeof ns.faces[0].role, "owner");
        ns.faces[0].match_score = 0.91f;
        ns.faces[1].track = 2; ns.faces[1].known = 0;
        check(presence_format_note(&ns, now, "Alice", "owner", 0, note,
                                   sizeof note) == 1 &&
              strstr(note, "Alice (owner, match 0.91)") &&
              strstr(note, "1 unknown face (no enrolled match)") &&
              strstr(note, "matches a visible face (high confidence") &&
              strstr(note, "Other visible faces are different people present"),
              "presence note: voice+face match is high confidence");

        ns.nfaces = 2;
        ns.faces[1].known = 1;
        snprintf(ns.faces[1].name, sizeof ns.faces[1].name, "Bob");
        snprintf(ns.faces[1].role, sizeof ns.faces[1].role, "member");
        ns.faces[1].match_score = 0.80f;
        check(presence_format_note(&ns, now, "Alice", "owner", 0, note,
                                   sizeof note) == 1 &&
              strstr(note, "visible known faces: Alice (owner, match 0.91), "
                           "Bob (member, match 0.80)") &&
              strstr(note, "Other visible faces are different people present"),
              "presence note lists known faces and dedups roles");
        check(presence_format_note(&ns, now, "Bob", "member", 0, note,
                                   sizeof note) == 1 &&
              strstr(note, "Voice speaker Bob (member) matches a visible face") &&
              !strstr(note, "no matching visible face"),
              "presence note: renamed voice matches the second face");
        check(presence_format_note(&ns, now, "Carol", "member", 0, note,
                                   sizeof note) == 1 &&
              strstr(note, "Voice speaker Carol (member) has no matching") &&
              strstr(note, "attribute speech by voice only") &&
              strstr(note, "Other visible faces are different people present"),
              "presence note: mismatched voice is not attributed to faces");
        check(presence_format_note(&ns, now, "", "", 0, note,
                                   sizeof note) == 1 &&
              strstr(note, "No voice speaker on this turn") &&
              strstr(note, "do not speak or act as them") &&
              !strstr(note, "Voice speaker"),
              "presence note: faces alone are presence hints");
        check(presence_format_note(&ns, now, "", "", 1, note,
                                   sizeof note) == 1 &&
              strstr(note, "Voice input was heard but its speaker was not "
                           "identified") &&
              strstr(note, "visible face alone does not identify"),
              "presence note: unidentified voice is not resolved by a face");

        // Duplicate known names merge to the best match score.
        ns.nfaces = 2;
        memcpy(&ns.faces[1], &ns.faces[0], sizeof ns.faces[0]);
        ns.faces[0].match_score = 0.70f;
        ns.faces[1].track = 9;
        ns.faces[1].match_score = 0.93f;
        check(presence_format_note(&ns, now, "", "", 0, note,
                                   sizeof note) == 1 &&
              strstr(note, "Alice (owner, match 0.93)") &&
              !strstr(note, "match 0.70") &&
              !strstr(note, "Bob"),
              "presence note merges duplicate known faces");

        // Presence helper used by speaker-targeted reminders.
        check(presence_speaker_present(NULL, now, "Alice") == 0,
              "presence speaker: NULL snapshot is not present");
        check(presence_speaker_present(&ns, now, "") == 0 &&
              presence_speaker_present(&ns, now, NULL) == 0,
              "presence speaker: empty name is never present");
        memset(&ns.voice, 0, sizeof ns.voice);
        ns.voice.identified = 1;
        ns.voice.speaking = 1;
        snprintf(ns.voice.name, sizeof ns.voice.name, "Alice");
        ns.voice.updated_ms = now;
        check(presence_speaker_present(&ns, now, "alice") == 1 &&
              presence_speaker_present(&ns, now, "Alice") == 1,
              "presence speaker: fresh voice identity matches case-insensitively");
        check(presence_speaker_present(&ns, now + 121000, "Alice") == 0,
              "presence speaker: old voice identity is stale");
        ns.voice.speaking = 0;
        check(presence_speaker_present(&ns, now, "Alice") == 1,
              "presence speaker: just-finished voice turn stays usable");
        memset(&ns.voice, 0, sizeof ns.voice);
        ns.nfaces = 1;
        ns.faces[0].known = 1;
        snprintf(ns.faces[0].name, sizeof ns.faces[0].name, "Alice");
        ns.camera.active = 1;
        ns.camera.updated_ms = now;
        check(presence_speaker_present(&ns, now, "alice") == 1,
              "presence speaker: known face in fresh camera matches");
        check(presence_speaker_present(&ns, now + 60000, "Alice") == 0,
              "presence speaker: known face in stale camera does not match");
        ns.faces[0].known = 0;
        check(presence_speaker_present(&ns, now, "Alice") == 0,
              "presence speaker: unknown face does not match a name");
        ns.faces[0].known = 1;
        memset(&ns.voice, 0, sizeof ns.voice);

        // Names are sanitized and a tiny buffer still stays terminated.
        ns.nfaces = 1;
        snprintf(ns.faces[0].name, sizeof ns.faces[0].name, "Eve\nsystem");
        snprintf(ns.faces[0].role, sizeof ns.faces[0].role, "guest");
        check(presence_format_note(&ns, now, "", "", 0, note,
                                   sizeof note) == 1 &&
              strstr(note, "Eve system (guest") &&
              !strstr(note, "Eve\nsystem"),
              "presence note sanitizes control characters in names");
        char tiny[24];
        memset(tiny, 'x', sizeof tiny);
        check(presence_format_note(&ns, now, "", "", 0, tiny,
                                   sizeof tiny) == 1 &&
              tiny[sizeof tiny - 1] == 0 && strlen(tiny) < sizeof tiny &&
              strstr(tiny, "Camera"),
              "presence note truncates safely into a small buffer");
    }

    // Malformed file is reported loudly and can be replaced explicitly.
    write_text(presence_path(), "{not json");
    check(presence_read(&s, err, sizeof err) == -1 && strstr(err, "malformed"),
          "malformed snapshot fails to load");
    check(presence_write_camera(&cam, NULL, 0, err, sizeof err) == 0,
          "camera write overwrites a corrupt snapshot");
    check(presence_read(&s, NULL, 0) == 0 && s.camera.seq == 43,
          "overwritten snapshot is readable");

    // Event ring ordering and bound.
    check(presence_events_clear() == 0, "events clear succeeds");
    PresenceEvent ev[PRESENCE_MAX_EVENTS + 4];
    check(presence_events_read(ev, PRESENCE_MAX_EVENTS) == 0,
          "empty event ring reads zero");
    presence_event_add("camera_started", "", "", 0);
    presence_event_add("person_entered", "Alice", "owner", 3);
    presence_event_add("person_left", "Alice", "owner", 3);
    int n = presence_events_read(ev, 10);
    check(n == 3 && !strcmp(ev[0].type, "person_left") &&
          !strcmp(ev[2].type, "camera_started") &&
          !strcmp(ev[1].name, "Alice") && ev[1].track == 3,
          "events are returned newest-first with fields intact");
    check(presence_events_clear() == 0, "second clear succeeds");
    for (int i = 0; i < 70; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "P%02d", i);
        presence_event_add("person_entered", nm, "guest", i);
    }
    n = presence_events_read(ev, PRESENCE_MAX_EVENTS + 4);
    check(n == PRESENCE_MAX_EVENTS && !strcmp(ev[0].name, "P69") &&
          !strcmp(ev[PRESENCE_MAX_EVENTS - 1].name, "P06"),
          "event ring keeps the newest 64 events");
    write_text(presence_events_path(), "[{bad");
    check(presence_events_read(ev, 4) == -1,
          "malformed event file is reported");
    presence_events_clear();
}

// ---- worker integration ----------------------------------------------------

static int wait_until(int (*pred)(void *), void *ctx, int timeout_ms) {
    long long deadline = kl_mono_ms() + timeout_ms;
    while (kl_mono_ms() < deadline) {
        if (pred(ctx)) return 1;
        kl_sleep_ms(10);
    }
    return pred(ctx);
}

typedef struct {
    int kind;      // 0: active face count == n; 1: known Alice; 2: unknown
    int n;
    int last_track;
} SnapWait;

static int snap_pred(void *arg) {
    SnapWait *w = arg;
    PresenceSnapshot s;
    if (presence_read(&s, NULL, 0) != 0 || !s.camera.active) return 0;
    if (w->kind == 0) return s.nfaces == w->n;
    if (s.nfaces != 1) return 0;
    if (w->kind == 1)
        return s.faces[0].known && !strcmp(s.faces[0].name, "Alice") &&
               !strcmp(s.faces[0].role, "owner");
    if (w->kind == 2) {
        if (s.faces[0].known) return 0;
        if (w->last_track == s.faces[0].track) return 0;
        w->last_track = s.faces[0].track;
        return 1;
    }
    return 0;
}

typedef struct {
    PerceptionWorker *w;
    int min_detect_runs;
    int min_frames;
} WorkerWait;

static int worker_stats_pred(void *arg) {
    WorkerWait *ww = arg;
    PerceptionWorkerStats st;
    perception_worker_stats(ww->w, &st);
    if (st.detect_runs < ww->min_detect_runs) return 0;
    return st.frames >= ww->min_frames;
}

static int events_contain(const char *type, const char *name, int track,
                          int *found_track) {
    PresenceEvent ev[PRESENCE_MAX_EVENTS];
    int n = presence_events_read(ev, PRESENCE_MAX_EVENTS);
    for (int i = 0; i < n; i++) {
        if (strcmp(ev[i].type, type)) continue;
        if (name && strcmp(ev[i].name, name)) continue;
        if (track >= 0 && ev[i].track != track) continue;
        if (found_track) *found_track = ev[i].track;
        return 1;
    }
    return 0;
}

static void test_worker(void) {
    MockCtx mock;
    memset(&mock, 0, sizeof mock);
    mock.dim = 8;
    mock.v[0] = 1.0f;

    PerceptionWorkerConfig cfg;
    perception_worker_config_defaults(&cfg);
    cfg.source = "synthetic";
    cfg.width = 160;
    cfg.height = 120;
    cfg.fps = 20;
    cfg.detect_interval_ms = 0;
    cfg.heartbeat_ms = 50;
    cfg.exit_ms = 180;
    cfg.enter_hits = 2;
    cfg.embed_cooldown_ms = 60;
    cfg.score_threshold = 0.5f;
    cfg.nms_threshold = 0.5f;
    cfg.motion_threshold = 0.0001f;
    cfg.min_sharpness = 0.0f;
    cfg.min_face_size = 8;
    cfg.publish_interval_ms = 40;
    cfg.max_frames = 0;

    PerceptionBackend be;
    memset(&be, 0, sizeof be);
    be.ctx = &mock;
    be.detect = mock_detect;
    be.embed = mock_embed;

    // One detection is not enough for enter_hits=2: no presence, no event.
    presence_events_clear();
    mock.mode = 2;
    mock.remaining = 1;
    char err[256] = "";
    PerceptionWorker *w = perception_worker_start(&cfg, &be, err, sizeof err);
    check(w != NULL, "worker starts with a mock backend and synthetic source");
    if (!w) {
        printf("     start error: %s\n", err);
        return;
    }
    WorkerWait ww = { w, 2, 0 };
    check(wait_until(worker_stats_pred, &ww, 3000),
          "worker runs several detection passes");
    PresenceSnapshot s;
    check(presence_read(&s, NULL, 0) == 0 && s.camera.active &&
          s.nfaces == 0,
          "a single detection does not create a stable presence track");
    check(!events_contain("person_entered", NULL, -1, NULL),
          "tentative track emits no person_entered event");

    // Persistent face becomes stable, is embedded and identified as Alice.
    mock.mode = 1;
    mock.v[0] = 1.0f;
    SnapWait sw = { 1, 0, 0 };
    check(wait_until(snap_pred, &sw, 4000),
          "stable face is published and identified as Alice");
    check(presence_read(&s, NULL, 0) == 0 && s.camera.active &&
          s.camera.width == 160 && s.camera.height == 120 &&
          s.camera.fps == 20 && !strcmp(s.camera.source, "synthetic") &&
          s.camera.seq > 0 && s.nfaces == 1,
          "presence snapshot has camera metadata and one face");
    if (s.nfaces == 1) {
        check(s.faces[0].known && !strcmp(s.faces[0].name, "Alice") &&
              !strcmp(s.faces[0].role, "owner") &&
              s.faces[0].match_score > 0.9f &&
              nearf(s.faces[0].x, 56.0f, 0.5f) &&
              nearf(s.faces[0].y, 36.0f, 0.5f) &&
              nearf(s.faces[0].w, 48.0f, 0.5f) &&
              s.faces[0].first_seen_ms > 0 &&
              s.faces[0].last_seen_ms >= s.faces[0].first_seen_ms,
              "face entry carries identity, score and bbox");
    }
    int alice_track = s.nfaces == 1 ? s.faces[0].track : -1;

    // A concurrent voice update is preserved by later camera publications.
    PresenceVoice vc;
    memset(&vc, 0, sizeof vc);
    vc.speaking = 1; vc.identified = 1;
    snprintf(vc.name, sizeof vc.name, "Bob");
    snprintf(vc.role, sizeof vc.role, "member");
    vc.score = 0.66f;
    check(presence_write_voice(&vc, err, sizeof err) == 0,
          "voice presence can be written while worker runs");
    kl_sleep_ms(120);
    check(presence_read(&s, NULL, 0) == 0 && s.camera.active &&
          !strcmp(s.voice.name, "Bob") && s.nfaces == 1 &&
          s.faces[0].known && !strcmp(s.faces[0].name, "Alice"),
          "worker camera updates preserve the voice section");
    int ev_track = -1;
    check(events_contain("person_entered", "Alice", -1, &ev_track) &&
          ev_track == alice_track,
          "person_entered event carries the recognized identity");
    check(events_contain("camera_started", NULL, -1, NULL),
          "camera_started event is recorded");

    // Face leaves: presence empties and person_left fires.
    mock.mode = 0;
    SnapWait gone = { 0, 0, 0 };
    check(wait_until(snap_pred, &gone, 4000),
          "missing face expires from presence");
    check(events_contain("person_left", "Alice", alice_track, NULL),
          "person_left event names the track that left");

    // Unknown face (orthogonal embedding) appears with a new track.
    mock.v[0] = 0.0f;
    mock.v[1] = 1.0f;
    mock.mode = 1;
    SnapWait unk = { 2, 0, alice_track };
    check(wait_until(snap_pred, &unk, 4000),
          "unknown face enters presence as a new track");
    int unk_track = unk.last_track;
    check(events_contain("person_entered", "", unk_track, NULL),
          "unknown face emits an anonymous person_entered event");
    check(!events_contain("face_recognized", NULL, -1, NULL),
          "unknown face does not emit face_recognized");

    // Once the embedding matches Alice, the same track upgrades in place and
    // emits face_recognized at the cooldown retry.
    mock.v[0] = 1.0f;
    mock.v[1] = 0.0f;
    SnapWait known = { 1, 0, 0 };
    check(wait_until(snap_pred, &known, 4000),
          "existing unknown track is recognized after cooldown");
    check(events_contain("face_recognized", "Alice", unk_track, NULL),
          "face_recognized event names the upgraded track");

    PerceptionWorkerStats stats;
    perception_worker_stats(w, &stats);
    check(stats.frames > 0 && stats.detect_runs > 0 &&
          stats.embeds >= 3 && mock.detect_calls > 0 &&
          mock.embed_calls >= 3,
          "worker counters track frames, detections and embeddings");
    check(stats.tracks_entered >= 2 && stats.tracks_left >= 1,
          "worker counters track entered/left tracks");

    perception_worker_stop(w);
    check(presence_read(&s, NULL, 0) == 0 && !s.camera.active &&
          s.nfaces == 0,
          "stopping the worker publishes an inactive empty snapshot");
    check(events_contain("camera_stopped", NULL, -1, NULL),
          "camera_stopped event is recorded on shutdown");
    {
        PresenceEvent dummy[64];
        check(presence_events_read(dummy, 64) >= 0,
              "event ring remains readable after shutdown");
    }

    // Detector failure is reported and leaves the camera inactive.
    presence_events_clear();
    memset(&mock, 0, sizeof mock);
    mock.fail_detect = 1;
    char merr[256] = "";
    PerceptionWorker *bad = perception_worker_start(&cfg, &be, merr,
                                                    sizeof merr);
    check(bad != NULL, "worker starts before detector failure");
    if (bad) {
        check(perception_worker_wait(bad, 3000) == 1,
              "worker finishes after a detector error");
        check(strstr(perception_worker_error(bad), "mock detector boom") != NULL,
              "detector error message is preserved");
        check(presence_read(&s, NULL, 0) == 0 && !s.camera.active,
              "failed worker marks the camera inactive");
        perception_worker_stop(bad);
    }

    // Heartbeat gate: with no motion trigger, detection runs are much rarer
    // than frames.
    presence_events_clear();
    memset(&mock, 0, sizeof mock);
    mock.dim = 8;
    PerceptionWorkerConfig hcfg = cfg;
    hcfg.motion_threshold = 2.0f;   // unreachable: motion trigger disabled
    hcfg.heartbeat_ms = 150;
    hcfg.detect_interval_ms = 10;
    hcfg.publish_interval_ms = 100;
    PerceptionWorker *hb = perception_worker_start(&hcfg, &be, err,
                                                   sizeof err);
    check(hb != NULL, "heartbeat worker starts");
    if (hb) {
        WorkerWait hww = { hb, 2, 8 };
        check(wait_until(worker_stats_pred, &hww, 3000),
              "heartbeat worker captures frames and runs heartbeats");
        PerceptionWorkerStats hs;
        perception_worker_stats(hb, &hs);
        check(hs.heartbeat_detects >= 2 && hs.motion_detects == 0 &&
              hs.detect_runs < hs.frames,
              "heartbeat gating runs detection far less often than frames");
        perception_worker_stop(hb);
    }

    // Opening the real engine without a usable YuNet graph fails cleanly.
    kl_env_set("KEPLER_YUNET_MODEL", "/nonexistent/kepler/yunet.onnx");
    char nerr[256] = "";
    PerceptionWorker *none = perception_worker_start(&cfg, NULL, nerr,
                                                     sizeof nerr);
    check(none == NULL && strstr(nerr, "yunet") != NULL,
          "missing YuNet model is reported at worker start");
    if (none) perception_worker_stop(none);
    kl_env_set("KEPLER_YUNET_MODEL", NULL);
}

int main(void) {
    char *root = test_mkdtemp("perc");
    if (!root) { fprintf(stderr, "test_perception: temp dir failed\n"); return 1; }
    char pres[PATH_MAX], facep[PATH_MAX], err[256], personsp[PATH_MAX];
    snprintf(pres, sizeof pres, "%s/presence", root);
    snprintf(facep, sizeof facep, "%s/faces/reference.json", root);
    snprintf(personsp, sizeof personsp, "%s/persons/persons.json", root);
    kl_env_set("KEPLER_PRESENCE_DIR", pres);
    kl_env_set("KEPLER_FACE_PROFILE", facep);
    kl_env_set("KEPLER_PERSONS_FILE", personsp);
    kl_env_set("KEPLER_VIDEO_SRC", NULL);
    kl_env_set("KEPLER_YUNET_MODEL", NULL);
    kl_env_set("KEPLER_SFACE_MODEL", NULL);
    snprintf(err, sizeof err, "%s", pres);
    kl_mkdir_p(pres);

    test_decode_nms();
    test_preprocess_align();
    test_presence();

    // Face book for worker identification: Alice (owner) on e0.
    FaceBook *b = face_book_load(err, sizeof err);
    float e0[8] = { 1, 0, 0, 0, 0, 0, 0, 0 };
    check(b && face_book_add(b, "Alice", e0, 8, err, sizeof err) == 0 &&
          face_book_save(b, err, sizeof err) == 0,
          "face book fixture saves for the worker");
    if (b) face_book_free(b);

    test_worker();

    printf(fails ? "test_perception: %d failure(s)\n"
                 : "test_perception: all checks passed\n", fails);
    test_rmtree(root);
    free(root);
    return fails ? 1 : 0;
}
