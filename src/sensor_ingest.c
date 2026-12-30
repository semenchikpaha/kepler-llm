// sensor_ingest.c — see include/sensor_ingest.h.
#include "sensor_ingest.h"

#include "fast_memory.h"
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "presence.h"
#include "sensor_event.h"
#include "sentinel.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static KL_THREAD_LOCAL char g_inbox[1100];

const char *sensor_ingest_inbox_dir(void) {
    snprintf(g_inbox, sizeof g_inbox, "%s/inbox", sensors_dir());
    return g_inbox;
}

static void set_err(char *err, size_t cap, const char *msg) {
    if (err && cap) snprintf(err, cap, "%s", msg ? msg : "sensor ingest error");
}

int sensor_ingest_process(const SensorRegistry *reg,
                          const SensorPolicyConfig *policy,
                          const SensorEvent *ev,
                          const PresenceSnapshot *presence,
                          long long now_ms,
                          const SensorModel *model,
                          const DeliberatorHooks *hooks, void *hooks_ctx,
                          SensorIngestOutcome *out, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!out) {
        set_err(err, cap, "sensor ingest: outcome required");
        return -1;
    }
    memset(out, 0, sizeof *out);
    if (!reg || !policy || !ev) {
        set_err(err, cap, "sensor ingest: registry, policy and event required");
        return -1;
    }
    SensorEvent candidate = *ev;
    if (candidate.wall_ms <= 0)
        candidate.wall_ms = now_ms > 0 ? now_ms : kl_real_ms();
    if (candidate.mono_ms <= 0) candidate.mono_ms = candidate.wall_ms;

    if (sentinel_evaluate_with_model(reg, &candidate, &policy->sentinel,
                                     NULL, NULL, model, &out->escalation,
                                     &out->sentinel, err, cap) != 0)
        return -1;
    out->model_used = out->sentinel.model_used;
    if (out->sentinel.action != SENTINEL_ESCALATE) return 0;

    out->escalated = 1;
    long long tn = now_ms > 0 ? now_ms : candidate.wall_ms;
    int rc = deliberator_execute_with_model(
        reg, &out->escalation, presence, tn, &policy->deliberator, model,
        hooks, hooks_ctx, &out->decision, &out->deliberator, err, cap);
    if (out->decision.model_used) out->model_used = 1;
    return rc;
}

static int clean_file_component(const char *in, char *out, size_t cap) {
    if (!out || cap < 2) return -1;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : "");
         *p && n + 1 < cap; p++) {
        unsigned char c = *p;
        if (isalnum(c) || c == '-' || c == '_' || c == '.') out[n++] = (char)c;
        else out[n++] = '_';
    }
    out[n] = 0;
    if (n == 0 || !strcmp(out, ".") || !strcmp(out, "..")) return -1;
    return 0;
}

int sensor_ingest_submit(const SensorEvent *ev, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!ev || !ev->sensor_id[0] || !ev->type[0]) {
        set_err(err, cap, "sensor ingest: event needs sensor_id and type");
        return -1;
    }
    char *json = sensor_event_to_json(ev);
    if (!json) {
        set_err(err, cap, "sensor ingest: out of memory");
        return -1;
    }
    const char *dir = sensor_ingest_inbox_dir();
    char derr[200] = "";
    if (kl_dir_create_p(dir, 0700, derr, sizeof derr) != 0) {
        if (err && cap)
            snprintf(err, cap, "cannot create inbox %s: %s", dir,
                     derr[0] ? derr : "mkdir failed");
        free(json);
        return -1;
    }
    char base[64];
    if (clean_file_component(ev->event_id, base, sizeof base) != 0) {
        unsigned char rnd[6] = {0};
        (void)kl_random_bytes(rnd, sizeof rnd);
        snprintf(base, sizeof base, "evt-%lld-%02x%02x%02x%02x%02x%02x",
                 kl_real_ms(), rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5]);
    }
    char path[1300];
    snprintf(path, sizeof path, "%s/%s.json", dir, base);
    char werr[200] = "";
    // Transient spool: plaintext 0600 inside a 0700 directory, deleted as soon
    // as the daemon ingests it. The store itself stays at-rest encrypted.
    int rc = kl_atrest_write_file(path, json, strlen(json), 0600, 1, werr,
                                  sizeof werr);
    free(json);
    if (rc != 0) {
        if (err && cap)
            snprintf(err, cap, "cannot write inbox event: %s",
                     werr[0] ? werr : "write failed");
        return -1;
    }
    return 0;
}

static void note_error(SensorIngestBatch *batch, const char *msg) {
    if (!batch || batch->last_error[0]) return;
    snprintf(batch->last_error, sizeof batch->last_error, "%s",
             msg && *msg ? msg : "sensor ingest error");
}

int sensor_ingest_drain(const SensorRegistry *reg,
                        const SensorPolicyConfig *policy, long long now_ms,
                        const SensorModel *model,
                        const DeliberatorHooks *hooks, void *hooks_ctx,
                        SensorIngestOutcome *outcomes, int max_outcomes,
                        SensorIngestBatch *batch, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (batch) memset(batch, 0, sizeof *batch);
    if (!reg || !policy) {
        set_err(err, cap, "sensor ingest: registry and policy required");
        return -1;
    }
    if (now_ms <= 0) now_ms = kl_real_ms();
    const char *dir = sensor_ingest_inbox_dir();
    if (kl_file_directory_nofollow(dir) != 1) return 0;

    KlDirList list;
    char lerr[200] = "";
    if (kl_dir_list(dir, ".json", 1, &list, lerr, sizeof lerr) != 0) {
        if (err && cap)
            snprintf(err, cap, "cannot list inbox %s: %s", dir,
                     lerr[0] ? lerr : "list failed");
        return -1;
    }

    PresenceSnapshot presence;
    memset(&presence, 0, sizeof presence);
    char perr[128] = "";
    if (presence_read(&presence, perr, sizeof perr) != 0)
        memset(&presence, 0, sizeof presence);

    int processed = 0;
    for (size_t i = 0; i < list.count; i++) {
        char path[1300];
        snprintf(path, sizeof path, "%s/%s", dir, list.names[i]);
        char *text = NULL;
        size_t len = 0;
        char rerr[200] = "";
        int rr = kl_atrest_read_file(path, SENSOR_INGEST_INBOX_MAX * 1024, 1,
                                     &text, &len, rerr, sizeof rerr);
        SensorEvent ev;
        memset(&ev, 0, sizeof ev);
        if (rr != 0) {
            if (batch) batch->bad_files++;
            note_error(batch, rerr[0] ? rerr : "cannot read inbox event");
            kl_file_remove(path, NULL, 0);
            free(text);
            continue;
        }
        if (sensor_event_from_json(text, len, &ev) != 0) {
            if (batch) batch->bad_files++;
            note_error(batch, "malformed inbox event JSON");
            kl_file_remove(path, NULL, 0);
            free(text);
            continue;
        }
        free(text);
        SensorIngestOutcome out;
        char perr2[192] = "";
        int pr = sensor_ingest_process(reg, policy, &ev, &presence, now_ms,
                                       model, hooks, hooks_ctx, &out, perr2,
                                       sizeof perr2);
        processed++;
        if (batch) {
            batch->processed++;
            if (out.sentinel.action == SENTINEL_DROP) batch->dropped++;
            else if (out.sentinel.action == SENTINEL_RECORD) batch->recorded++;
            else if (out.sentinel.action == SENTINEL_ESCALATE) batch->escalated++;
            batch->hook_failures += out.deliberator.failures;
            if (pr != 0) note_error(batch, perr2[0] ? perr2 : "event failed");
        }
        if (outcomes && max_outcomes > 0) {
            int slot = -1;
            for (int k = 0; k < max_outcomes; k++) {
                if (outcomes[k].sentinel.action == 0 &&
                    !outcomes[k].sentinel.category[0]) {
                    slot = k;
                    break;
                }
            }
            if (slot >= 0) outcomes[slot] = out;
        }
        kl_file_remove(path, NULL, 0);
    }
    kl_dir_list_free(&list);
    return processed;
}
