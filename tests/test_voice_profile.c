// test_voice_profile — private voice enrolment book: add/save/reload,
// identification with margin, forget and 0600 permissions.
#include "voice_profile.h"
#include "kl_platform.h"
#include "test_util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

static int fails;
static void check(int cond, const char *what) {
    printf("%-60s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

static int near(float a, float b) { return fabsf(a - b) < 1e-5f; }

int main(void) {
    char *home = test_mkdtemp("kllm-vp");
    if (!home) { printf("temp dir failed\n"); return 1; }
    char kepler_dir[1024];
    if (test_set_data_root(home, kepler_dir, sizeof kepler_dir) != 0) {
        printf("data root failed\n"); free(home); return 1;
    }
    kl_env_set("KEPLER_VOICE_PROFILE", NULL);
    char path[1280];
    snprintf(path, sizeof path, "%s/voices/reference.json", kepler_dir);
    check(strstr(voice_profile_path(), "voices/reference.json") != NULL,
          "default path lives under the app data dir");

    int valid = voice_profile_valid_name("Анна") && voice_profile_valid_name("Bob 2") &&
                !voice_profile_valid_name("") && !voice_profile_valid_name("a:b") &&
                !voice_profile_valid_name("a[b]") && !voice_profile_valid_name("a\nb") &&
                !voice_profile_valid_name("0123456789012345678901234567890123456789012345678901234567890123");
    check(valid, "name validation accepts people and rejects separators");

    char err[256] = {0};
    VoiceBook *b = voice_book_load(err, sizeof err);
    check(b && voice_book_count(b) == 0, "missing file yields an empty book");
    voice_book_free(b);

    char *saved_home = strdup(home);
    b = voice_book_load(err, sizeof err);
    float a1[4] = { 1, 0, 0, 0 };
    float a2[4] = { 0.98f, 0.2f, 0, 0 };
    float b1[4] = { 0, 1, 0, 0 };
    check(b && voice_book_add(b, "Анна", a1, 4, err, sizeof err) == 0 &&
          voice_book_add(b, "Анна", a2, 4, err, sizeof err) == 0 &&
          voice_book_add(b, "Boris", b1, 4, err, sizeof err) == 0,
          "add stores multiple prints and a second person");
    check(voice_book_count(b) == 3 && voice_book_unique_count(b) == 2 &&
          voice_book_unique_prints(b, 0) == 2 &&
          !strcmp(voice_book_unique_name(b, 1), "Boris"),
          "book groups prints per person deterministically");
    float zero[4] = { 0, 0, 0, 0 };
    float bad[4] = { NAN, 0, 0, 0 };
    check(voice_book_add(b, "Zero", zero, 4, err, sizeof err) != 0 &&
          voice_book_add(b, "Bad", bad, 4, err, sizeof err) != 0 &&
          voice_book_add(b, "x:y", a1, 4, err, sizeof err) != 0,
          "zero/non-finite vectors and invalid names are rejected");

    check(voice_book_save(b, err, sizeof err) == 0, "save writes the reference file");
#if !defined(_WIN32)
    struct stat st;
    check(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600,
          "reference file is private (0600)");
#else
    {
        FILE *pf = fopen(path, "rb");
        check(pf != NULL, "reference file exists");
        if (pf) fclose(pf);
    }
#endif
    char *before = NULL;
    {
        FILE *f = fopen(path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
            before = malloc((size_t)n + 1);
            size_t got = fread(before, 1, (size_t)n, f);
            before[got] = 0;
            fclose(f);
        }
    }
    check(before && strstr(before, "\"Анна\"") && strstr(before, "\"embedding\""),
          "saved JSON carries names and embeddings");
    free(before);
    voice_book_free(b);

    b = voice_book_load(err, sizeof err);
    check(b && voice_book_count(b) == 3 && voice_book_unique_count(b) == 2,
          "reload restores every print");
    int dim = 0;
    const float *v = b ? voice_book_vec(b, 1, &dim) : NULL;
    float len = 0;
    if (v) for (int i = 0; i < dim; i++) len += v[i] * v[i];
    check(v && dim == 4 && near(sqrtf(len), 1.0f),
          "stored vectors stay unit length");

    float qa[4] = { 1, 0.1f, 0, 0 };
    check(b && voice_book_identify(b, qa, 4, 0.6f, 0.05f) == 0,
          "identify matches the enrolled person");
    float mid[4] = { 0.671f, 0.741f, 0, 0 };
    check(b && voice_book_identify(b, mid, 4, 0.6f, 0.05f) == -1,
          "ambiguous voice is rejected by the runner-up margin");
    float stranger[4] = { 0, 0, 1, 0 };
    check(b && voice_book_identify(b, stranger, 4, 0.6f, 0.05f) == -1,
          "unknown voice is rejected by the threshold");
    check(b && voice_book_identify(b, zero, 4, -1.0f, 0.0f) == -1,
          "zero query never matches");

    check(b && voice_book_forget(b, "Анна") == 1 && voice_book_forget(b, "Анна") == 0 &&
          voice_book_count(b) == 1 && voice_book_unique_count(b) == 1,
          "forget removes all prints of one person");
    check(b && voice_book_identify(b, qa, 4, 0.6f, 0.05f) == -1,
          "forgotten voice no longer matches");
    check(voice_book_save(b, err, sizeof err) == 0, "save after forget succeeds");
    voice_book_free(b);

    // Corrupt file: an entry with no valid embedding is reported, not guessed.
    FILE *f = fopen(path, "wb");
    if (f) {
        const char *junk = "{\"voices\":[{\"name\":\"ghost\",\"embedding\":[]}]}";
        fwrite(junk, 1, strlen(junk), f);
        fclose(f);
    }
    err[0] = 0;
    b = voice_book_load(err, sizeof err);
    check(!b && strstr(err, "invalid entry"),
          "malformed reference file fails loudly");
    voice_book_free(b);

    // KEPLER_VOICE_PROFILE overrides the default path.
    char custom[600];
    snprintf(custom, sizeof custom, "%s/custom/ref.json", saved_home);
    kl_env_set("KEPLER_VOICE_PROFILE", custom);
    check(!strcmp(voice_profile_path(), custom), "env overrides the profile path");
    b = voice_book_load(err, sizeof err);
    check(b && voice_book_count(b) == 0 &&
          voice_book_add(b, "Bob", a1, 4, err, sizeof err) == 0 &&
          voice_book_save(b, err, sizeof err) == 0 &&
          strstr(voice_profile_path(), "custom/ref.json"),
          "env path is created on save");
    voice_book_free(b);
    kl_env_set("KEPLER_VOICE_PROFILE", NULL);

    // ---- speaker roles, owner permanence, adaptive centroid -----------------
    {
        char roles_path[1280];
        snprintf(roles_path, sizeof roles_path, "%s/roles.json", saved_home);
        kl_env_set("KEPLER_VOICE_PROFILE", roles_path);
        b = voice_book_load(err, sizeof err);
        check(b && voice_book_count(b) == 0 && voice_book_owner(b) == NULL,
              "roles: new book has no owner");
        float anna[4] = { 1, 0, 0, 0 };
        float boris[4] = { 0, 1, 0, 0 };
        float carla[4] = { 0, 0, 1, 0 };
        check(b && voice_book_add(b, "Анна", anna, 4, err, sizeof err) == 0 &&
              voice_book_role(b, "Анна") &&
              !strcmp(voice_book_role(b, "Анна"), "owner") &&
              !strcmp(voice_book_owner(b), "Анна"),
              "roles: first enrolled person becomes owner");
        check(b && voice_book_add(b, "Boris", boris, 4, err, sizeof err) == 0 &&
              !strcmp(voice_book_role(b, "Boris"), "member"),
              "roles: later people default to member");
        check(voice_book_add_role(b, "Carla", "owner", carla, 4, err,
                                  sizeof err) != 0 &&
              strstr(err, "already exists") &&
              voice_book_role(b, "Carla") == NULL,
              "roles: second owner is rejected until explicit transfer");
        check(voice_book_set_role(b, "Boris", "guest", err, sizeof err) == 0 &&
              !strcmp(voice_book_role(b, "Boris"), "guest"),
              "roles: explicit set_role changes a member");
        check(voice_book_transfer_owner(b, "Boris", "Анна", err,
                                        sizeof err) != 0 &&
              strstr(err, "current owner"),
              "roles: transfer must name the current owner as from");
        check(voice_book_transfer_owner(b, "Анна", "Boris", err,
                                        sizeof err) == 0 &&
              !strcmp(voice_book_owner(b), "Boris") &&
              !strcmp(voice_book_role(b, "Анна"), "member") &&
              !strcmp(voice_book_role(b, "Boris"), "owner"),
              "roles: explicit transfer moves ownership and demotes old owner");
        check(voice_book_save(b, err, sizeof err) == 0, "roles: save succeeds");
        voice_book_free(b);
        b = voice_book_load(err, sizeof err);
        check(b && !strcmp(voice_book_owner(b), "Boris") &&
              !strcmp(voice_book_role(b, "Анна"), "member"),
              "roles: roles persist across reload");

        // identify_ex reports the best cosine score for adaptive updates.
        float qa[4] = { 1, 0.1f, 0, 0 };
        float score = -2.0f;
        int who = b ? voice_book_identify_ex(b, qa, 4, 0.6f, 0.05f, &score) : -1;
        check(who >= 0 && score > 0.9f && score < 1.001f,
              "roles: identify_ex returns the matching score");

        // Adaptive centroid: blending a new sample keeps unit length and moves
        // the print towards it.
        float blend[4] = { 0.3f, 1.0f, 0, 0 };
        int bd = 0;
        const float *before_v = b ? voice_book_vec(b, 1, &bd) : NULL;
        float before[4] = {0};
        if (before_v && bd == 4) memcpy(before, before_v, sizeof before);
        check(b && voice_book_adapt(b, "Boris", blend, 4, 0.25f) == 0 &&
              voice_book_adapt(b, "Nobody", blend, 4, 0.25f) != 0 &&
              voice_book_adapt(b, "Boris", blend, 4, 0.0f) != 0,
              "centroid: adapt blends an enrolled print and rejects bad input");
        const float *after_v = b ? voice_book_vec(b, 1, &bd) : NULL;
        float len = 0;
        if (after_v)
            for (int i = 0; i < bd; i++) len += after_v[i] * after_v[i];
        check(after_v && bd == 4 && near(sqrtf(len), 1.0f) &&
              after_v[0] > before[0] + 0.05f,
              "centroid: adapted print stays unit length and moves");
        voice_book_free(b);
    }

    // ---- legacy profile without role: first person becomes owner -----------
    {
        char legacy_path[1280];
        snprintf(legacy_path, sizeof legacy_path, "%s/legacy.json", saved_home);
        kl_env_set("KEPLER_VOICE_PROFILE", legacy_path);
        FILE *lf = fopen(legacy_path, "wb");
        if (lf) {
            const char *legacy =
                "{\"voices\":[{\"name\":\"Legacy\",\"embedding\":[1,0,0,0]},"
                "{\"name\":\"Other\",\"embedding\":[0,1,0,0]}]}";
            fwrite(legacy, 1, strlen(legacy), lf);
            fclose(lf);
        }
        b = voice_book_load(err, sizeof err);
        check(b && voice_book_count(b) == 2 &&
              !strcmp(voice_book_owner(b), "Legacy") &&
              !strcmp(voice_book_role(b, "Other"), "member"),
              "legacy: file without roles assigns first person owner");
        voice_book_free(b);
    }

    // ---- recent-phrase buffer and dialog enrollment -------------------------
    {
        char enroll_path[1280];
        snprintf(enroll_path, sizeof enroll_path, "%s/enroll.json", saved_home);
        kl_env_set("KEPLER_VOICE_PROFILE", enroll_path);
        voice_profile_reset_recent();
        float e1[4] = { 0, 1, 0, 0 };
        float e2[4] = { 0.05f, 0.99f, 0, 0 };
        float other[4] = { 1, 0, 0, 0 };
        voice_profile_note_embedding(e1, 4);
        voice_profile_note_embedding(other, 4);
        voice_profile_note_embedding(e2, 4);
        char role[16] = "", eerr[256] = "";
        check(voice_profile_enroll_recent("Dana", NULL, role, sizeof role,
                                           eerr, sizeof eerr) == 0 &&
              !strcmp(role, "owner"),
              "enroll: recent similar phrases enroll as first owner");
        char owner[64] = "";
        check(voice_profile_owner_name(owner, sizeof owner) == 1 &&
              !strcmp(owner, "Dana"),
              "enroll: owner_name reads the saved primary owner");
        b = voice_book_load(eerr, sizeof eerr);
        check(b && voice_book_count(b) == 1 &&
              !strcmp(voice_book_name(b, 0), "Dana"),
              "enroll: dissimilar recent phrase is not mixed into the cluster");
        voice_book_free(b);
        check(voice_profile_enroll_recent("Eve", NULL, role, sizeof role,
                                           eerr, sizeof eerr) != 0 &&
              strstr(eerr, "no recent voice sample"),
              "enroll: empty buffer is rejected with a clear error");
        voice_profile_note_embedding(e2, 4);
        check(voice_profile_enroll_recent("Eve", "member", role, sizeof role,
                                           eerr, sizeof eerr) == 0 &&
              !strcmp(role, "member"),
              "enroll: second speaker joins as member");
        check(voice_profile_transfer_owner("Dana", "Eve", eerr,
                                           sizeof eerr) == 0 &&
              voice_profile_transfer_owner("Dana", "Eve", eerr,
                                           sizeof eerr) != 0,
              "enroll: owner transfer succeeds once and rejects stale owner");
        b = voice_book_load(eerr, sizeof eerr);
        int ad = 0;
        const float *v0 = b ? voice_book_vec(b, 1, &ad) : NULL;
        float before_z = v0 && ad == 4 ? v0[2] : -1.0f;
        voice_book_free(b);
        float blend[4] = { 0.2f, 0.9f, 0.3f, 0.0f };
        voice_profile_adapt_async("Eve", blend, 4, 0.5f);
        int adapted = 0;
        for (int i = 0; i < 100 && !adapted; i++) {
            kl_sleep_ms(20);
            b = voice_book_load(eerr, sizeof eerr);
            const float *v1 = b ? voice_book_vec(b, 1, &ad) : NULL;
            if (v1 && ad == 4 && v1[2] > before_z + 0.05f) adapted = 1;
            voice_book_free(b);
        }
        check(adapted, "enroll: async adaptive update saves the new centroid");
        voice_profile_reset_recent();
    }

    // ---- provisional guest profiles: voice stage -> named promotion --------
    {
        char gp[1280];
        snprintf(gp, sizeof gp, "%s/guests.json", saved_home);
        kl_env_set("KEPLER_VOICE_PROFILE", gp);
        char gerr[256] = "", gname[64] = "", grole[16] = "", gowner[64] = "";
        float ga[4] = { 1, 0, 0, 0 };
        float gb[4] = { 0, 1, 0, 0 };
        float gq[4] = { 0.98f, 0.2f, 0, 0 };
        check(voice_profile_auto_guest(ga, 4, gname, sizeof gname, grole,
                                       sizeof grole, gerr, sizeof gerr) == 0 &&
              !strcmp(gname, "guest-1") && !strcmp(grole, "guest") &&
              !voice_profile_owner_name(gowner, sizeof gowner),
              "guest: unknown voice auto-creates provisional guest, no owner");
        check(voice_profile_auto_guest(gq, 4, gname, sizeof gname, grole,
                                       sizeof grole, gerr, sizeof gerr) == 0 &&
              !strcmp(gname, "guest-1"),
              "guest: similar voice reuses the same provisional profile");
        char g2[64] = "", r2[16] = "";
        check(voice_profile_auto_guest(gb, 4, g2, sizeof g2, r2, sizeof r2,
                                       gerr, sizeof gerr) == 0 &&
              !strcmp(g2, "guest-2") && !strcmp(r2, "guest"),
              "guest: a different voice gets its own guest-N profile");
        char prole[16] = "";
        check(voice_profile_promote_guest("guest-1", "Анна", NULL, prole,
                                          sizeof prole, gerr,
                                          sizeof gerr) == 0 &&
              !strcmp(prole, "owner"),
              "guest: naming the first guest makes them owner");
        check(voice_profile_promote_guest("guest-2", "Boris", NULL, prole,
                                          sizeof prole, gerr,
                                          sizeof gerr) == 0 &&
              !strcmp(prole, "member"),
              "guest: later named guest joins as member");
        b = voice_book_load(gerr, sizeof gerr);
        int who_a = b ? voice_book_identify(b, ga, 4, 0.6f, 0.05f) : -1;
        check(b && !voice_book_role(b, "guest-1") &&
              !voice_book_role(b, "guest-2") &&
              !strcmp(voice_book_owner(b), "Анна") &&
              !strcmp(voice_book_role(b, "Boris"), "member") &&
              who_a >= 0 &&
              !strcmp(voice_book_unique_name(b, who_a), "Анна"),
              "guest: promoted names replace guests and still identify");
        voice_book_free(b);
        check(voice_profile_promote_guest("Анна", "Other", NULL, prole,
                                          sizeof prole, gerr,
                                          sizeof gerr) != 0,
              "guest: promoting a non-guest profile is rejected");
        float gc[4] = { 0, 0, 1, 0 };
        char g3[64] = "";
        check(voice_profile_auto_guest(gc, 4, g3, sizeof g3, r2, sizeof r2,
                                       gerr, sizeof gerr) == 0 &&
              voice_profile_is_guest_name(g3),
              "guest: third voice gets its own provisional profile");
        b = voice_book_load(gerr, sizeof gerr);
        int before_n = b ? voice_book_count(b) : 0;
        voice_book_free(b);
        check(voice_profile_promote_guest(g3, "Анна", NULL, prole,
                                          sizeof prole, gerr,
                                          sizeof gerr) == 0 &&
              !strcmp(prole, "owner"),
              "guest: merging into existing name keeps role");
        b = voice_book_load(gerr, sizeof gerr);
        check(b && voice_book_count(b) == before_n &&
              !voice_book_role(b, g3),
              "guest: merged guest entry is removed after print merge");
        voice_book_free(b);
    }

    kl_env_set("KEPLER_VOICE_PROFILE", NULL);
    free(saved_home);
    free(home);

    printf(fails ? "test_voice_profile: %d failure(s)\n"
                 : "test_voice_profile: all checks passed\n", fails);
    return fails ? 1 : 0;
}
