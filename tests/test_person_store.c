// test_person_store — shared person profiles across face/voice books, memory
// linkage, merge/promote migration and forget.
#include "person_store.h"
#include "face_profile.h"
#include "voice_profile.h"
#include "presence.h"
#include "agent_tools_internal.h"
#include "kl_platform.h"
#include "test_util.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
static void check(int ok, const char *what) {
    printf("%-62s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static float *basis(int dim, int idx) {
    float *v = calloc((size_t)dim, sizeof *v);
    if (v) v[idx] = 1.0f;
    return v;
}

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = malloc((size_t)(n > 0 ? n : 0) + 1);
    if (s) {
        size_t got = n > 0 ? fread(s, 1, (size_t)n, f) : 0;
        s[got] = 0;
    }
    fclose(f);
    return s;
}

int main(void) {
    char *root = test_mkdtemp("person");
    if (!root) { fprintf(stderr, "temp dir failed\n"); return 1; }
    char ppath[PATH_MAX], fpath[PATH_MAX], vpath[PATH_MAX], mdir[PATH_MAX],
         prdir[PATH_MAX], mfile[PATH_MAX];
    snprintf(ppath, sizeof ppath, "%s/persons/persons.json", root);
    snprintf(fpath, sizeof fpath, "%s/faces/reference.json", root);
    snprintf(vpath, sizeof vpath, "%s/voices/reference.json", root);
    snprintf(mdir, sizeof mdir, "%s/memory", root);
    snprintf(prdir, sizeof prdir, "%s/presence", root);
    snprintf(mfile, sizeof mfile, "%s/memory.jsonl", mdir);
    kl_env_set("KEPLER_PERSONS_FILE", ppath);
    kl_env_set("KEPLER_FACE_PROFILE", fpath);
    kl_env_set("KEPLER_VOICE_PROFILE", vpath);
    kl_env_set("KEPLER_MEMORY_DIR", mdir);
    kl_env_set("KEPLER_MEMORY_EMBED", "0");
    kl_env_set("KEPLER_PRESENCE_DIR", prdir);

    char err[256] = "";
    PersonBook *b = person_store_load(err, sizeof err);
    check(b && person_store_count(b) == 0, "missing store loads empty");
    check(!strcmp(person_store_path(), ppath), "env override sets path");
    PersonRecord *r = person_ensure(b, "Alice", NULL, NULL);
    check(r && person_valid_id(r->id) && !strcmp(r->role, "owner") &&
          !strcmp(r->status, "confirmed") && r->first_seen > 0,
          "ensure creates owner record with id");
    char alice_id[PERSON_ID_MAX] = "";
    if (r) snprintf(alice_id, sizeof alice_id, "%s", r->id);
    r = person_ensure(b, "Bob", "member", NULL);
    check(r && !strcmp(r->role, "member") && strcmp(r->id, alice_id) != 0,
          "second record gets member role and unique id");
    check(person_add_alias(b, alice_id, "Al", err, sizeof err) == 0 &&
          person_find(b, "al") == person_find(b, alice_id),
          "alias lookup is case-insensitive");
    check(person_set_notes(b, "Alice", "lives in Tver; likes tea", err, sizeof err) == 0,
          "notes can be set");
    r = person_ensure(b, "guest-1", "guest", NULL);
    check(r && !strcmp(r->status, "provisional"),
          "guest gets a provisional status");
    check(person_store_save(b, err, sizeof err) == 0,
          "store saves atomically");
    person_store_free(b);

    b = person_store_load(err, sizeof err);
    const PersonRecord *pa = person_find(b, "Alice");
    check(b && person_store_count(b) == 3 && pa &&
          !strcmp(pa->id, alice_id) && pa->nalias == 1 &&
          !strcmp(pa->aliases[0], "Al") &&
          strstr(pa->notes, "Tver") != NULL &&
          !strcmp(person_find(b, "guest-1")->status, "provisional"),
          "store reload preserves id, aliases, notes and status");
    char *pline = person_prompt_line(b, "Alice");
    char *bline = person_brief_line(b, "alice");
    check(pline && strstr(pline, alice_id) && strstr(pline, "Alice") &&
          strstr(pline, "owner") && strstr(pline, "notes: lives in Tver") &&
          bline && strstr(bline, "Alice") && strstr(bline, "confirmed"),
          "prompt and brief profile lines");
    free(pline);
    free(bline);
    person_store_free(b);

    // ---- face/voice sync and person_id attachment --------------------------
    const int dim = 128;
    float *e1 = basis(dim, 0), *e2 = basis(dim, 1), *e3 = basis(dim, 2),
          *e4 = basis(dim, 3);
    FaceBook *fb = face_book_load(err, sizeof err);
    VoiceBook *vb = voice_book_load(err, sizeof err);
    check(fb && vb &&
          face_book_add(fb, "Alice", e1, dim, err, sizeof err) == 0 &&
          face_book_add(fb, "Bob", e2, dim, err, sizeof err) == 0 &&
          voice_book_add(vb, "Alice", e1, dim, err, sizeof err) == 0 &&
          voice_book_add_role(vb, "guest-1", "guest", e3, dim, err,
                              sizeof err) == 0 &&
          voice_book_add(vb, "Bob", e4, dim, err, sizeof err) == 0 &&
          face_book_save(fb, err, sizeof err) == 0 &&
          voice_book_save(vb, err, sizeof err) == 0,
          "seed face and voice books");
    face_book_free(fb);
    voice_book_free(vb);

    {
        // Fresh store with only the seeded names, then sync.
        unlink(ppath);
        kl_env_set("KEPLER_PERSONS_FILE", ppath);
        check(person_store_sync(err, sizeof err) == 0,
              "person_store_sync links books and creates records");
        b = person_store_load(err, sizeof err);
        const PersonRecord *a = person_find(b, "Alice");
        const PersonRecord *bb = person_find(b, "Bob");
        const PersonRecord *g = person_find(b, "guest-1");
        check(b && person_store_count(b) == 3 && a && bb && g &&
              !strcmp(a->role, "owner") && !strcmp(a->status, "confirmed") &&
              !strcmp(bb->role, "member") &&
              !strcmp(g->role, "guest") &&
              !strcmp(g->status, "provisional"),
              "sync sets roles and provisional guest status");
        snprintf(alice_id, sizeof alice_id, "%s", a ? a->id : "");
        char bob_id[PERSON_ID_MAX] = "";
        snprintf(bob_id, sizeof bob_id, "%s", bb ? bb->id : "");
        fb = face_book_load(err, sizeof err);
        vb = voice_book_load(err, sizeof err);
        check(fb && vb &&
              !strcmp(face_book_person(fb, "Alice"), alice_id) &&
              !strcmp(face_book_person(fb, "Bob"), bob_id) &&
              !strcmp(voice_book_person(vb, "Alice"), alice_id) &&
              !strcmp(voice_book_person(vb, "guest-1"), g->id),
              "face and voice entries carry the shared person_id");
        face_book_free(fb);
        voice_book_free(vb);
        char *txt = slurp(fpath);
        check(txt && strstr(txt, "\"person\"") && strstr(txt, alice_id),
              "person_id is persisted in the face book JSON");
        free(txt);
        person_store_free(b);
    }

    // ---- memory entries carry person_id -----------------------------------
    char *out = NULL, *merr = NULL;
    check(agent_memory_save_speaker("city", "Tver", NULL, "profile", "Alice",
                                    0, &out, &merr) == 0,
          "memory_save for person succeeds");
    free(out); out = NULL; free(merr); merr = NULL;
    check(agent_memory_save_speaker("drink", "tea", NULL, "profile", "Al",
                                    0, &out, &merr) == 0,
          "memory_save through an alias succeeds");
    free(out); out = NULL; free(merr); merr = NULL;
    check(agent_memory_save_speaker("job", "engineer", NULL, "profile", "Bob",
                                    0, &out, &merr) == 0,
          "memory_save for Bob succeeds");
    free(out); out = NULL; free(merr); merr = NULL;
    char *mtxt = slurp(mfile);
    char needle[64];
    snprintf(needle, sizeof needle, "\"person\":\"%s\"", alice_id);
    check(mtxt && strstr(mtxt, needle) != NULL,
          "memory entries store the speaker person_id");

    // ---- merge Bob -> Alice across books, memory and presence --------------
    PresenceVoice pv;
    memset(&pv, 0, sizeof pv);
    pv.speaking = 1;
    pv.identified = 1;
    snprintf(pv.name, sizeof pv.name, "Bob");
    snprintf(pv.role, sizeof pv.role, "member");
    check(presence_write_voice(&pv, NULL, 0) == 0,
          "seed presence voice as Bob");
    check(person_store_merge("Bob", "Alice", err, sizeof err) == 0,
          "merge Bob into Alice succeeds");
    b = person_store_load(err, sizeof err);
    pa = person_find(b, "Alice");
    check(b && person_store_count(b) == 2 && pa &&
          person_find(b, "Bob") == pa,
          "merged person keeps target record only");
    char *pl2 = person_prompt_line(b, "Alice");
    check(pl2 && strstr(pl2, "aliases=") && strstr(pl2, "Bob"),
          "merged source becomes an alias of target");
    free(pl2);
    person_store_free(b);
    fb = face_book_load(err, sizeof err);
    vb = voice_book_load(err, sizeof err);
    check(fb && vb && !face_book_role(fb, "Bob") &&
          face_book_role(fb, "Alice") &&
          face_book_unique_prints(fb, 0) == 2 &&
          face_book_count(fb) == 2 && !voice_book_role(vb, "Bob") &&
          voice_book_unique_prints(vb, 0) == 2,
          "merge moves face and voice prints to target");
    check(!strcmp(face_book_person(fb, "Alice"), alice_id) &&
          !strcmp(voice_book_person(vb, "Alice"), alice_id),
          "merged books keep the target person_id");
    face_book_free(fb);
    voice_book_free(vb);
    free(mtxt);
    mtxt = slurp(mfile);
    check(mtxt && !strstr(mtxt, "\"speaker\":\"Bob\"") &&
          strstr(mtxt, "\"key\":\"job\"") &&
          strstr(mtxt, "\"speaker\":\"Alice\""),
          "merge renames Bob memories to Alice");
    PresenceSnapshot ps;
    check(presence_read(&ps, NULL, 0) == 0 && !ps.voice.identified,
          "merge scrubs the merged name from presence");
    free(mtxt);

    // ---- guest promotion migration (voice promote + person merge) ----------
    char prole[VP_ROLE_MAX] = "", perr[256] = "";
    check(voice_profile_promote_guest("guest-1", "Anna", NULL, prole,
                                      sizeof prole, perr, sizeof perr) == 0 &&
          !strcmp(prole, "member"),
          "voice guest promotes to Anna");
    check(person_store_sync(err, sizeof err) == 0,
          "sync after guest promotion adds Anna");
    check(person_store_merge("guest-1", "Anna", err, sizeof err) == 0,
          "person merge migrates guest-1 to Anna");
    b = person_store_load(err, sizeof err);
    const PersonRecord *an = person_find(b, "Anna");
    char anna_id[PERSON_ID_MAX] = "";
    if (an) snprintf(anna_id, sizeof anna_id, "%s", an->id);
    check(an && person_find(b, "guest-1") == NULL &&
          !strcmp(an->status, "confirmed") &&
          strcmp(an->role, "guest") != 0,
          "promoted person is confirmed and old guest slot is freed");
    person_store_free(b);
    vb = voice_book_load(err, sizeof err);
    check(vb && !voice_book_role(vb, "guest-1") &&
          voice_book_role(vb, "Anna") &&
          !strcmp(voice_book_person(vb, "Anna"), anna_id),
          "voice prints moved to the real name with person_id");
    voice_book_free(vb);

    // ---- forget removes person, templates, memories and presence -----------
    pv.speaking = 1;
    pv.identified = 1;
    snprintf(pv.name, sizeof pv.name, "Alice");
    snprintf(pv.role, sizeof pv.role, "owner");
    (void)presence_write_voice(&pv, NULL, 0);
    int removed = 0;
    check(person_store_forget("Alice", &removed, err, sizeof err) == 0 &&
          removed >= 3,
          "forget Alice removes record, templates and memory");
    b = person_store_load(err, sizeof err);
    check(b && !person_find(b, "Alice") && !person_find(b, "Al") &&
          !person_find(b, "Bob"),
          "forget removes record and its aliases");
    person_store_free(b);
    fb = face_book_load(err, sizeof err);
    vb = voice_book_load(err, sizeof err);
    check(fb && !face_book_role(fb, "Alice") &&
          vb && !voice_book_role(vb, "Alice") &&
          voice_book_role(vb, "Anna"),
          "forget removes Alice templates and keeps Anna");
    face_book_free(fb);
    voice_book_free(vb);
    out = NULL; merr = NULL;
    check(agent_memory_recall_speaker("", NULL, NULL, "Alice", 0, 6, 0,
                                      &out, &merr) == 0 &&
          out && strncmp(out, "(no matching", 12) == 0,
          "forget removes person memories");
    free(out); free(merr);
    check(presence_read(&ps, NULL, 0) == 0 && !ps.voice.identified,
          "forget scrubs presence");

    // Malformed store fails loudly.
    FILE *f = fopen(ppath, "wb");
    if (f) { fputs("{bad", f); fclose(f); }
    b = person_store_load(err, sizeof err);
    check(!b && strstr(err, "malformed JSON"), "malformed store is rejected");

    free(e1); free(e2); free(e3); free(e4);
    printf("\nperson store: %s (%d failures)\n",
           fails ? "FAILED" : "all checks passed", fails);
    return fails ? 1 : 0;
}
