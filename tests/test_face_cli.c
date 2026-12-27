#if defined(_WIN32)
// POSIX-only integration harness (shell scripts, popen or POSIX temp/files);
// Windows coverage tracks docs/open-issues.md.
#include <stdio.h>
int main(void) {
    printf("SKIP test_face_cli: POSIX integration harness\n");
    return 0;
}
#else
// test_face_cli — `kepler face list|enroll|identify|forget|role|transfer`
// against the built manager binary. Book commands and error paths run without
// models (no YuNet/SFace required); the face book lives under an isolated HOME.
#define _GNU_SOURCE
#include "face_profile.h"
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

static int out_rc(const char *out) {
    return out ? atoi(out) : -1;
}

static const char *out_body(const char *out) {
    if (!out) return "";
    const char *c = strchr(out, ':');
    return c ? c + 1 : out;
}

static int write_bytes(const char *path, const unsigned char *data,
                       size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int good = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) good = 0;
    return good ? 0 : -1;
}

// Minimal 1x1 24-bit BMP so image loading succeeds without model files.
static int write_tiny_bmp(const char *path) {
    unsigned char bmp[58];
    memset(bmp, 0, sizeof bmp);
    bmp[0] = 'B'; bmp[1] = 'M';
    bmp[2] = 58;
    bmp[10] = 54;
    bmp[14] = 40;
    bmp[18] = 1; bmp[22] = 1;
    bmp[26] = 1; bmp[28] = 24;
    bmp[34] = 4;
    bmp[54] = 0x20; bmp[55] = 0x60; bmp[56] = 0x90;
    return write_bytes(path, bmp, sizeof bmp);
}

static int seed_book(const char *prof, char *err, size_t cap) {
    FaceBook *b = face_book_load(err, cap);
    if (!b) return -1;
    float v[128];
    memset(v, 0, sizeof v);
    v[0] = 1.0f;
    int rc = face_book_add_role(b, "Alice", NULL, v, 128, err, cap);
    memset(v, 0, sizeof v);
    v[0] = 0.9f; v[1] = 0.1f;
    if (!rc) rc = face_book_add_role(b, "Alice", NULL, v, 128, err, cap);
    memset(v, 0, sizeof v);
    v[1] = 1.0f;
    if (!rc) rc = face_book_add_role(b, "Bob", "member", v, 128, err, cap);
    memset(v, 0, sizeof v);
    v[2] = 1.0f;
    if (!rc) rc = face_book_add_role(b, "Carol", "guest", v, 128, err, cap);
    if (!rc) rc = face_book_save(b, err, cap);
    face_book_free(b);
    (void)prof;
    return rc ? -1 : 0;
}

static int mode_is(const char *path, unsigned mode) {
    struct stat st;
    return stat(path, &st) == 0 && (st.st_mode & 0777) == mode;
}

int main(void) {
    const char *bin = getenv("KLLM_KEPLER_BIN");
    if (!bin) bin = "./tools/kepler";
    char *root = test_mkdtemp("kface");
    if (!root) { fprintf(stderr, "test_face_cli: temp dir failed\n"); return 1; }
    char home[PATH_MAX], prof[PATH_MAX], bmp[PATH_MAX], nope[PATH_MAX];
    snprintf(home, sizeof home, "%s/home", root);
    snprintf(prof, sizeof prof,
             "%s/.local/share/kepler/faces/reference.json", home);
    snprintf(bmp, sizeof bmp, "%s/face.bmp", root);
    snprintf(nope, sizeof nope, "%s/no-such-image.png", root);
    if (kl_dir_create_p(home, 0700, NULL, 0) != 0 ||
        write_tiny_bmp(bmp) != 0) {
        fprintf(stderr, "test_face_cli: fixture setup failed\n");
        return 1;
    }
    kl_env_set("HOME", home);
    kl_env_set("XDG_DATA_HOME", NULL);
    kl_env_set("KEPLER_FACE_PROFILE", NULL);
    kl_env_set("KEPLER_YUNET_MODEL", NULL);
    kl_env_set("KEPLER_SFACE_MODEL", NULL);

    // ---- empty book and dispatch -------------------------------------------
    char *out = run("%s face", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "no enrolled faces") &&
       strstr(out_body(out), "kepler face enroll NAME IMAGE") &&
       access(prof, F_OK) != 0,
       "empty: bare face lists nothing and creates no book");
    free(out);

    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"faces\":[]") &&
       strstr(out_body(out), "\"count\":0"),
       "empty: list --json reports an empty array and count");
    free(out);

    out = run("%s face --help", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "usage: kepler face [list|enroll|identify|forget|role|transfer]") &&
       strstr(out_body(out), "enroll NAME IMAGE") &&
       strstr(out_body(out), "transfer FROM TO"),
       "help: face --help lists the subcommands");
    free(out);

    out = run("%s face help", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "KEPLER_FACE_PROFILE"),
       "help: face help mentions the private book path override");
    free(out);

    out = run("%s help", bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "face"),
       "help: kepler help mentions the face command");
    free(out);

    out = run("%s face nope", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "unknown subcommand 'nope'"),
       "dispatch: unknown subcommand is rejected");
    free(out);

    out = run("%s face --nope", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "unknown option --nope"),
       "dispatch: unknown face option is rejected");
    free(out);

    out = run("%s face list extra", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "unexpected argument"),
       "list: extra argument is rejected");
    free(out);

    // ---- argument and missing-model errors ---------------------------------
    out = run("%s face enroll", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "usage: kepler face enroll NAME IMAGE"),
       "enroll: missing NAME/IMAGE prints usage");
    free(out);

    out = run("%s face enroll Alice", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "usage: kepler face enroll NAME IMAGE"),
       "enroll: missing IMAGE prints usage");
    free(out);

    out = run("%s face enroll Bad:Name %s --role owner", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "name must be"),
       "enroll: invalid name rejected before opening models");
    free(out);

    out = run("%s face enroll Alice %s --role boss", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "role must be owner, member or guest"),
       "enroll: invalid --role is rejected");
    free(out);

    out = run("%s face enroll Alice %s --role", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "--role needs a value"),
       "enroll: --role without a value is rejected");
    free(out);

    out = run("%s face enroll Alice %s --role owner --role guest", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "--role given twice"),
       "enroll: duplicate --role is rejected");
    free(out);

    out = run("%s face enroll Alice %s --bogus", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "unknown option --bogus"),
       "enroll: unknown option is rejected");
    free(out);

    out = run("%s face enroll Alice %s extra", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "unexpected argument"),
       "enroll: extra argument is rejected");
    free(out);

    out = run("%s face enroll Alice %s", bin, nope);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "cannot decode image"),
       "enroll: missing image fails before model discovery");
    free(out);

    out = run("%s face enroll Alice %s", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "yunet") &&
       access(prof, F_OK) != 0,
       "enroll: valid image without models reports missing yunet");
    free(out);

    out = run("%s face enroll Alice %s --json", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "yunet"),
       "enroll: --json still fails cleanly when yunet is missing");
    free(out);

    out = run("%s face identify", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "usage: kepler face identify IMAGE"),
       "identify: missing IMAGE prints usage");
    free(out);

    out = run("%s face identify %s", bin, nope);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "cannot decode image"),
       "identify: missing image fails before model discovery");
    free(out);

    out = run("%s face identify %s", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "yunet"),
       "identify: valid image without models reports missing yunet");
    free(out);

    out = run("%s face identify %s --threshold nope", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "invalid number: nope"),
       "identify: non-numeric threshold is rejected");
    free(out);

    out = run("%s face identify %s --threshold", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "--threshold needs a value"),
       "identify: --threshold without value is rejected");
    free(out);

    out = run("%s face identify %s --threshold 5", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "threshold must be between -1 and 1"),
       "identify: out-of-range threshold is rejected");
    free(out);

    out = run("%s face identify %s --margin -0.1", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "margin must be between 0 and 2"),
       "identify: negative margin is rejected");
    free(out);

    out = run("%s face identify %s --margin 3", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "margin must be between 0 and 2"),
       "identify: oversized margin is rejected");
    free(out);

    out = run("%s face identify %s --bogus", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "unknown option --bogus"),
       "identify: unknown option is rejected");
    free(out);

    out = run("%s face identify %s extra", bin, bmp);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "unexpected argument"),
       "identify: extra argument is rejected");
    free(out);

    // ---- seeded book: list, roles, forget, transfer ------------------------
    char err[256] = {0};
    ok(seed_book(prof, err, sizeof err) == 0 && mode_is(prof, 0600),
       "seed: face book saved with mode 0600");
    out = run("%s face list", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "Alice") &&
       strstr(out_body(out), "owner") &&
       strstr(out_body(out), "2 prints") &&
       strstr(out_body(out), "Bob") &&
       strstr(out_body(out), "member") &&
       strstr(out_body(out), "Carol") &&
       strstr(out_body(out), "guest") &&
       !strstr(out_body(out), "embedding"),
       "list: shows people, roles and print counts without embeddings");
    free(out);

    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"count\":3") &&
       strstr(out_body(out), "\"name\":\"Alice\",\"role\":\"owner\",\"prints\":2") &&
       strstr(out_body(out), "\"name\":\"Bob\",\"role\":\"member\",\"prints\":1") &&
       strstr(out_body(out), "\"name\":\"Carol\",\"role\":\"guest\",\"prints\":1") &&
       !strstr(out_body(out), "embedding"),
       "list --json: machine-readable names, roles, prints and count");
    free(out);

    // A missing model must not alter the book on enroll/identify failure.
    out = run("%s face enroll Alice %s", bin, bmp);
    ok(out && out_rc(out) == 1 && strstr(out_body(out), "yunet"),
       "seed: enroll without models fails cleanly");
    free(out);
    out = run("%s face identify %s", bin, bmp);
    ok(out && out_rc(out) == 1 && strstr(out_body(out), "yunet"),
       "seed: identify without models fails cleanly");
    free(out);
    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"count\":3") &&
       strstr(out_body(out), "\"prints\":2"),
       "seed: failed enroll/identify left the book untouched");
    free(out);

    out = run("%s face forget", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "usage: kepler face forget NAME"),
       "forget: missing NAME prints usage");
    free(out);

    out = run("%s face forget Nobody", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "no such face 'Nobody'"),
       "forget: unknown person is rejected");
    free(out);

    out = run("%s face forget Bob --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"ok\":true") &&
       strstr(out_body(out), "\"forgot\":\"Bob\""),
       "forget: --json reports the removed person");
    free(out);

    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"count\":2") &&
       !strstr(out_body(out), "\"Bob\""),
       "forget: Bob disappears from the book");
    free(out);

    out = run("%s face role", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "usage: kepler face role NAME ROLE"),
       "role: missing arguments print usage");
    free(out);

    out = run("%s face role Alice boss", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "role must be owner, member or guest"),
       "role: invalid role is rejected");
    free(out);

    out = run("%s face role Nobody member", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "unknown person"),
       "role: unknown person is rejected");
    free(out);

    out = run("%s face role Alice guest --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"name\":\"Alice\",\"role\":\"guest\""),
       "role: --json changes the role");
    free(out);

    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"name\":\"Alice\",\"role\":\"guest\""),
       "role: list reflects the new role");
    free(out);

    out = run("%s face role Alice owner", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "role 'Alice' -> owner"),
       "role: owner role can be restored");
    free(out);

    out = run("%s face role Carol owner", bin);
    ok(out && out_rc(out) == 0,
       "role: setting a second owner transfers ownership");
    free(out);
    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"name\":\"Carol\",\"role\":\"owner\"") &&
       strstr(out_body(out), "\"name\":\"Alice\",\"role\":\"member\""),
       "role: previous owner is demoted to member");
    free(out);
    out = run("%s face role Alice owner", bin);
    ok(out && out_rc(out) == 0,
       "role: ownership restored to Alice");
    free(out);

    out = run("%s face transfer", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "usage: kepler face transfer FROM TO"),
       "transfer: missing names print usage");
    free(out);

    out = run("%s face transfer Bob Alice", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "only the current owner"),
       "transfer: non-owner cannot transfer ownership");
    free(out);

    out = run("%s face transfer Alice Nobody", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "unknown person"),
       "transfer: target must already be enrolled");
    free(out);

    out = run("%s face transfer Alice Carol --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"from\":\"Alice\"") &&
       strstr(out_body(out), "\"to\":\"Carol\""),
       "transfer: --json hands owner to an enrolled person");
    free(out);

    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"name\":\"Carol\",\"role\":\"owner\"") &&
       strstr(out_body(out), "\"name\":\"Alice\",\"role\":\"member\""),
       "transfer: book reflects the new owner and demoted member");
    free(out);

    out = run("%s face transfer Carol Alice", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "transferred owner: 'Carol' -> 'Alice'"),
       "transfer: owner can hand ownership back");
    free(out);

    // Alice has two prints; forgetting removes all of them at once.
    out = run("%s face forget Alice --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"forgot\":\"Alice\""),
       "forget: removes every print of a multi-print person");
    free(out);

    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"count\":1") &&
       strstr(out_body(out), "\"name\":\"Carol\"") &&
       !strstr(out_body(out), "\"Alice\"") &&
       mode_is(prof, 0600),
       "forget: Alice is gone, Carol remains, book stays 0600");
    free(out);

    out = run("%s face forget Carol", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "forgot 'Carol'"),
       "forget: last person removed");
    free(out);

    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"count\":0"),
       "forget: empty book after removing everyone");
    free(out);

    // ---- malformed book ----------------------------------------------------
    const char *bad = "{not json";
    ok(write_bytes(prof, (const unsigned char *)bad, strlen(bad)) == 0,
       "fixture: malformed book written");
    out = run("%s face list", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "malformed"),
       "book: malformed JSON makes list fail loudly");
    free(out);

    out = run("%s face list --json", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "malformed"),
       "book: malformed JSON fails list --json loudly");
    free(out);

    out = run("%s face forget Alice", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "malformed"),
       "book: malformed JSON makes forget fail loudly");
    free(out);

    out = run("%s face role Alice owner", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "malformed"),
       "book: malformed JSON makes role fail loudly");
    free(out);

    printf(fails ? "test_face_cli: %d failure(s)\n"
                 : "test_face_cli: all checks passed\n", fails);
    free(root);
    return fails ? 1 : 0;
}
#endif
