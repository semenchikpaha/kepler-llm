// perception_worker.c — see include/perception_worker.h.
#include "perception_worker.h"

#include "face_profile.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "presence.h"
#include "video_capture.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PW_MAX_TRACKS 16
#define PW_MAX_EMBED 1024
#define PW_ALIGN_SIZE 112
#define PW_IOU_ASSOC 0.25f

typedef struct {
    int active;
    int stable;
    int pending_enter;
    int hits;
    int matched;
    int id;
    int known;
    char name[PRESENCE_NAME_MAX];
    char role[PRESENCE_ROLE_MAX];
    float match_score;
    PerceptionFace face;
    long long first_ms;        // wall-clock epoch ms
    long long last_ms;         // wall-clock epoch ms
    long long last_seen_mono;  // monotonic ms for expiry
    long long last_embed_mono; // 0 = never
    int recognized_event;
} Track;

struct PerceptionWorker {
    PerceptionWorkerConfig cfg;
    char source_label[PRESENCE_SOURCE_MAX];
    PerceptionBackend backend;
    int owns_engine;
    PerceptionEngine *engine;
    FaceBook *book;
    VideoCapture *cap;
    KlThread *thread;
    KlMutex *mu;
    KlCond *cv;
    int stop;
    int done;
    int failed;
    char err[256];
    PerceptionWorkerStats stats;
    unsigned long long last_seq;
    long long last_detect_mono;
    Track tracks[PW_MAX_TRACKS];
    int next_track_id;
    float *sblob;
};

const char *perception_worker_error(PerceptionWorker *w) {
    static KL_THREAD_LOCAL char buf[256];
    if (!w) return "perception worker: not started";
    kl_mutex_lock(w->mu);
    snprintf(buf, sizeof buf, "%s", w->err);
    kl_mutex_unlock(w->mu);
    return buf;
}

static void wr_err(PerceptionWorker *w, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char msg[256];
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    kl_mutex_lock(w->mu);
    if (!w->err[0]) snprintf(w->err, sizeof w->err, "%s", msg);
    kl_mutex_unlock(w->mu);
}

void perception_worker_config_defaults(PerceptionWorkerConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    cfg->width = 640;
    cfg->height = 480;
    cfg->fps = 1;
    cfg->detect_interval_ms = 2000;
    cfg->heartbeat_ms = 5000;
    cfg->exit_ms = 2500;
    cfg->enter_hits = 2;
    cfg->embed_cooldown_ms = 8000;
    cfg->score_threshold = 0.9f;
    cfg->nms_threshold = 0.3f;
    cfg->motion_threshold = 0.01f;
    cfg->min_sharpness = 10.0f;
    cfg->min_face_size = 40;
    cfg->publish_interval_ms = 1000;
    cfg->max_frames = 0;
}

static void normalize_cfg(PerceptionWorkerConfig *c) {
    if (c->width <= 0) c->width = 640;
    if (c->height <= 0) c->height = 480;
    if (c->fps <= 0) c->fps = 1;
    if (c->detect_interval_ms < 0) c->detect_interval_ms = 2000;
    if (c->heartbeat_ms < 0) c->heartbeat_ms = 5000;
    if (c->exit_ms < 0) c->exit_ms = 2500;
    if (c->enter_hits <= 0) c->enter_hits = 2;
    if (c->embed_cooldown_ms < 0) c->embed_cooldown_ms = 8000;
    if (c->score_threshold <= 0.0f || c->score_threshold > 1.0f)
        c->score_threshold = 0.9f;
    if (c->nms_threshold <= 0.0f || c->nms_threshold > 1.0f)
        c->nms_threshold = 0.3f;
    if (c->motion_threshold <= 0.0f) c->motion_threshold = 0.01f;
    if (c->min_sharpness < 0.0f) c->min_sharpness = 10.0f;
    if (c->min_face_size <= 0) c->min_face_size = 40;
    if (c->publish_interval_ms <= 0) c->publish_interval_ms = 1000;
    if (c->max_frames < 0) c->max_frames = 0;
}

float perception_frame_change(const unsigned char *prev,
                              const unsigned char *cur, int w, int h,
                              int sample_stride, int pixel_thresh) {
    if (!prev || !cur || w <= 0 || h <= 0) return 1.0f;
    if (sample_stride < 1) sample_stride = 1;
    if (pixel_thresh <= 0) pixel_thresh = 24;
    long total = 0, changed = 0;
    for (int y = 0; y < h; y += sample_stride) {
        for (int x = 0; x < w; x += sample_stride) {
            size_t idx = ((size_t)y * (size_t)w + (size_t)x) * 3;
            int dr = (int)prev[idx] - (int)cur[idx];
            int dg = (int)prev[idx + 1] - (int)cur[idx + 1];
            int db = (int)prev[idx + 2] - (int)cur[idx + 2];
            if (dr < 0) dr = -dr;
            if (dg < 0) dg = -dg;
            if (db < 0) db = -db;
            int d = dr > dg ? dr : dg;
            if (db > d) d = db;
            if (d > pixel_thresh) changed++;
            total++;
        }
    }
    return total > 0 ? (float)((double)changed / (double)total) : 0.0f;
}

static int embed_available(const PerceptionWorker *w) {
    if (!w || !w->backend.embed) return 0;
    if (w->owns_engine && !perception_engine_has_sface(w->engine)) return 0;
    return 1;
}

static int publish_snapshot(PerceptionWorker *w, int active, char *err,
                            size_t cap) {
    PresenceCamera cam;
    memset(&cam, 0, sizeof cam);
    cam.active = active;
    snprintf(cam.source, sizeof cam.source, "%s", w->source_label);
    cam.width = w->cfg.width;
    cam.height = w->cfg.height;
    cam.fps = w->cfg.fps;
    cam.seq = w->last_seq;
    PresenceFace faces[PRESENCE_MAX_FACES];
    int n = 0;
    if (active) {
        for (int i = 0; i < PW_MAX_TRACKS && n < PRESENCE_MAX_FACES; i++) {
            const Track *t = &w->tracks[i];
            if (!t->active || !t->stable) continue;
            PresenceFace *f = &faces[n++];
            memset(f, 0, sizeof *f);
            f->track = t->id;
            f->known = t->known;
            if (t->known) {
                snprintf(f->name, sizeof f->name, "%s", t->name);
                snprintf(f->role, sizeof f->role, "%s",
                         t->role[0] ? t->role : "member");
            }
            f->score = t->face.score;
            f->match_score = t->match_score;
            f->x = t->face.x; f->y = t->face.y;
            f->w = t->face.w; f->h = t->face.h;
            f->first_seen_ms = t->first_ms;
            f->last_seen_ms = t->last_ms;
        }
    }
    return presence_write_camera(&cam, faces, n, err, cap);
}

static void track_emit_left(const Track *t) {
    if (!t->active || !t->stable) return;
    presence_event_add("person_left", t->known ? t->name : "",
                       t->known ? t->role : "", t->id);
}

static void stat_inc(PerceptionWorker *w, int *field) {
    kl_mutex_lock(w->mu);
    (*field)++;
    kl_mutex_unlock(w->mu);
}

static int expire_tracks(PerceptionWorker *w, long long now_mono, int emit) {
    int changed = 0;
    for (int i = 0; i < PW_MAX_TRACKS; i++) {
        Track *t = &w->tracks[i];
        if (!t->active) continue;
        if (now_mono - t->last_seen_mono < (long long)w->cfg.exit_ms) continue;
        // Only expire once a detection pass later than the last sighting has
        // confirmed the face is absent; otherwise a still person would flicker
        // between heartbeats while heavy detection is idle.
        if (w->last_detect_mono <= t->last_seen_mono) continue;
        if (t->stable) {
            if (emit) track_emit_left(t);
            stat_inc(w, &w->stats.tracks_left);
        }
        memset(t, 0, sizeof *t);
        changed = 1;
    }
    return changed;
}

static void try_embed_track(PerceptionWorker *w, Track *t,
                            const unsigned char *rgb, long long now_mono) {
    if (!t->active || !t->stable || t->known || !embed_available(w)) return;
    if (t->last_embed_mono > 0 &&
        now_mono - t->last_embed_mono < (long long)w->cfg.embed_cooldown_ms)
        return;
    if (t->face.w < (float)w->cfg.min_face_size ||
        t->face.h < (float)w->cfg.min_face_size)
        return;
    if (sface_preprocess(rgb, w->cfg.width, w->cfg.height, &t->face,
                         PW_ALIGN_SIZE, w->sblob) != 0)
        return;
    if (perception_sharpness(w->sblob, PW_ALIGN_SIZE) < w->cfg.min_sharpness)
        return;
    float emb[PW_MAX_EMBED];
    int dim = 0;
    char e[200] = "";
    int rc = w->backend.embed(w->backend.ctx, rgb, w->cfg.width,
                              w->cfg.height, &t->face, emb, PW_MAX_EMBED,
                              &dim, e, sizeof e);
    t->last_embed_mono = now_mono;
    if (rc != 0 || dim <= 0) {
        stat_inc(w, &w->stats.embed_errors);
        return;
    }
    stat_inc(w, &w->stats.embeds);
    float score = -1.0f;
    int ui = face_book_identify_ex(w->book, emb, dim,
                                   FACE_COSINE_THRESHOLD_DEFAULT,
                                   FACE_COSINE_MARGIN_DEFAULT, &score);
    if (ui >= 0) {
        const char *name = face_book_unique_name(w->book, ui);
        const char *role = name ? face_book_role(w->book, name) : NULL;
        if (name && *name) {
            t->known = 1;
            snprintf(t->name, sizeof t->name, "%s", name);
            snprintf(t->role, sizeof t->role, "%s",
                     role && *role ? role : "member");
            t->match_score = score > 0.0f ? score : 0.0f;
        }
    } else {
        t->known = 0;
        t->match_score = 0.0f;
    }
}

static void process_detections(PerceptionWorker *w, const unsigned char *rgb,
                               int nd, PerceptionFace *dets,
                               long long now_mono, long long now_wall) {
    if (nd < 0) nd = 0;
    if (nd > PW_MAX_TRACKS) nd = PW_MAX_TRACKS;
    int kept = 0;
    for (int i = 0; i < nd; i++)
        if (dets[i].score >= w->cfg.score_threshold) dets[kept++] = dets[i];
    nd = perception_nms(dets, kept, w->cfg.nms_threshold);
    for (int i = 0; i < PW_MAX_TRACKS; i++)
        if (w->tracks[i].active) w->tracks[i].matched = 0;

    for (int d = 0; d < nd; d++) {
        const PerceptionFace *det = &dets[d];
        int best = -1;
        float best_iou = PW_IOU_ASSOC;
        for (int i = 0; i < PW_MAX_TRACKS; i++) {
            Track *t = &w->tracks[i];
            if (!t->active || t->matched) continue;
            float iou = perception_iou(&t->face, det);
            if (iou >= best_iou) {
                best_iou = iou;
                best = i;
            }
        }
        if (best < 0) {
            int slot = -1;
            for (int i = 0; i < PW_MAX_TRACKS; i++)
                if (!w->tracks[i].active) { slot = i; break; }
            if (slot < 0) {
                // Replace the oldest unseen stable track if the table is full.
                long long oldest = LLONG_MAX;
                for (int i = 0; i < PW_MAX_TRACKS; i++) {
                    if (w->tracks[i].active &&
                        w->tracks[i].last_seen_mono < oldest) {
                        oldest = w->tracks[i].last_seen_mono;
                        slot = i;
                    }
                }
                if (slot >= 0 && w->tracks[slot].stable) {
                    track_emit_left(&w->tracks[slot]);
                    stat_inc(w, &w->stats.tracks_left);
                }
            }
            if (slot < 0) continue;
            Track *t = &w->tracks[slot];
            memset(t, 0, sizeof *t);
            t->active = 1;
            t->matched = 1;
            t->id = w->next_track_id++;
            t->hits = 1;
            t->face = *det;
            t->first_ms = now_wall;
            t->last_ms = now_wall;
            t->last_seen_mono = now_mono;
            if (w->cfg.enter_hits <= 1) {
                t->stable = 1;
                t->pending_enter = 1;
            }
            continue;
        }
        Track *t = &w->tracks[best];
        t->face = *det;
        t->matched = 1;
        if (t->hits < 1000000) t->hits++;
        t->last_seen_mono = now_mono;
        t->last_ms = now_wall;
        if (!t->stable && t->hits >= w->cfg.enter_hits) {
            t->stable = 1;
            t->pending_enter = 1;
        }
    }
    // Tentative tracks that were not confirmed in this pass disappear without
    // an event; stable tracks survive until exit_ms.
    for (int i = 0; i < PW_MAX_TRACKS; i++) {
        Track *t = &w->tracks[i];
        if (t->active && !t->stable && !t->matched) memset(t, 0, sizeof *t);
    }
    for (int i = 0; i < PW_MAX_TRACKS; i++) {
        Track *t = &w->tracks[i];
        if (t->active && t->stable && t->matched)
            try_embed_track(w, t, rgb, now_mono);
    }
    for (int i = 0; i < PW_MAX_TRACKS; i++) {
        Track *t = &w->tracks[i];
        if (!t->active || !t->stable) continue;
        if (t->pending_enter) {
            presence_event_add("person_entered", t->known ? t->name : "",
                               t->known ? t->role : "", t->id);
            stat_inc(w, &w->stats.tracks_entered);
            t->pending_enter = 0;
            if (t->known) t->recognized_event = 1;
        } else if (t->known && !t->recognized_event) {
            presence_event_add("face_recognized", t->name, t->role, t->id);
            t->recognized_event = 1;
        }
    }
}

static int worker_stopping(PerceptionWorker *w) {
    kl_mutex_lock(w->mu);
    int stop = w->stop;
    kl_mutex_unlock(w->mu);
    return stop;
}

static void *worker_main(void *arg) {
    PerceptionWorker *w = arg;
    presence_event_add("camera_started", "", "", 0);
    size_t frame_bytes = (size_t)w->cfg.width * (size_t)w->cfg.height * 3;
    unsigned char *frame = malloc(frame_bytes);
    unsigned char *prev = malloc(frame_bytes);
    if (!frame || !prev) {
        wr_err(w, "perception worker: out of memory");
        w->failed = 1;
        goto finish;
    }
    unsigned long long last_seq = 0;
    long long last_detect_mono = 0, last_publish_mono = 0;
    int first_detect = 1, have_prev = 0, dirty = 1;
    w->last_detect_mono = 0;

    for (;;) {
        if (worker_stopping(w)) break;
        VideoFrame meta;
        memset(&meta, 0, sizeof meta);
        int rc = video_capture_wait(w->cap, last_seq, frame, frame_bytes, &meta,
                                    100);
        if (rc == 0) {
            long long now_mono = kl_mono_ms();
            if (expire_tracks(w, now_mono, 1)) dirty = 1;
            if (dirty ||
                now_mono - last_publish_mono >= w->cfg.publish_interval_ms) {
                char perr[200] = "";
                if (publish_snapshot(w, 1, perr, sizeof perr) != 0) {
                    wr_err(w, "%s", perr);
                    w->failed = 1;
                    break;
                }
                dirty = 0;
                last_publish_mono = now_mono;
            }
            continue;
        }
        if (rc < 0) {
            if (worker_stopping(w)) break;
            wr_err(w, "video capture: %s", video_error());
            w->failed = 1;
            break;
        }
        last_seq = meta.seq;
        w->last_seq = meta.seq;
        stat_inc(w, &w->stats.frames);
        long long now_mono = kl_mono_ms();
        long long now_wall = kl_real_ms();
        float change = have_prev
            ? perception_frame_change(prev, frame, w->cfg.width, w->cfg.height,
                                      4, 24)
            : 1.0f;
        memcpy(prev, frame, frame_bytes);
        have_prev = 1;

        int hb = first_detect ||
                 now_mono - last_detect_mono >= w->cfg.heartbeat_ms;
        int mo = change >= w->cfg.motion_threshold &&
                 now_mono - last_detect_mono >= w->cfg.detect_interval_ms;
        if (hb || mo) {
            if (hb) stat_inc(w, &w->stats.heartbeat_detects);
            else stat_inc(w, &w->stats.motion_detects);
            stat_inc(w, &w->stats.detect_runs);
            w->last_detect_mono = now_mono;
            PerceptionFace dets[PW_MAX_TRACKS];
            memset(dets, 0, sizeof dets);
            char derr[200] = "";
            int nd = w->backend.detect(w->backend.ctx, frame, w->cfg.width,
                                       w->cfg.height, dets, PW_MAX_TRACKS,
                                       derr, sizeof derr);
            if (nd < 0) {
                wr_err(w, "%s", derr[0] ? derr : "face detector failed");
                w->failed = 1;
                break;
            }
            process_detections(w, frame, nd, dets, now_mono, now_wall);
            last_detect_mono = now_mono;
            first_detect = 0;
            dirty = 1;
        }
        if (expire_tracks(w, now_mono, 1)) dirty = 1;
        if (dirty ||
            now_mono - last_publish_mono >= w->cfg.publish_interval_ms) {
            char perr[200] = "";
            if (publish_snapshot(w, 1, perr, sizeof perr) != 0) {
                wr_err(w, "%s", perr);
                w->failed = 1;
                break;
            }
            dirty = 0;
            last_publish_mono = now_mono;
        }
        if (w->cfg.max_frames > 0) {
            kl_mutex_lock(w->mu);
            int frames = w->stats.frames;
            kl_mutex_unlock(w->mu);
            if (frames >= w->cfg.max_frames) break;
        }
    }

finish:
    // Leaving tracks get person_left events; the camera is marked inactive so
    // readers never mistake a dead worker for a present empty room.
    for (int i = 0; i < PW_MAX_TRACKS; i++) {
        Track *t = &w->tracks[i];
        if (t->active && t->stable) {
            track_emit_left(t);
            stat_inc(w, &w->stats.tracks_left);
        }
        t->active = 0;
    }
    char perr[200] = "";
    if (publish_snapshot(w, 0, perr, sizeof perr) != 0 && !w->failed) {
        wr_err(w, "%s", perr);
        w->failed = 1;
    }
    presence_event_add("camera_stopped", "", "", 0);
    free(frame);
    free(prev);
    kl_mutex_lock(w->mu);
    w->done = 1;
    kl_cond_broadcast(w->cv);
    kl_mutex_unlock(w->mu);
    return NULL;
}

PerceptionWorker *perception_worker_start(const PerceptionWorkerConfig *cfg,
                                          const PerceptionBackend *backend,
                                          char *err, size_t cap) {
    PerceptionWorker *w = calloc(1, sizeof *w);
    if (!w) {
        if (err) snprintf(err, cap, "perception worker: out of memory");
        return NULL;
    }
    if (cfg) w->cfg = *cfg;
    else perception_worker_config_defaults(&w->cfg);
    normalize_cfg(&w->cfg);

    const char *src = w->cfg.source && *w->cfg.source ? w->cfg.source : NULL;
    if (!src) src = getenv("KEPLER_VIDEO_SRC");
    if (!src || !*src) src = "synthetic";
    snprintf(w->source_label, sizeof w->source_label, "%s", src);

    w->mu = kl_mutex_new();
    w->cv = kl_cond_new();
    w->sblob = malloc((size_t)3 * PW_ALIGN_SIZE * PW_ALIGN_SIZE *
                      sizeof *w->sblob);
    if (!w->mu || !w->cv || !w->sblob) {
        if (err) snprintf(err, cap, "perception worker: out of memory");
        goto fail;
    }
    if (backend) {
        w->backend = *backend;
    } else {
        char ee[400] = "";
        w->engine = perception_engine_open(ee, sizeof ee);
        if (!w->engine) {
            if (err) snprintf(err, cap, "perception engine: %s",
                              ee[0] ? ee : "open failed");
            goto fail;
        }
        w->owns_engine = 1;
        perception_engine_set_thresholds(w->engine, w->cfg.score_threshold,
                                         w->cfg.nms_threshold);
        w->backend = perception_engine_backend(w->engine);
    }
    if (!w->backend.detect) {
        if (err) snprintf(err, cap, "perception worker: no detector backend");
        goto fail;
    }
    char ferr[256] = "";
    w->book = face_book_load(ferr, sizeof ferr);
    if (!w->book) {
        if (err) snprintf(err, cap, "%s",
                          ferr[0] ? ferr : "face book: load failed");
        goto fail;
    }
    w->cap = video_capture_open(w->cfg.source, w->cfg.width, w->cfg.height,
                                w->cfg.fps);
    if (!w->cap) {
        if (err) snprintf(err, cap, "video capture: %s", video_error());
        goto fail;
    }
    char perr[200] = "";
    if (publish_snapshot(w, 1, perr, sizeof perr) != 0) {
        if (err) snprintf(err, cap, "%s", perr);
        goto fail;
    }
    char terr[160] = "";
    w->thread = kl_thread_start(worker_main, w, terr, sizeof terr);
    if (!w->thread) {
        if (err) snprintf(err, cap, "perception worker: %s",
                          terr[0] ? terr : "thread start failed");
        char ierr[200] = "";
        publish_snapshot(w, 0, ierr, sizeof ierr);
        goto fail;
    }
    return w;

fail:
    if (w->cap) video_capture_close(w->cap);
    if (w->book) face_book_free(w->book);
    if (w->owns_engine && w->engine) perception_engine_free(w->engine);
    if (w->cv) kl_cond_free(w->cv);
    if (w->mu) kl_mutex_free(w->mu);
    free(w->sblob);
    free(w);
    return NULL;
}

void perception_worker_stop(PerceptionWorker *w) {
    if (!w) return;
    if (w->mu) {
        kl_mutex_lock(w->mu);
        w->stop = 1;
        kl_cond_broadcast(w->cv);
        kl_mutex_unlock(w->mu);
    }
    if (w->thread) {
        kl_thread_join(w->thread, NULL, 0);
        kl_thread_free(w->thread);
        w->thread = NULL;
    }
    if (w->cap) {
        video_capture_close(w->cap);
        w->cap = NULL;
    }
    if (w->book) face_book_free(w->book);
    if (w->owns_engine && w->engine) perception_engine_free(w->engine);
    if (w->cv) kl_cond_free(w->cv);
    if (w->mu) kl_mutex_free(w->mu);
    free(w->sblob);
    free(w);
}

int perception_worker_wait(PerceptionWorker *w, int timeout_ms) {
    if (!w || !w->mu) return 1;
    if (timeout_ms < 0) timeout_ms = 0;
    long long deadline = timeout_ms > 0 ? kl_mono_ms() + timeout_ms
                                        : kl_mono_ms();
    kl_mutex_lock(w->mu);
    int done = w->done;
    while (!done && timeout_ms > 0) {
        if (kl_mono_ms() >= deadline) break;
        kl_cond_wait_until(w->cv, w->mu, deadline);
        done = w->done;
    }
    if (!done) done = w->done;
    kl_mutex_unlock(w->mu);
    return done;
}

int perception_worker_running(PerceptionWorker *w) {
    if (!w || !w->mu) return 0;
    kl_mutex_lock(w->mu);
    int running = !w->done && !w->stop;
    kl_mutex_unlock(w->mu);
    return running;
}

void perception_worker_stats(PerceptionWorker *w,
                             PerceptionWorkerStats *out) {
    if (!w || !out) return;
    kl_mutex_lock(w->mu);
    *out = w->stats;
    kl_mutex_unlock(w->mu);
}
