#if defined(_WIN32)
// POSIX-only integration harness (shell scripts, popen or POSIX temp/files);
// Windows coverage tracks docs/open-issues.md.
#include <stdio.h>
int main(void) {
    printf("SKIP test_person_cli: POSIX integration harness\n");
    return 0;
}
#else
// test_person_cli — `kepler person list|show|sync|merge|forget|role|status|
// note|alias` against the built manager binary, with isolated face/voice/
// person files (no models or camera required).
#define _GNU_SOURCE
#include "face_profile.h"
#include "voice_profile.h"
#include "kl_platform.h"
#include "test_util.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
static void ok(int cond, const char *what) {
    printf("%-68s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic ignored "-Wunused-result"
#endif
static char *run(const char *fmt, ...) {
    char cmd[8192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof cmd, fmt, ap);
    va_end(ap);
    char full[9000];
    snprintf(full, sizeof full, "%s 2>&1 < /dev/null", cmd);
    FILE *p = popen(full, "r");
    if (!p) return NULL;
    char *buf = NULL;
    size_t cap = 0, len = 0;
    char chunk[2048];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, p)) > 0) {
        if (len + n + 1 > cap) {
            size_t nc = cap ? cap * 2 : 4096;
            while (nc < len + n + 1) nc *= 2;
            char *nb = realloc(buf, nc);
            if (!nb) break;
            buf = nb;
            cap = nc;
        }
        memcpy(buf + len, chunk, n);
        len += n;
    }
    int st = pclose(p);
    int rc = test_wait_exit(st);
    if (!buf) { buf = malloc(1); if (!buf) return NULL; }
    buf[len] = 0;
    char *out = malloc(len + 16);
    if (!out) { free(buf); return NULL; }
    snprintf(out, len + 16, "%d:%s", rc, buf);
    free(buf);
    return out;
}

static int out_rc(const char *out) { return out ? atoi(out) : -1; }
static const char *out_body(const char *out) {
    if (!out) return "";
    const char *c = strchr(out, ':');
    return c ? c + 1 : out;
}

static char *read_text(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    char *s = malloc((size_t)n + 1);
    if (!s) { fclose(f); return NULL; }
    size_t got = fread(s, 1, (size_t)n, f);
    fclose(f);
    s[got] = 0;
    return s;
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

static float *basis(int dim, int idx) {
    float *v = calloc((size_t)dim, sizeof *v);
    if (v) v[idx] = 1.0f;
    return v;
}

static int seed_books(const char *err, size_t cap) {
    const int dim = 128;
    float *e1 = basis(dim, 0), *e2 = basis(dim, 1), *e3 = basis(dim, 2);
    if (!e1 || !e2 || !e3) return -1;
    FaceBook *fb = face_book_load(err, cap);
    VoiceBook *vb = voice_book_load(err, cap);
    int rc = -1;
    if (fb && vb &&
        face_book_add_role(fb, "Alice", "owner", e1, dim, err, cap) == 0 &&
        face_book_add_role(fb, "Bob", "member", e2, dim, err, cap) == 0 &&
        voice_book_add_role(vb, "Alice", "owner", e1, dim, err, cap) == 0 &&
        voice_book_add_role(vb, "guest-1", "guest", e3, dim, err, cap) == 0 &&
        face_book_save(fb, err, cap) == 0 &&
        voice_book_save(vb, err, cap) == 0)
        rc = 0;
    face_book_free(fb);
    voice_book_free(vb);
    free(e1); free(e2); free(e3);
    return rc;
}

int main(void) {
    const char *bin = getenv("KLLM_KEPLER_BIN");
    if (!bin) bin = "./tools/kepler";
    char *root = test_mkdtemp("kperson");
    if (!root) { fprintf(stderr, "test_person_cli: temp dir failed\n"); return 1; }
    char home[PATH_MAX], fp[PATH_MAX], vp[PATH_MAX], pp[PATH_MAX];
    snprintf(home, sizeof home, "%s/home", root);
    snprintf(fp, sizeof fp, "%s/faces/reference.json", root);
    snprintf(vp, sizeof vp, "%s/voices/reference.json", root);
    snprintf(pp, sizeof pp, "%s/persons/persons.json", root);
    if (kl_dir_create_p(home, 0700, NULL, 0) != 0) {
        fprintf(stderr, "test_person_cli: fixture setup failed\n");
        return 1;
    }
    kl_env_set("HOME", home);
    kl_env_set("XDG_DATA_HOME", NULL);
    kl_env_set("KEPLER_FACE_PROFILE", fp);
    kl_env_set("KEPLER_VOICE_PROFILE", vp);
    kl_env_set("KEPLER_PERSONS_FILE", pp);
    char err[512] = "";
    if (seed_books(err, sizeof err) != 0) {
        fprintf(stderr, "test_person_cli: seed failed: %s\n", err);
        return 1;
    }

    char *out = run("%s person", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "usage: kepler person") &&
       access(pp, F_OK) != 0,
       "bare person prints help and creates no store");
    free(out);

    out = run("%s person list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"persons\":[]"),
       "list --json works before the store exists");
    free(out);

    out = run("%s person sync", bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "synced 3 persons"),
       "sync migrates face and voice books into the person store");
    free(out);

    out = run("%s person list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"name\":\"Alice\"") &&
       strstr(out_body(out), "\"name\":\"Bob\"") &&
       strstr(out_body(out), "\"name\":\"guest-1\"") &&
       strstr(out_body(out), "\"role\":\"owner\"") &&
       strstr(out_body(out), "\"status\":\"provisional\""),
       "list --json shows synced roles and provisional guest");
    free(out);

    out = run("%s person show Alice --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"name\":\"Alice\"") &&
       strstr(out_body(out), "\"id\":\"p-"),
       "show --json prints the person record with a stable id");
    free(out);

    out = run("%s person note Alice lives in Tver", bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "updated"),
       "note sets free-form profile notes");
    free(out);
    out = run("%s person alias Alice Al", bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "alias"),
       "alias adds a lookup alias");
    free(out);
    out = run("%s person show Al", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "lives in Tver") &&
       strstr(out_body(out), "aliases=Al"),
       "show resolves aliases and prints notes");
    free(out);

    out = run("%s person merge Bob Alice --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"from\":\"Bob\"") &&
       strstr(out_body(out), "\"to\":\"Alice\""),
       "merge reports source and target");
    free(out);
    out = run("%s person show Alice", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "aliases=Al,Bob"),
       "merge turns the source name into an alias of the target");
    free(out);
    out = run("%s person list --json", bin);
    ok(out && out_rc(out) == 0 &&
       !strstr(out_body(out), "\"name\":\"Bob\"") &&
       strstr(out_body(out), "\"name\":\"guest-1\""),
       "merge removes the source record");
    free(out);

    out = run("%s person role guest-1 member", bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "-> member"),
       "role updates the person record");
    free(out);
    out = run("%s person show guest-1 --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"role\":\"member\"") &&
       strstr(out_body(out), "\"status\":\"provisional\""),
       "role is saved without forcing status");
    free(out);
    out = run("%s person status guest-1 confirmed", bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "-> confirmed"),
       "status marks a provisional record confirmed");
    free(out);

    out = run("%s person forget Alice", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "forgot 'Alice' (3 components)"),
       "forget removes the record, face templates and voice prints");
    free(out);
    FaceBook *fb = face_book_load(err, sizeof err);
    VoiceBook *vb = voice_book_load(err, sizeof err);
    ok(fb && !face_book_role(fb, "Alice") && !face_book_role(fb, "Bob") &&
       vb && !voice_book_role(vb, "Alice") && voice_book_role(vb, "guest-1"),
       "forget deleted merged face/voice prints and kept other people");
    face_book_free(fb);
    voice_book_free(vb);
    out = run("%s person list --json", bin);
    ok(out && out_rc(out) == 0 &&
       !strstr(out_body(out), "\"name\":\"Alice\"") &&
       strstr(out_body(out), "\"name\":\"guest-1\""),
       "forget removed the record and its aliases");
    free(out);

    out = run("%s person forget Nobody", bin);
    ok(out && out_rc(out) != 0 &&
       strstr(out_body(out), "no such person"),
       "forget of an unknown person fails loudly");
    free(out);

    out = run("%s person status guest-1 maybe", bin);
    ok(out && out_rc(out) != 0 && strstr(out_body(out), "confirmed or provisional"),
       "invalid status is rejected");
    free(out);

    // ---- optional at-rest encryption + explicit migration ------------------
    char mdir[PATH_MAX], prdir[PATH_MAX], memfile[PATH_MAX], vecfile[PATH_MAX],
         graphfile[PATH_MAX], pfile[PATH_MAX], pefile[PATH_MAX];
    char qdir[PATH_MAX], qfile[PATH_MAX], sdir[PATH_MAX], sfile[PATH_MAX];
    char sedir[PATH_MAX], senfile[PATH_MAX], fmfile[PATH_MAX];
    snprintf(sedir, sizeof sedir, "%s/sensors", root);
    snprintf(senfile, sizeof senfile, "%s/sensors.json", sedir);
    char polfile[PATH_MAX];
    snprintf(polfile, sizeof polfile, "%s/policy.json", sedir);
    snprintf(fmfile, sizeof fmfile, "%s/fast/events.json", root);
    snprintf(mdir, sizeof mdir, "%s/memory", root);
    snprintf(prdir, sizeof prdir, "%s/presence", root);
    snprintf(memfile, sizeof memfile, "%s/memory.jsonl", mdir);
    snprintf(vecfile, sizeof vecfile, "%s/vectors.jsonl", mdir);
    snprintf(graphfile, sizeof graphfile, "%s/knowledge-graph.jsonl", mdir);
    snprintf(pfile, sizeof pfile, "%s/presence.json", prdir);
    snprintf(pefile, sizeof pefile, "%s/presence-events.json", prdir);
    snprintf(qdir, sizeof qdir, "%s/queue", root);
    snprintf(qfile, sizeof qfile, "%s/queue.jsonl", qdir);
    snprintf(sdir, sizeof sdir, "%s/schedule", root);
    snprintf(sfile, sizeof sfile, "%s/schedule.jsonl", sdir);
    kl_dir_create_p(mdir, 0700, NULL, 0);
    kl_dir_create_p(prdir, 0700, NULL, 0);
    kl_dir_create_p(qdir, 0700, NULL, 0);
    kl_dir_create_p(sdir, 0700, NULL, 0);
    kl_dir_create_p(sedir, 0700, NULL, 0);
    char fmfile_dir[PATH_MAX];
    snprintf(fmfile_dir, sizeof fmfile_dir, "%s/fast", root);
    kl_dir_create_p(fmfile_dir, 0700, NULL, 0);
    kl_env_set("KEPLER_SENSORS_DIR", sedir);
    kl_env_set("KEPLER_FAST_MEMORY_DIR", fmfile_dir);
    kl_env_set("KEPLER_MEMORY_DIR", mdir);
    kl_env_set("KEPLER_PRESENCE_DIR", prdir);
    kl_env_set("KEPLER_QUEUE_DIR", qdir);
    kl_env_set("KEPLER_SCHEDULE_DIR", sdir);
    kl_env_set("KEPLER_MEMORY_EMBED", "0");
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", NULL);
    out = run("%s memory set enc_key 'secret fact marker'", bin);
    ok(out && out_rc(out) == 0, "memory fixture with a secret fact is stored");
    free(out);
    write_text(vecfile,
               "{\"scope\":\"global\",\"key\":\"enc_key\",\"speaker\":\"\","
               "\"sig\":\"0123456789abcdef\",\"dim\":1,\"v\":\"AACAPw==\","
               "\"marker\":\"vector marker\"}\n");
    write_text(graphfile,
               "{\"rec\":\"node\",\"id\":\"n1\",\"type\":\"person\","
               "\"name\":\"GraphMarker\"}\n");
    write_text(pfile, "{\"marker\":\"persence marker\"}\n");
    write_text(pefile, "[{\"marker\":\"event marker\"}]\n");
    write_text(qfile, "{\"argv\":[\"echo\",\"queue marker\"]}\n");
    write_text(sfile, "{\"title\":\"schedule marker\"}\n");
    write_text(senfile, "{\"schema\":1,\"sensors\":[],\"marker\":\"sensor marker\"}\n");
    write_text(polfile, "{\"schema\":1,\"marker\":\"policy marker\"}\n");
    write_text(fmfile, "{\"schema\":1,\"events\":[],\"marker\":\"fast marker\"}\n");

    out = run("%s person encrypt", bin);
    ok(out && out_rc(out) != 0 && strstr(out_body(out), "passphrase"),
       "encrypt without a terminal passphrase fails loudly");
    free(out);
    out = run("KEPLER_ATREST_PASSPHRASE=short %s person encrypt", bin);
    ok(out && out_rc(out) != 0 &&
       strstr(out_body(out), "at least 8 characters"),
       "encrypt rejects a short passphrase");
    free(out);

    out = run("KEPLER_ATREST_PASSPHRASE=cli-pass-123 %s person encrypt --json",
              bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"action\":\"encrypt\"") &&
       strstr(out_body(out), "\"changed\":13"),
       "person encrypt converts all personal/sensor/memory stores");
    free(out);

    const char *files[13] = { pp, fp, vp, memfile, vecfile, graphfile, pfile,
                              pefile, qfile, sfile, senfile, polfile, fmfile };
    const char *leaks[13] = { "lives in Tver", "Alice", "Alice",
                              "secret fact marker", "vector marker",
                              "GraphMarker", "persence marker",
                              "event marker", "queue marker",
                              "schedule marker", "sensor marker",
                              "policy marker", "fast marker" };
    int all_enc = 1;
    for (int i = 0; i < 13; i++) {
        char *t = read_text(files[i]);
        if (!t || strncmp(t, "KEPLER-ATREST-V1", 16) != 0 ||
            strstr(t, leaks[i]) != NULL)
            all_enc = 0;
        free(t);
    }
    ok(all_enc, "every store is an envelope and contains no plaintext markers");

    out = run("%s person list", bin);
    ok(out && out_rc(out) != 0 &&
       strstr(out_body(out), "encrypted store needs a passphrase"),
       "encrypted person store cannot be read without a passphrase");
    free(out);
    out = run("KEPLER_ATREST_PASSPHRASE=wrong-pass-xyz %s person list", bin);
    ok(out && out_rc(out) != 0 &&
       strstr(out_body(out), "wrong passphrase or corrupted data"),
       "encrypted person store rejects the wrong passphrase");
    free(out);
    out = run("KEPLER_ATREST_PASSPHRASE=cli-pass-123 %s person list --json",
              bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "\"name\":\"guest-1\""),
       "encrypted person store opens with the right passphrase");
    free(out);
    out = run("KEPLER_ATREST_PASSPHRASE=cli-pass-123 %s memory list --json",
              bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "secret fact marker"),
       "encrypted memory store opens with the right passphrase");
    free(out);
    out = run("KEPLER_ATREST_PASSPHRASE=cli-pass-123 %s memory set enc_key2 "
              "'second fact marker'", bin);
    free(out);
    out = run("KEPLER_ATREST_PASSPHRASE=cli-pass-123 %s memory list --json",
              bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "second fact marker"),
       "writes to an encrypted memory store stay encrypted");
    free(out);
    char *mt = read_text(memfile);
    ok(mt && strncmp(mt, "KEPLER-ATREST-V1", 16) == 0 &&
       !strstr(mt, "second fact marker"),
       "updated memory file remains an envelope");
    free(mt);

    out = run("KEPLER_ATREST_PASSPHRASE=cli-pass-123 %s person decrypt --json",
              bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"action\":\"decrypt\"") &&
       strstr(out_body(out), "\"changed\":13"),
       "person decrypt restores all personal/sensor/memory stores to plaintext");
    free(out);
    int all_plain = 1;
    for (int i = 0; i < 13; i++) {
        char *t = read_text(files[i]);
        if (!t || strncmp(t, "KEPLER-ATREST-V1", 16) == 0)
            all_plain = 0;
        free(t);
    }
    char *pplain = read_text(pp);
    ok(all_plain && pplain && strstr(pplain, "guest-1") != NULL,
       "plaintext stores are readable after decryption");
    free(pplain);

    FILE *f = fopen(pp, "wb");
    if (f) { fputs("{bad", f); fclose(f); }
    out = run("%s person list", bin);
    ok(out && out_rc(out) != 0 && strstr(out_body(out), "malformed JSON"),
       "malformed store fails loudly");
    free(out);

    printf("\nperson cli: %s (%d failures)\n",
           fails ? "FAILED" : "all checks passed", fails);
    return fails ? 1 : 0;
}
#endif
