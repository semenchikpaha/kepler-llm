// test_snapshot.c — a restored prefix snapshot must be equivalent to having
// prefilled that prefix in this very process.
//
// The snapshot holds the KV rows [0,P), the conv ring and delta-net matrices of
// every recurrent layer, and the token history. Restoring it must produce the
// same next-token distribution as a cold prefill of the same prompt.
//
//   test_snapshot [model.gguf] [H ...]
#define _POSIX_C_SOURCE 200809L
#include "runtime.h"
#include "test_model.h"
#include "chat.h"
#include "kl_crypto.h"
#include "kl_platform.h"
#include "test_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#endif

#if !defined(_WIN32)
static int test_subsecond_fingerprint(Runtime *rt, const char *model,
                                      const char *path, int n) {
    KlFileInfo before;
    if (kl_file_info(model, &before) != 0) return 0;

    struct timespec changed[2] = {
        { .tv_nsec = UTIME_OMIT },
        { .tv_sec = (time_t)before.mtime_sec,
          .tv_nsec = (before.mtime_nsec + 1) % 1000000000 },
    };
    if (utimensat(AT_FDCWD, model, changed, 0) != 0) return 0;

    RtSnap *stale = rt_snapshot_load(rt, path);
    int rejected = stale == NULL;
    rt_snapshot_free(stale);

    struct timespec restore[2] = {
        { .tv_nsec = UTIME_OMIT },
        { .tv_sec = (time_t)before.mtime_sec,
          .tv_nsec = (long)before.mtime_nsec },
    };
    if (utimensat(AT_FDCWD, model, restore, 0) != 0 || !rejected) return 0;

    RtSnap *restored = rt_snapshot_load(rt, path);
    int valid = restored && rt_snapshot_len(restored) == n;
    rt_snapshot_free(restored);
    return valid;
}
#endif

static int compare(const float *a, const float *b, int n, double *cos_out) {
    double dot = 0, na = 0, nb = 0;
    int ia = 0, ib = 0;
    for (int i = 0; i < n; i++) {
        dot += (double)a[i] * b[i];
        na  += (double)a[i] * a[i];
        nb  += (double)b[i] * b[i];
        if (a[i] > a[ia]) ia = i;
        if (b[i] > b[ib]) ib = i;
    }
    *cos_out = (na > 0 && nb > 0) ? dot / sqrt(na * nb) : 0.0;
    return ia == ib;
}

// 0 = f16, 1 = 8-bit KV, 2 = 4-bit V. A quantised cache is discontinuous:
// a 1e-7 change in the f32 K/V can cross an int8 rounding boundary, so the
// two prefill call layouts (one long call vs two shorter ones) no longer agree
// to the 1e-6 needed by the f16 threshold. The snapshot restore itself (A/B)
// must still be exact for every format. Read the formats the model actually
// allocated: dense Qwen3 defaults to f16 while hybrid Qwen3.5 uses q8.
static int kv_bits(int kk, int vv) {
    return (kk > 1 || vv > 1) ? 2 : (kk || vv) ? 1 : 0;
}

// rt_restore may be the first GPU call on a serving worker thread after a
// restart; it must bind the device itself instead of relying on a previous
// forward in this thread.
typedef struct { Runtime *rt; const RtSnap *snap; int rc; } FreshRestore;
static void *restore_fresh_thread(void *arg) {
    FreshRestore *a = arg;
    a->rc = rt_restore(a->rt, a->snap);
    return NULL;
}

int main(int argc, char **argv) {
    const char *path = test_model_path(argc, argv);
    if (!kl_file_readable(path)) { printf("  SKIP (no model at %s)\n", path); return 0; }

    const char *ce = getenv("KLLM_TEST_CTX");
    int ctx = ce ? atoi(ce) : 1024;
    Runtime *rt = rt_new(path, ctx > 0 ? ctx : 1024);
    if (!rt) { fprintf(stderr, "load failed: %s\n", path); return 1; }

    // The renderer ends the prompt with a generation suffix that the next turn
    // replaces with the reply. rt_stable_prompt_tokens must cut it; if it did
    // not, a snapshot taken there would never match a follow-up request.
    {
        static const ChatMsg msgs[] = {
            { "system", "You are a coding agent." },
            { "user", "Read src/qfmt.c and summarise the repack loop." },
        };
        char text[4096];
        int tl = chat_prompt_mode(msgs, 2, NULL, 0, CHAT_MODE_QWEN, 0, text, sizeof text);
        int cap = rt_n_ctx(rt);
        int *ids = tl > 0 ? malloc(sizeof(int) * (size_t)cap) : NULL;
        int np = ids ? rt_encode(rt, text, ids, cap) : -1;
        if (!ids || np <= 0) {
            free(ids);
            printf("  FAIL stable-prefix tokenize\n"); return 1;
        }
        int st = rt_stable_prompt_tokens(rt, text, ids, np);
        free(ids);

        const char *plain_text = "hello world";
        int *pids = malloc(sizeof(int) * (size_t)cap);
        int pn = pids ? rt_encode(rt, plain_text, pids, cap) : -1;
        int plain = pn > 0 ? rt_stable_prompt_tokens(rt, plain_text, pids, pn) : -1;
        free(pids);
        int ok = st > 0 && st < np && plain == pn;
        printf("  %s stable-prefix tokens=%d/%d no-suffix=%d/%d\n",
               ok ? "PASS" : "FAIL", st, np, plain, pn);
        if (!ok) { rt_free(rt); return 1; }
    }

    const int cpu = !rt_gpu_active(rt);
    int kki = 0, vvi = 0;
    if (!cpu) rt_kv_formats(rt, &kki, &vvi);
    int kvb = cpu ? 0 : kv_bits(kki, vvi);
    printf("  plan=%s kv=%s\n", cpu ? "cpu" : "gpu",
                       cpu ? "f32" : (kki == 3 && vvi == 3) ? "q6"
                       : kvb == 0 ? "f16" : kvb == 1 ? "q8" : "q4");

    int V = rt_n_vocab(rt);
    float *ref = malloc((size_t)V * 4), *a = malloc((size_t)V * 4);
    float *b = malloc((size_t)V * 4), *d = malloc((size_t)V * 4);
    if (!ref || !a || !b || !d) return 1;

    static const int defH[] = { 24, 80, 200 };
    int H[16], nh = 0;
    for (int i = 2; i < argc && nh < 16; i++) H[nh++] = atoi(argv[i]);
    if (!nh) { for (size_t i = 0; i < sizeof defH / sizeof *defH; i++) H[nh++] = defH[i]; }
    const int T = 17;
    int fails = 0;

    for (int hi = 0; hi < nh; hi++) {
        int h = H[hi];
        static int ids[1024];
        for (int i = 0; i < h + T; i++) ids[i] = (i * 37) % V;

        rt_reset(rt);
        if (rt_prefill(rt, ids, h + T)) { fprintf(stderr, "prefill failed\n"); return 1; }
        memcpy(ref, rt_logits(rt), (size_t)V * 4);

        rt_reset(rt);
        if (rt_prefill(rt, ids, h)) { fprintf(stderr, "prefill H failed\n"); return 1; }
        if (rt_lcp(rt, ids, h + T) != h) { printf("  FAIL H=%d lcp\n", h); fails++; }
        RtSnap *snap = rt_snapshot(rt);
        if (!snap) { printf("  FAIL H=%d snapshot\n", h); fails++; continue; }
        if (rt_snapshot_len(snap) != h || rt_snapshot_match(snap, ids, h + T) != h) {
            printf("  FAIL H=%d snapshot metadata\n", h); fails++;
        }
        if (rt_prefill(rt, ids + h, T)) { fprintf(stderr, "prefill T failed\n"); return 1; }
        memcpy(a, rt_logits(rt), (size_t)V * 4);

        rt_reset(rt);
        if (rt_restore(rt, snap) || rt_pos(rt) != h) {
            printf("  FAIL H=%d restore pos=%d\n", h, rt_pos(rt)); fails++;
            rt_snapshot_free(snap); continue;
        }
        if (rt_prefill(rt, ids + h, T)) { fprintf(stderr, "prefill T2 failed\n"); return 1; }
        memcpy(b, rt_logits(rt), (size_t)V * 4);

        double need = (cpu || kvb == 0) ? 0.999999 : 0.9999;

        // Disk round-trip: the file must reproduce the in-memory snapshot.
        char tmp[512];
        int made = kl_temp_file_create("kepler-snap", ".bin", tmp, sizeof tmp,
                                       NULL, 0) == 0;
        double save_ms = 0, load_ms = 0, disk_cos = 0;
        int disk_ok = 1;
        if (!made) {
            printf("  SKIP H=%d snapshot temp file\n", h);
            disk_ok = 0;
        } else {
            long long ns0 = kl_platform_mono_ns();
            int sv = rt_snapshot_save(snap, tmp);
            long long ns1 = kl_platform_mono_ns();
            RtSnap *ld = sv == 0 ? rt_snapshot_load(rt, tmp) : NULL;
            long long ns2 = kl_platform_mono_ns();
            save_ms = (ns1 - ns0) / 1e6;
            load_ms = (ns2 - ns1) / 1e6;
            disk_ok = sv == 0 && ld && rt_snapshot_len(ld) == h &&
                      rt_snapshot_bytes(ld) == rt_snapshot_bytes(snap);
            if (disk_ok) {
                rt_reset(rt);
                if (rt_restore(rt, ld) || rt_prefill(rt, ids + h, T)) disk_ok = 0;
                else {
                    memcpy(d, rt_logits(rt), (size_t)V * 4);
                    double cd;
                    int td = compare(ref, d, V, &cd);
                    disk_cos = cd;
                    disk_ok = td && cd >= need;
                }
            }
            if (ld) rt_snapshot_free(ld);
            // A flipped payload byte must fail the checksum, not restore.
            if (disk_ok) {
                FILE *cf = fopen(tmp, "r+b");
                if (cf) {
                    if (fseek(cf, -1, SEEK_END) == 0) {
                        int ch = fgetc(cf);
                        if (ch != EOF && fseek(cf, -1, SEEK_END) == 0)
                            fputc(ch ^ 0xff, cf);
                    }
                    fclose(cf);
                }
                RtSnap *bad = rt_snapshot_load(rt, tmp);
                if (bad) { rt_snapshot_free(bad); disk_ok = 0; }
            }
            // A good save must atomically replace the corrupt file and leave
            // no temp behind, so a torn/partial cache can never survive.
            char tpath[sizeof tmp + 32];
            snprintf(tpath, sizeof tpath, "%s.tmp.%ld", tmp, kl_process_id());
            kl_file_remove(tmp, NULL, 0);   // let rt_snapshot_save create it
            if (disk_ok && rt_snapshot_save(snap, tmp) != 0) disk_ok = 0;
            KlFileInfo fi;
            if (disk_ok && (kl_file_info(tmp, &fi) != 0 || !fi.regular))
                disk_ok = 0;
#if !defined(_WIN32)
            struct stat st;
            if (disk_ok && (stat(tmp, &st) != 0 || (st.st_mode & 0777) != 0600))
                disk_ok = 0;
#endif
            if (disk_ok) {
                RtSnap *again = rt_snapshot_load(rt, tmp);
                if (!again || rt_snapshot_len(again) != h) disk_ok = 0;
                if (again) rt_snapshot_free(again);
            }
#if !defined(_WIN32)
            if (disk_ok && !test_subsecond_fingerprint(rt, path, tmp, h))
                disk_ok = 0;
#endif
            if (kl_file_exists(tpath)) disk_ok = 0;
            kl_file_remove(tmp, NULL, 0);
            if (!disk_ok) { printf("  FAIL H=%d disk round-trip\n", h); fails++; }
            printf("  disk H=%-4d save=%.1f ms load=%.1f ms (%.2f MB) cos=%.8f\n",
                   h, save_ms, load_ms,
                   (double)rt_snapshot_bytes(snap) / (1024.0 * 1024.0), disk_cos);
        }
        // With an at-rest passphrase the .kv cache is a single authenticated
        // envelope, loads back transparently and refuses a wrong passphrase.
        if (made) {
            char etmp[512];
            etmp[0] = 0;
            int emade = kl_temp_file_create("kepler-snap-enc", ".bin", etmp,
                                            sizeof etmp, NULL, 0) == 0;
            if (emade) kl_file_remove(etmp, NULL, 0);
            kl_env_set("KEPLER_ATREST_PASSPHRASE", "snap-pass-123");
            kl_atrest_clear_session();
            int esv = emade ? rt_snapshot_save(snap, etmp) : -1;
            int eenc = esv == 0 && kl_atrest_file_is_encrypted(etmp) == 1;
            RtSnap *eld = eenc ? rt_snapshot_load(rt, etmp) : NULL;
            int eok = eld && rt_snapshot_len(eld) == h &&
                      rt_snapshot_bytes(eld) == rt_snapshot_bytes(snap);
            if (eld) rt_snapshot_free(eld);
            kl_env_set("KEPLER_ATREST_PASSPHRASE", "wrong snap pass");
            kl_atrest_clear_session();
            RtSnap *ebad = eenc ? rt_snapshot_load(rt, etmp) : NULL;
            if (ebad) { rt_snapshot_free(ebad); eok = 0; }
            kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
            kl_atrest_clear_session();
            RtSnap *enoplain = eenc ? rt_snapshot_load(rt, etmp) : NULL;
            if (enoplain) { rt_snapshot_free(enoplain); eok = 0; }
            if (emade) kl_file_remove(etmp, NULL, 0);
            if (!esv || !eenc || !eok) {
                printf("  FAIL H=%d encrypted snapshot round-trip\n", h);
                fails++;
            }
        }

        // Restore on a thread that has not issued any forward yet (the
        // server's worker thread after a restart, snapshot loaded from disk).
        if (disk_ok) {
            FreshRestore fa = { rt, snap, -1 };
            KlThread *fth = kl_thread_start(restore_fresh_thread, &fa, NULL, 0);
            if (!fth) {
                disk_ok = 0;
            } else {
                kl_thread_join(fth, NULL, 0);
                kl_thread_free(fth);
                if (fa.rc != 0 || rt_pos(rt) != h) disk_ok = 0;
            }
            rt_reset(rt);
            if (disk_ok && (rt_restore(rt, snap) || rt_prefill(rt, ids + h, T)))
                disk_ok = 0;
            if (!disk_ok) { printf("  FAIL H=%d restore on fresh thread\n", h); fails++; }
        }

        double c1, c2, c3;
        int t1 = compare(ref, a, V, &c1);
        int t2 = compare(ref, b, V, &c2);
        int t3 = compare(a, b, V, &c3);
        int ok = t1 && t2 && t3 && c1 >= need && c2 >= need && c3 >= 0.999999;

        // A diverging prompt must not claim the prefix.
        int bad = rt_lcp(rt, ids, h + T);
        if (bad < h) { printf("  FAIL H=%d lcp after restore\n", h); fails++; }
        if (h > 0) {
            int save = ids[h - 1];
            ids[h - 1] = (save + 1) % 500 + 1;
            if (rt_lcp(rt, ids, h + T) != h - 1) { printf("  FAIL H=%d lcp diff\n", h); fails++; }
            ids[h - 1] = save;
        }

        printf("  %s H=%-4d cos ref/A=%.8f ref/B=%.8f A/B=%.8f top=%s\n",
               ok ? "PASS" : "FAIL", h, c1, c2, c3, (t1 && t2 && t3) ? "same" : "differ");
        if (!ok) fails++;
        rt_snapshot_free(snap);
    }

    printf("%d length(s), %d failure(s)\n", nh, fails);
    rt_free(rt);
    return fails ? 1 : 0;
}
