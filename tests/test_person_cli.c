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
    snprintf(full, sizeof full, "%s 2>&1", cmd);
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
