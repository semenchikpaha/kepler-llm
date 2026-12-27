// test_face_profile — private face book: enrolment, roles, identification
// with threshold/margin, 0600 JSON persistence and malformed-file handling.
#include "face_profile.h"
#include "kl_platform.h"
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

static float *basis(int dim, int idx) {
    float *v = calloc((size_t)dim, sizeof *v);
    if (v) v[idx] = 1.0f;
    return v;
}

static void write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

int main(void) {
    char *root = test_mkdtemp("fp");
    if (!root) { fprintf(stderr, "test_face_profile: temp dir failed\n"); return 1; }
    char path[PATH_MAX], err[256];
    snprintf(path, sizeof path, "%s/faces/reference.json", root);
    kl_env_set("KEPLER_FACE_PROFILE", path);

    FaceBook *b = face_book_load(err, sizeof err);
    check(b != NULL && face_book_count(b) == 0,
          "missing book loads empty");
    check(!strcmp(face_profile_path(), path), "env override sets the path");

    const int dim = 128;
    float *e1 = basis(dim, 0);
    float *e2 = basis(dim, 1);
    float *e3 = basis(dim, 2);
    float *e4 = basis(dim, 3);
    check(e1 && e2 && e3 && e4, "allocate test vectors");

    check(face_book_add(b, "Alice", e1, dim, err, sizeof err) == 0,
          "first person enrolled");
    check(!strcmp(face_book_role(b, "Alice"), "owner"),
          "first person defaults to owner");
    check(face_book_add(b, "Alice", e1, dim, err, sizeof err) == 0 &&
          face_book_count(b) == 2,
          "second print appends for the same person");
    // A blended print moves the centroid slightly towards e2.
    float blend[128] = {0};
    blend[0] = 0.8f; blend[1] = 0.6f;
    check(face_book_add(b, "Alice", blend, dim, err, sizeof err) == 0,
          "blended print accepted and normalised");
    check(face_book_add(b, "Bob", e2, dim, err, sizeof err) == 0,
          "second person enrolled");
    check(!strcmp(face_book_role(b, "Bob"), "member"),
          "second person defaults to member");
    check(!strcmp(face_book_owner(b), "Alice"), "owner stays Alice");
    check(face_book_unique_count(b) == 2 &&
          face_book_unique_prints(b, 0) == 3 &&
          !strcmp(face_book_unique_name(b, 1), "Bob"),
          "unique people and print counts reported");

    // Explicit role conflict rules.
    float e5[128] = {0}; e5[4] = 1.0f;
    check(face_book_add_role(b, "Carol", "owner", e5, dim, err, sizeof err) == -1 &&
          strstr(err, "owner \"Alice\" already exists"),
          "second owner requires explicit transfer");
    check(face_book_add_role(b, "Bob", "owner", e2, dim, err, sizeof err) == -1,
          "existing person cannot silently change role");
    check(face_book_transfer_owner(b, "Bob", "Alice", err, sizeof err) == -1,
          "non-owner cannot transfer ownership");
    check(face_book_transfer_owner(b, "Alice", "Bob", err, sizeof err) == 0 &&
          !strcmp(face_book_role(b, "Bob"), "owner") &&
          !strcmp(face_book_role(b, "Alice"), "member"),
          "owner transfer demotes the previous owner");
    check(face_book_set_role(b, "Alice", "guest", err, sizeof err) == 0 &&
          !strcmp(face_book_role(b, "Alice"), "guest"),
          "set_role changes role");
    check(face_book_set_role(b, "Nobody", "member", err, sizeof err) == -1,
          "set_role rejects unknown person");
    check(face_book_set_role(b, "Alice", "boss", err, sizeof err) == -1,
          "set_role rejects invalid role");

    // Identification with threshold and margin.
    float score = -9.0f;
    int ui = face_book_identify_ex(b, e1, dim, 0.363f, 0.05f, &score);
    check(ui == 0 && !strcmp(face_book_unique_name(b, ui), "Alice") &&
          score > 0.9f,
          "e1 identifies Alice with a high score");
    ui = face_book_identify_ex(b, e2, dim, 0.363f, 0.05f, &score);
    check(ui == 1 && !strcmp(face_book_unique_name(b, ui), "Bob") &&
          score > 0.99f,
          "e2 identifies Bob");
    ui = face_book_identify_ex(b, e4, dim, 0.363f, 0.05f, &score);
    check(ui == -1 && score < 0.2f,
          "orthogonal vector is rejected by threshold");
    float mid[128] = {0};
    mid[0] = 0.70710678f; mid[1] = 0.70710678f;
    ui = face_book_identify_ex(b, mid, dim, 0.5f, 0.3f, &score);
    check(ui == -1 && score > 0.7f,
          "ambiguous vector is rejected by margin");
    check(face_book_identify(b, e1, dim, 0.363f, 0.05f) == 0,
          "identify() wrapper agrees");

    // Input validation.
    float zero[128] = {0};
    float bad[128] = {0}; bad[0] = NAN;
    check(face_book_add(b, "Zero", zero, dim, err, sizeof err) == -1 &&
          strstr(err, "all zeros"),
          "zero embedding rejected");
    check(face_book_add(b, "Bad", bad, dim, err, sizeof err) == -1 &&
          strstr(err, "non-finite"),
          "non-finite embedding rejected");
    check(face_book_add(b, "Bad:Name", e3, dim, err, sizeof err) == -1,
          "invalid name rejected");
    check(face_book_add_role(b, "Dave", "boss", e3, dim, err, sizeof err) == -1,
          "invalid role rejected");
    check(face_book_add(b, "Short", e3, 64, err, sizeof err) == -1 &&
          strstr(err, "does not match"),
          "dimension mismatch rejected");
    check(face_book_identify(b, e1, 64, 0.1f, 0.0f) == -1,
          "identify with wrong dimension returns -1");

    // Forget removes all prints of one person.
    check(face_book_forget(b, "Alice") == 1 && face_book_count(b) == 1 &&
          face_book_role(b, "Alice") == NULL &&
          face_book_forget(b, "Alice") == 0,
          "forget removes every print of the person");

    // Add Alice back as a member and persist.
    float e6[128] = {0}; e6[5] = 1.0f;
    check(face_book_add(b, "Alice", e6, dim, err, sizeof err) == 0 &&
          !strcmp(face_book_role(b, "Alice"), "member"),
          "re-enrolled person becomes member once owner exists");
    check(face_book_save(b, err, sizeof err) == 0, "book saves");
#if defined(_WIN32)
    check(kl_file_exists(path), "book file exists");
#else
    struct stat st;
    check(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600,
          "book file mode is 0600");
#endif
    FILE *f = fopen(path, "rb");
    char buf[4096] = {0};
    size_t got = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    check(got > 0 && strstr(buf, "\"faces\"") && strstr(buf, "\"model\": \"sface\"") &&
          strstr(buf, "\"dim\": 128"),
          "saved JSON has faces/model/dim");

    FaceBook *r = face_book_load(err, sizeof err);
    check(r && face_book_count(r) == 2 &&
          !strcmp(face_book_role(r, "Bob"), "owner") &&
          !strcmp(face_book_role(r, "Alice"), "member") &&
          face_book_identify(r, e6, dim, 0.363f, 0.05f) == 1,
          "saved book reloads with roles and embeddings intact");
    // After reload, unique order is Bob (index 0), Alice (index 1).
    check(face_book_identify(r, e2, dim, 0.363f, 0.05f) == 0,
          "reloaded book identifies owner by unique index");
    face_book_free(r);
    face_book_free(b);

    // Empty book identification and malformed files.
    b = face_book_load(err, sizeof err);
    check(b && face_book_identify(b, e1, dim, 0.1f, 0.0f) == -1,
          "empty book never matches");
    face_book_free(b);

    // Default path under the platform data dir when no env override.
    kl_env_set("KEPLER_FACE_PROFILE", NULL);
    char data_dir[1024], expected[1200];
    int have_data = test_set_data_root(root, data_dir, sizeof data_dir) == 0;
    snprintf(expected, sizeof expected, "%s/faces/reference.json", data_dir);
    const char *dp = face_profile_path();
    check(have_data && strcmp(dp, expected) == 0,
          "default path is under kepler data dir");
    kl_env_set("KEPLER_FACE_PROFILE", path);

    write_text(path, "{not json");
    check(face_book_load(err, sizeof err) == NULL &&
          strstr(err, "malformed") != NULL,
          "truncated JSON fails to load");
    write_text(path, "{\"faces\": {}}");
    check(face_book_load(err, sizeof err) == NULL,
          "non-array faces fails to load");
    write_text(path, "{\"faces\": [{\"name\": \"Nobody\"}]}");
    check(face_book_load(err, sizeof err) == NULL &&
          strstr(err, "invalid embedding") != NULL,
          "entry without embedding fails loudly");
    write_text(path, "{\"faces\": [{\"name\": \"Alice\", \"embedding\": [1, 0, 0]}]}");
    r = face_book_load(err, sizeof err);
    check(r && face_book_count(r) == 1 &&
          !strcmp(face_book_role(r, "Alice"), "owner"),
          "minimal valid entry loads with default role");
    face_book_free(r);
    // Same-size zero bytes must not hide a corrupt file.
    write_text(path, "{\"faces\": [{\"name\": \"Alice\", "
                     "\"embedding\": [1, \"x\"]}]}");
    check(face_book_load(err, sizeof err) == NULL,
          "non-numeric embedding fails to load");

    free(e1); free(e2); free(e3); free(e4);
    printf(fails ? "test_face_profile: %d failure(s)\n"
                 : "test_face_profile: all checks passed\n", fails);
    return fails ? 1 : 0;
}
