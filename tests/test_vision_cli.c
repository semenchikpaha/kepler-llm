#if defined(_WIN32)
// POSIX-only integration harness (shell scripts, fd redirection, popen or
// POSIX temp/files); Windows coverage tracks docs/open-issues.md.
#include <stdio.h>
int main(void) {
    printf("SKIP test_vision_cli: POSIX integration harness\n");
    return 0;
}
#else
// test_vision_cli — `kepler vision status|list|check|pull` against the built
// manager binary. No model is loaded: discovery, manifests, pinned URLs and
// file:// pull verification only, with isolated HOME directories.
#define _GNU_SOURCE
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kl_platform.h"
#include "test_util.h"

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

static int mkdir_p(const char *path) {
    return kl_dir_create_p(path, 0755, NULL, 0);
}

static int write_file(const char *path, const char *data) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(data);
    int ok = fwrite(data, 1, n, f) == n;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

static int make_sparse(const char *path, unsigned long long bytes) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int ok = ftruncate(fileno(f), (off_t)bytes) == 0;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

int main(void) {
    const char *bin = getenv("KLLM_KEPLER_BIN");
    if (!bin) bin = "./tools/kepler";
    char *root = test_mkdtemp("kvision");
    if (!root) { fprintf(stderr, "test_vision_cli: temp dir failed\n"); return 1; }
    char empty_home[PATH_MAX], fix_home[PATH_MAX], pull_home[PATH_MAX];
    char mirror[PATH_MAX], badmirror[PATH_MAX];
    snprintf(empty_home, sizeof empty_home, "%s/empty", root);
    snprintf(fix_home, sizeof fix_home, "%s/fix", root);
    snprintf(pull_home, sizeof pull_home, "%s/pull", root);
    snprintf(mirror, sizeof mirror, "%s/mirror", root);
    snprintf(badmirror, sizeof badmirror, "%s/badmirror", root);
    mkdir_p(empty_home);
    mkdir_p(fix_home);
    mkdir_p(pull_home);

    kl_env_set("KEPLER_YUNET_MODEL", NULL);
    kl_env_set("KEPLER_SFACE_MODEL", NULL);
    kl_env_set("KEPLER_PERSON_MODEL", NULL);
    kl_env_set("KEPLER_NANODET_MODEL", NULL);
    kl_env_set("KEPLER_VISION_MIRROR", NULL);
    kl_env_set("KEPLER_PERCEPTION_MODEL", NULL);
    kl_env_set("KEPLER_PERCEPTION_MANIFEST", NULL);

    // ---- empty HOME ----
    kl_env_set("HOME", empty_home);
    char *out = run("%s vision status --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"yunet\":{\"ready\":false,\"found\":false") &&
       strstr(out_body(out), "\"sface\":{\"ready\":false") &&
       strstr(out_body(out), "\"person\":{\"ready\":false") &&
       strstr(out_body(out), "\"nanodet\":{\"ready\":false") &&
       strstr(out_body(out), "\"input_width\":640") &&
       strstr(out_body(out), "\"input_height\":112"),
       "empty: status --json reports all heads missing with dimensions");
    free(out);

    out = run("%s vision", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "perception models") &&
       strstr(out_body(out), "yunet") &&
       strstr(out_body(out), "not ready") &&
       strstr(out_body(out), "kepler vision pull yunet"),
       "empty: bare vision defaults to human status with pull hint");
    free(out);

    out = run("%s vision check", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "yunet: not ready") &&
       strstr(out_body(out), "sface: not ready") &&
       strstr(out_body(out), "person: not ready") &&
       strstr(out_body(out), "nanodet: not ready"),
       "empty: check fails and names every head");
    free(out);

    out = run("%s vision check yunet", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "yunet: not ready") &&
       !strstr(out_body(out), "sface:"),
       "empty: check yunet filters to one head");
    free(out);

    out = run("%s vision check --json yunet", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "\"yunet\":{\"ready\":false") &&
       strstr(out_body(out), "no model (run: kepler vision pull yunet)") &&
       !strstr(out_body(out), "\"sface\""),
       "empty: check --json is machine-readable");
    free(out);

    out = run("%s vision check bogus", bin);
    ok(out && out_rc(out) == 1, "empty: unknown check target is rejected");
    free(out);

    out = run("%s vision list", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "yunet") &&
       strstr(out_body(out), "sface") &&
       strstr(out_body(out), "nanodet") &&
       strstr(out_body(out), "MIT") &&
       strstr(out_body(out), "Apache-2.0") &&
       strstr(out_body(out), "missing"),
       "empty: list shows packages, licenses and missing status");
    free(out);

    out = run("%s vision list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"packages\":[") &&
       strstr(out_body(out), "\"name\":\"yunet\"") &&
       strstr(out_body(out), "\"bytes\":232589") &&
       strstr(out_body(out), "\"installed\":false") &&
       strstr(out_body(out), "\"installed\":[]"),
       "empty: list --json is valid catalogue shape");
    free(out);

    out = run("%s vision pull all --dry-run", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "opencv/face_detection_yunet/resolve/"
                             "3cc26e7f1014a5ee5d74a42acee58bafc9d0a310/"
                             "face_detection_yunet_2023mar.onnx") &&
       strstr(out_body(out), "opencv/face_recognition_sface/resolve/"
                             "3d7082438a6e4551e840c9b2bb60b71e8da4b524/"
                             "face_recognition_sface_2021dec.onnx") &&
       strstr(out_body(out), "opencv/person_detection_mediapipe/resolve/"
                             "531b6da87204aa40aa5cc680b4d032dd09b5055e/"
                             "person_detection_mediapipe_2023mar.onnx") &&
       strstr(out_body(out), "opencv/object_detection_nanodet/resolve/"
                             "5bfd47077350a726ad440dd7bd1e1e35e8ebcfb2/"
                             "object_detection_nanodet_2022nov.onnx") &&
       strstr(out_body(out), "8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4") &&
       strstr(out_body(out), "would write manifest") &&
       strstr(out_body(out), "model.onnx"),
       "empty: pull --dry-run maps pinned URLs, hashes and manifests");
    free(out);

    out = run("%s vision pull face --dry-run", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "yunet") &&
       !strstr(out_body(out), "sface") &&
       !strstr(out_body(out), "nanodet"),
       "empty: face alias selects the YuNet package");
    free(out);

    out = run("%s vision pull mediapipe --dry-run", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "mediapipe-person") &&
       !strstr(out_body(out), "yunet"),
       "empty: mediapipe alias selects the person package");
    free(out);

    out = run("KEPLER_VISION_MIRROR=file:///tmp/mirror %s vision pull sface "
              "--dry-run", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "file:///tmp/mirror/opencv/face_recognition_sface"),
       "empty: KEPLER_VISION_MIRROR overrides the default mirror");
    free(out);

    out = run("%s vision pull --help", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "kepler vision pull") &&
       strstr(out_body(out), "yunet") &&
       strstr(out_body(out), "nanodet"),
       "empty: pull --help lists the packages");
    free(out);

    char probe[PATH_MAX];
    snprintf(probe, sizeof probe, "%s/.local/share/kepler/perception",
             empty_home);
    ok(access(probe, F_OK) != 0, "empty: dry-run creates no directories");

    out = run("%s vision pull nosuch", bin);
    ok(out && out_rc(out) == 1, "empty: unknown package is rejected");
    free(out);
    out = run("%s vision pull --bogus all", bin);
    ok(out && out_rc(out) == 1, "empty: unknown pull option is rejected");
    free(out);
    out = run("%s vision nope", bin);
    ok(out && out_rc(out) == 1, "empty: unknown subcommand is rejected");
    free(out);
    out = run("%s vision --nope", bin);
    ok(out && out_rc(out) == 1, "empty: unknown vision option is rejected");
    free(out);
    out = run("%s vision help", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "kepler vision [status|list|check|pull]"),
       "empty: help lists the subcommands");
    free(out);

    out = run("%s help", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "vision [status|list|check|pull]"),
       "empty: manager help mentions vision");
    free(out);

    // ---- fixture HOME: discovery, manifests, env override ----
    char ydir[PATH_MAX], p[PATH_MAX];
    snprintf(ydir, sizeof ydir,
             "%s/.local/share/kepler/perception/yunet", fix_home);
    mkdir_p(ydir);
    snprintf(p, sizeof p, "%s/model.onnx", ydir);
    write_file(p, "face graph");
    snprintf(p, sizeof p, "%s/kepler.json", ydir);
    write_file(p, "{\"kind\":\"perception\",\"family\":\"yunet\","
                  "\"graph\":\"model.onnx\",\"input_width\":640,"
                  "\"input_height\":640}\n");

    kl_env_set("HOME", fix_home);
    out = run("%s vision status --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"yunet\":{\"ready\":true,\"found\":true") &&
       strstr(out_body(out), "\"sface\":{\"ready\":false") &&
       strstr(out_body(out), ydir),
       "fixture: status finds the installed YuNet manifest");
    free(out);

    out = run("%s vision check yunet", bin);
    ok(out && out_rc(out) == 0 && strstr(out_body(out), "yunet: ready") &&
       !strstr(out_body(out), "sface:"),
       "fixture: check yunet passes");
    free(out);

    out = run("%s vision check", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "yunet: ready") &&
       strstr(out_body(out), "sface: not ready"),
       "fixture: check fails while another head is missing");
    free(out);

    out = run("%s vision status", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "YuNet 2023mar face detector") &&
       strstr(out_body(out), "MIT") &&
       strstr(out_body(out), "ready") &&
       strstr(out_body(out), "graph:") &&
       strstr(out_body(out), ydir),
       "fixture: human status shows package note, license and graph path");
    free(out);

    out = run("%s vision list --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"name\":\"yunet\"") &&
       strstr(out_body(out), "\"installed\":true") &&
       strstr(out_body(out), "\"ready\":true"),
       "fixture: list --json marks the installed package ready");
    free(out);

    // An alternative directory (not the preferred "sface" name) whose
    // manifest names the sface family is discovered too.
    char alt[PATH_MAX];
    snprintf(alt, sizeof alt,
             "%s/.local/share/kepler/perception/alt-face", fix_home);
    mkdir_p(alt);
    snprintf(p, sizeof p, "%s/face.onnx", alt);
    write_file(p, "embed graph");
    snprintf(p, sizeof p, "%s/kepler.json", alt);
    write_file(p, "{\"kind\":\"perception\",\"family\":\"sface\","
                  "\"graph\":\"face.onnx\",\"input_width\":112,"
                  "\"input_height\":112,\"output_dim\":128}\n");
    out = run("%s vision check sface --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"sface\":{\"ready\":true"),
       "fixture: family scan finds a non-default directory");
    free(out);
    snprintf(p, sizeof p, "%s/face.onnx", alt);
    unlink(p);
    out = run("%s vision check sface", bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "graph missing"),
       "fixture: alternate directory with missing graph reports not ready");
    free(out);

    // Person env override pointing at a bare graph file; defaults come from
    // the family spec when no manifest is present.
    char pfile[PATH_MAX];
    snprintf(pfile, sizeof pfile, "%s/person.onnx", fix_home);
    write_file(pfile, "person graph");
    out = run("KEPLER_PERSON_MODEL=%s %s vision check person --json", pfile,
              bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"person\":{\"ready\":true"),
       "fixture: KEPLER_PERSON_MODEL override makes person ready");
    free(out);
    out = run("KEPLER_PERSON_MODEL=%s %s vision status --json", pfile, bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"person\":{\"ready\":true") &&
       strstr(out_body(out), "\"input_width\":224") &&
       strstr(out_body(out), pfile),
       "fixture: env override reports family default input size");
    free(out);

    // Explicit override wins over a valid installed directory, and its
    // failure is reported instead of silently using the install.
    out = run("KEPLER_YUNET_MODEL=/no/such/face.onnx %s vision check yunet",
              bin);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "graph missing: /no/such/face.onnx"),
       "fixture: bad env override does not fall back to the install");
    free(out);

    // Malformed manifest is reported, not treated as missing silently.
    char ndir[PATH_MAX];
    snprintf(ndir, sizeof ndir,
             "%s/.local/share/kepler/perception/nanodet", fix_home);
    mkdir_p(ndir);
    snprintf(p, sizeof p, "%s/model.onnx", ndir);
    write_file(p, "obj graph");
    snprintf(p, sizeof p, "%s/kepler.json", ndir);
    write_file(p, "{not json\n");
    out = run("%s vision status --json", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "\"nanodet\":{\"ready\":false") &&
       strstr(out_body(out), "bad manifest"),
       "fixture: malformed manifest fails readiness with a reason");
    free(out);
    snprintf(p, sizeof p, "%s/kepler.json", ndir);
    write_file(p, "{\"kind\":\"perception\",\"family\":\"nanodet\","
                  "\"graph\":\"model.onnx\",\"input_width\":416,"
                  "\"input_height\":416}\n");
    out = run("%s vision check nanodet", bin);
    ok(out && out_rc(out) == 0 &&
       strstr(out_body(out), "nanodet: ready"),
       "fixture: repaired nanodet manifest becomes ready");
    free(out);

    // ---- pull from a local file:// mirror: wrong bytes fail SHA check ----
    kl_env_set("HOME", pull_home);
    const char *yunet_repo = "opencv/face_detection_yunet";
    const char *yunet_rev = "3cc26e7f1014a5ee5d74a42acee58bafc9d0a310";
    snprintf(p, sizeof p, "%s/%s/resolve/%s", mirror, yunet_repo, yunet_rev);
    mkdir_p(p);
    snprintf(p, sizeof p, "%s/%s/resolve/%s/face_detection_yunet_2023mar.onnx",
             mirror, yunet_repo, yunet_rev);
    ok(make_sparse(p, 232589ULL) == 0,
       "mirror: create same-size sparse yunet graph");
    char muri[PATH_MAX + 16];
    snprintf(muri, sizeof muri, "file://%s", mirror);
    out = run("%s vision pull yunet --mirror %s", bin, muri);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "sha256 mismatch"),
       "pull: wrong bytes fail SHA-256 verification");
    free(out);
    char path[PATH_MAX];
    snprintf(path, sizeof path,
             "%s/.local/share/kepler/perception/yunet/model.onnx", pull_home);
    ok(access(path, F_OK) != 0, "pull: failed SHA leaves no model.onnx");
    snprintf(path, sizeof path,
             "%s/.local/share/kepler/perception/yunet/model.onnx.part",
             pull_home);
    ok(access(path, F_OK) != 0, "pull: failed SHA leaves no .part file");
    snprintf(path, sizeof path,
             "%s/.local/share/kepler/perception/yunet/kepler.json", pull_home);
    ok(access(path, F_OK) != 0, "pull: failed SHA writes no manifest");

    // Size mismatch fails before hashing.
    snprintf(p, sizeof p, "%s/%s/resolve/%s", badmirror, yunet_repo, yunet_rev);
    mkdir_p(p);
    snprintf(p, sizeof p, "%s/%s/resolve/%s/face_detection_yunet_2023mar.onnx",
             badmirror, yunet_repo, yunet_rev);
    ok(make_sparse(p, 100ULL) == 0, "mirror: create wrong-size sparse graph");
    out = run("%s vision pull yunet --mirror file://%s", bin, badmirror);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "size mismatch"),
       "pull: wrong size is rejected");
    free(out);

    // Missing mirror file fails cleanly.
    out = run("%s vision pull sface --mirror file://%s", bin, badmirror);
    ok(out && out_rc(out) == 1 &&
       strstr(out_body(out), "cannot open local file"),
       "pull: missing mirror file fails with a clear error");
    free(out);
    snprintf(path, sizeof path,
             "%s/.local/share/kepler/perception/sface/model.onnx.part",
             pull_home);
    ok(access(path, F_OK) != 0, "pull: missing file leaves no .part behind");

    printf(fails ? "test_vision_cli: %d failure(s)\n"
                 : "test_vision_cli: all checks passed\n", fails);
    return fails ? 1 : 0;
}
#endif
