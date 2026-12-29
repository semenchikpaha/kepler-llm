// test_atrest — optional at-rest encryption primitives, envelope handling and
// transparent store roundtrips (persons, faces, voices, presence, memory
// vectors and knowledge graph are covered by the CLI integration test).
#include "kl_crypto.h"
#include "kl_platform.h"
#include "face_profile.h"
#include "person_store.h"
#include "presence.h"
#include "voice_profile.h"
#include "test_util.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

static int fails;
static void check(int ok, const char *what) {
    printf("%-62s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

static int contains(const char *hay, size_t n, const char *needle) {
    size_t m = strlen(needle);
    if (m == 0) return 1;
    if (n < m) return 0;
    for (size_t i = 0; i + m <= n; i++)
        if (!memcmp(hay + i, needle, m)) return 1;
    return 0;
}

static char *read_raw(const char *path, size_t *len_out) {
    char *s = NULL;
    size_t len = 0;
    char err[128] = "";
    if (kl_file_read_all(path, 8u << 20, 0, &s, &len, err, sizeof err) != 0)
        return NULL;
    if (len_out) *len_out = len;
    return s;
}

static float *basis(int dim, int idx) {
    float *v = calloc((size_t)dim, sizeof *v);
    if (v) v[idx] = 1.0f;
    return v;
}

typedef struct {
    const char *first;
    const char *second;
    const char *unlock;
    int calls;
    KlAtrestVoiceKind kinds[4];
} VoiceMock;

static int voice_mock(KlAtrestVoiceKind kind, const char *prompt,
                      char *out, size_t cap, void *ctx) {
    VoiceMock *m = (VoiceMock *)ctx;
    (void)prompt;
    if (m->calls < 4) m->kinds[m->calls] = kind;
    const char *ans = kind == KL_ATREST_VOICE_NEW ? m->first
                    : kind == KL_ATREST_VOICE_REPEAT ? m->second
                    : m->unlock;
    m->calls++;
    if (!ans) return -2;
    size_t n = strlen(ans);
    if (!n || n >= cap) return -1;
    memcpy(out, ans, n + 1);
    return 0;
}

int main(void) {
    char *root = test_mkdtemp("atrest");
    if (!root) {
        fprintf(stderr, "test_atrest: temp dir failed\n");
        return 1;
    }
    char err[512] = "";
    check(kl_crypto_selftest(err, sizeof err) == 0,
          "SHA/HMAC/PBKDF2/ChaCha20-Poly1305 self-test vectors");

    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", NULL);
    kl_atrest_clear_session();

    const char *pass = "correct horse battery staple";
    kl_env_set("KEPLER_ATREST_PASSPHRASE", pass);
    const char *msg = "hello secret marker 12345";
    char *env = NULL;
    size_t elen = 0;
    err[0] = 0;
    int rc = kl_atrest_encrypt("/nonexistent/sample.enc", msg, strlen(msg),
                               &env, &elen, err, sizeof err);
    check(rc == 0 && env && kl_atrest_is_envelope(env, elen) &&
              !contains(env, elen, "secret marker"),
          "encrypt produces a self-describing envelope without plaintext");

    char *dec = NULL;
    size_t dlen = 0;
    int was = -1;
    err[0] = 0;
    rc = kl_atrest_decode("/nonexistent/sample.enc", env, elen, &dec, &dlen,
                          &was, err, sizeof err);
    check(rc == 0 && was == 1 && dlen == strlen(msg) &&
              !memcmp(dec, msg, dlen),
          "decrypt with the same passphrase returns the plaintext");
    free(dec);

    kl_env_set("KEPLER_ATREST_PASSPHRASE", "wrong passphrase");
    kl_atrest_clear_session();
    dec = NULL;
    dlen = 0;
    was = -1;
    err[0] = 0;
    rc = kl_atrest_decode("/nonexistent/sample.enc", env, elen, &dec, &dlen,
                          &was, err, sizeof err);
    check(rc != 0 && !dec && !was &&
              strstr(err, "wrong passphrase or corrupted data") != NULL,
          "wrong passphrase is rejected without leaking plaintext");

    kl_env_set("KEPLER_ATREST_PASSPHRASE", pass);
    kl_atrest_clear_session();

    // Flip one ciphertext base64 character: authentication must fail.
    char *tampered = malloc(elen + 1);
    if (tampered) memcpy(tampered, env, elen + 1);
    char *ct = tampered ? strstr(tampered, "ct=") : NULL;
    if (ct) ct[3] = ct[3] == 'A' ? 'B' : 'A';
    dec = NULL;
    dlen = 0;
    err[0] = 0;
    rc = tampered ? kl_atrest_decode("/nonexistent/sample.enc", tampered,
                                     elen, &dec, &dlen, NULL, err,
                                     sizeof err)
                  : 0;
    check(rc != 0 && !dec, "tampered ciphertext fails authentication");
    free(tampered);

    // Header lines are authenticated as AAD.
    char *kdf = malloc(elen + 1);
    if (kdf) memcpy(kdf, env, elen + 1);
    char *hp = kdf ? strstr(kdf, "pbkdf2-sha256") : NULL;
    if (hp) memcpy(hp, "pbkdf2-sha512", 13);
    dec = NULL;
    dlen = 0;
    err[0] = 0;
    rc = kdf ? kl_atrest_decode("/nonexistent/sample.enc", kdf, elen, &dec,
                                &dlen, NULL, err, sizeof err)
             : 0;
    check(rc != 0 && !dec && strstr(err, "unsupported KDF") != NULL,
          "unknown KDF in the envelope is rejected");
    free(kdf);

    // Truncated ciphertext.
    size_t cut = elen > 6 ? elen - 4 : elen;
    dec = NULL;
    dlen = 0;
    err[0] = 0;
    rc = kl_atrest_decode("/nonexistent/sample.enc", env, cut, &dec, &dlen,
                          NULL, err, sizeof err);
    check(rc != 0 && !dec, "truncated envelope is rejected");

    // Header tampering with valid syntax changes the AAD/key and fails.
    char *iterh = malloc(elen + 1);
    if (iterh) memcpy(iterh, env, elen + 1);
    char *ip = iterh ? strstr(iterh, "iter=") : NULL;
    if (ip) {
        char *e = ip + 5;
        while (*e >= '0' && *e <= '9') e++;
        if (e > ip + 5) e[-1] = e[-1] == '9' ? '8' : (char)(e[-1] + 1);
    }
    dec = NULL;
    dlen = 0;
    rc = iterh ? kl_atrest_decode("/nonexistent/sample.enc", iterh, elen,
                                  &dec, &dlen, NULL, err, sizeof err)
               : 0;
    check(rc != 0 && !dec, "tampered header parameters fail authentication");
    free(iterh);

    // Plaintext passes through unchanged.
    dec = NULL;
    dlen = 0;
    was = 1;
    rc = kl_atrest_decode(NULL, "plain body", 10, &dec, &dlen, &was, err,
                          sizeof err);
    check(rc == 0 && was == 0 && dlen == 10 && !memcmp(dec, "plain body", 10),
          "plaintext input passes through with was_encrypted=0");
    free(dec);
    free(env);

    // Passphrase from a 0600 file (tests/automation) and mode enforcement.
    char passfile[PATH_MAX];
    snprintf(passfile, sizeof passfile, "%s/passphrase.txt", root);
    char werr[128] = "";
    err[0] = 0;
    int prc = kl_write_file_atomic_bytes(passfile, "file-pass-456\n", 14,
                                         0600, werr, sizeof werr);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", passfile);
    kl_atrest_clear_session();
    env = NULL;
    elen = 0;
    rc = kl_atrest_encrypt("/nonexistent/sample.enc", msg, strlen(msg), &env,
                           &elen, err, sizeof err);
    check(prc == 0 && rc == 0 && env && kl_atrest_is_envelope(env, elen),
          "passphrase file (mode 0600) drives encryption");
    free(env);
#if !defined(_WIN32)
    if (prc == 0) chmod(passfile, 0644);
    kl_atrest_clear_session();
    env = NULL;
    elen = 0;
    err[0] = 0;
    rc = kl_atrest_encrypt("/nonexistent/sample.enc", msg, strlen(msg), &env,
                           &elen, err, sizeof err);
    check(rc != 0 && !env &&
              strstr(err, "accessible by other users") != NULL,
          "group/world-readable passphrase file is rejected");
    free(env);
    if (prc == 0) chmod(passfile, 0600);
#endif
    kl_env_set("KEPLER_ATREST_PASSPHRASE_FILE", NULL);

    // ---- audio/voice passphrase prompt: new passphrase is confirmed --------
    kl_atrest_clear_session();
    VoiceMock vm;
    memset(&vm, 0, sizeof vm);
    vm.first = "spoken passphrase one";
    vm.second = "spoken passphrase two";
    kl_atrest_set_voice_prompt(voice_mock, &vm);
    err[0] = 0;
    rc = kl_atrest_prompt_new(err, sizeof err);
    check(rc != 0 && vm.calls == 2 &&
              vm.kinds[0] == KL_ATREST_VOICE_NEW &&
              vm.kinds[1] == KL_ATREST_VOICE_REPEAT &&
              strstr(err, "do not match") != NULL,
          "voice new passphrase requires matching confirmation");
    env = NULL;
    elen = 0;
    err[0] = 0;
    rc = kl_atrest_encrypt("/nonexistent/sample.enc", msg, strlen(msg), &env,
                           &elen, err, sizeof err);
    check(rc != 0 && !env,
          "failed voice confirmation leaves no session passphrase");
    free(env);

    memset(&vm, 0, sizeof vm);
    vm.first = "spoken passphrase one";
    vm.second = "spoken passphrase one";
    err[0] = 0;
    rc = kl_atrest_prompt_new(err, sizeof err);
    check(rc == 0 && vm.calls == 2 &&
              vm.kinds[0] == KL_ATREST_VOICE_NEW &&
              vm.kinds[1] == KL_ATREST_VOICE_REPEAT,
          "voice new passphrase is accepted after confirmation");
    env = NULL;
    elen = 0;
    err[0] = 0;
    rc = kl_atrest_encrypt("/nonexistent/sample.enc", msg, strlen(msg), &env,
                           &elen, err, sizeof err);
    check(rc == 0 && env && kl_atrest_is_envelope(env, elen),
          "voice-confirmed passphrase encrypts data");

    kl_atrest_clear_session();
    memset(&vm, 0, sizeof vm);
    vm.unlock = "spoken passphrase one";
    err[0] = 0;
    rc = kl_atrest_unlock(err, sizeof err);
    check(rc == 0 && vm.calls == 1 &&
              vm.kinds[0] == KL_ATREST_VOICE_UNLOCK,
          "voice unlock prompt asks once");
    dec = NULL;
    dlen = 0;
    was = -1;
    err[0] = 0;
    rc = env ? kl_atrest_decode("/nonexistent/sample.enc", env, elen, &dec,
                                &dlen, &was, err, sizeof err)
             : -1;
    check(rc == 0 && was == 1 && dlen == strlen(msg) &&
              !memcmp(dec, msg, dlen),
          "passphrase spoken in voice mode decrypts the envelope");
    free(dec);
    free(env);

    kl_env_set("KEPLER_ATREST_PASSPHRASE", "env-passphrase-123");
    kl_atrest_clear_session();
    memset(&vm, 0, sizeof vm);
    err[0] = 0;
    rc = kl_atrest_prompt_new(err, sizeof err);
    check(rc == 0 && vm.calls == 0,
          "explicit env passphrase skips the voice prompt");
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_atrest_clear_session();
    kl_atrest_set_voice_prompt(NULL, NULL);

    // ---- file conversion and transparent store writes ----------------------
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s/converted.txt", root);
    const char *secret = "file secret marker 98765";
    kl_env_set("KEPLER_ATREST_PASSPHRASE", "file-pass-123");
    kl_atrest_clear_session();
    err[0] = 0;
    check(kl_atrest_write_file(path, secret, strlen(secret), 0600, 0, err,
                               sizeof err) == 0,
          "at-rest writer saves an encrypted file");
    size_t rawlen = 0;
    char *raw = read_raw(path, &rawlen);
    check(raw && kl_atrest_is_envelope(raw, rawlen) &&
              !contains(raw, rawlen, "secret marker"),
          "written file is an envelope and leaks no plaintext");
    free(raw);
    check(kl_atrest_file_is_encrypted(path) == 1,
          "encrypted file is detected by prefix");

    char *rplain = NULL;
    size_t rplen = 0;
    err[0] = 0;
    rc = kl_atrest_read_file(path, 1u << 20, 0, &rplain, &rplen, err,
                             sizeof err);
    check(rc == 0 && rplen == strlen(secret) &&
              !memcmp(rplain, secret, rplen),
          "at-rest reader decrypts transparently");
    free(rplain);

    // A plaintext store found with a loose mode is tightened to 0600 on read.
    char loose[PATH_MAX];
    snprintf(loose, sizeof loose, "%s/loose.txt", root);
    const char *lsecret = "loose plaintext marker";
    int lpermic = kl_write_file_atomic_bytes(loose, lsecret, strlen(lsecret),
                                             0644, err, sizeof err);
    char *lplain = NULL;
    size_t lplen = 0;
    err[0] = 0;
    int lrc = kl_atrest_read_file(loose, 1u << 20, 0, &lplain, &lplen, err,
                                  sizeof err);
    int lmode = 0;
    (void)kl_file_mode(loose, &lmode);
#if defined(_WIN32)
    int lperm_ok = 1;
#else
    int lperm_ok = (lmode & 0777) == 0600;
#endif
    check(lpermic == 0 && lrc == 0 && lplen == strlen(lsecret) &&
              lplain && !memcmp(lplain, lsecret, lplen) && lperm_ok,
          "at-rest read tightens a loose store file to mode 0600");
    free(lplain);

    int changed = 0;
    err[0] = 0;
    rc = kl_atrest_convert_file(path, 0, 1u << 20, &changed, err,
                                sizeof err);
    raw = read_raw(path, &rawlen);
    check(rc == 0 && changed == 1 && kl_atrest_file_is_encrypted(path) == 0 &&
              raw && contains(raw, rawlen, "secret marker"),
          "decrypt conversion restores plaintext and reports a change");
    free(raw);

    changed = 0;
    err[0] = 0;
    rc = kl_atrest_convert_file(path, 1, 1u << 20, &changed, err,
                                sizeof err);
    raw = read_raw(path, &rawlen);
    check(rc == 0 && changed == 1 && raw &&
              kl_atrest_is_envelope(raw, rawlen) &&
              !contains(raw, rawlen, "secret marker"),
          "encrypt conversion rewrites plaintext as an envelope");
    free(raw);

    int again = 1;
    err[0] = 0;
    rc = kl_atrest_convert_file(path, 1, 1u << 20, &again, err, sizeof err);
    check(rc == 0 && again == 0,
          "already-encrypted file is verified and left unchanged");

    // Person, face, voice and presence stores use the same transparent path.
    char ppath[PATH_MAX], fpath[PATH_MAX], vpath[PATH_MAX], prdir[PATH_MAX];
    snprintf(ppath, sizeof ppath, "%s/persons/persons.json", root);
    snprintf(fpath, sizeof fpath, "%s/faces/reference.json", root);
    snprintf(vpath, sizeof vpath, "%s/voices/reference.json", root);
    snprintf(prdir, sizeof prdir, "%s/presence", root);
    kl_env_set("KEPLER_PERSONS_FILE", ppath);
    kl_env_set("KEPLER_FACE_PROFILE", fpath);
    kl_env_set("KEPLER_VOICE_PROFILE", vpath);
    kl_env_set("KEPLER_PRESENCE_DIR", prdir);
    kl_atrest_clear_session();

    char serr[256] = "";
    PersonBook *pb = person_store_load(serr, sizeof serr);
    int ok = pb && person_ensure(pb, "Alice", NULL, NULL) &&
             person_set_notes(pb, "Alice", "private note marker", serr,
                              sizeof serr) == 0 &&
             person_store_save(pb, serr, sizeof serr) == 0;
    person_store_free(pb);
    raw = read_raw(ppath, &rawlen);
    check(ok && raw && kl_atrest_is_envelope(raw, rawlen) &&
              !contains(raw, rawlen, "private note marker"),
          "person store saves encrypted and hides notes");
    free(raw);

    const int dim = 128;
    float *e1 = basis(dim, 0);
    FaceBook *fb = face_book_load(serr, sizeof serr);
    VoiceBook *vb = voice_book_load(serr, sizeof serr);
    ok = e1 && fb && vb &&
         face_book_add_role(fb, "Alice", "owner", e1, dim, serr,
                            sizeof serr) == 0 &&
         face_book_save(fb, serr, sizeof serr) == 0 &&
         voice_book_add_role(vb, "Alice", "owner", e1, dim, serr,
                             sizeof serr) == 0 &&
         voice_book_save(vb, serr, sizeof serr) == 0;
    face_book_free(fb);
    voice_book_free(vb);
    char *fraw = read_raw(fpath, &rawlen);
    int fenc = fraw && kl_atrest_is_envelope(fraw, rawlen) &&
               !contains(fraw, rawlen, "Alice");
    free(fraw);
    char *vraw = read_raw(vpath, &rawlen);
    int venc = vraw && kl_atrest_is_envelope(vraw, rawlen) &&
               !contains(vraw, rawlen, "Alice");
    free(vraw);
    check(ok && fenc && venc,
          "face and voice books save encrypted without names");
#if !defined(_WIN32)
    {
        char pdir[PATH_MAX], fdir[PATH_MAX], vdir[PATH_MAX];
        snprintf(pdir, sizeof pdir, "%s/persons", root);
        snprintf(fdir, sizeof fdir, "%s/faces", root);
        snprintf(vdir, sizeof vdir, "%s/voices", root);
        int pm = 0, fm = 0, vm = 0;
        (void)kl_file_mode(pdir, &pm);
        (void)kl_file_mode(fdir, &fm);
        (void)kl_file_mode(vdir, &vm);
        check((pm & 0777) == 0700 && (fm & 0777) == 0700 &&
                  (vm & 0777) == 0700,
              "persons, faces and voices directories are created with 0700");
    }
#endif

    ok = presence_event_add("enter", "Alice", "owner", 1) == 0;
    size_t plen = 0;
    char evpath[PATH_MAX];
    snprintf(evpath, sizeof evpath, "%s/presence-events.json", prdir);
    char *eraw = read_raw(evpath, &plen);
    check(ok && eraw && kl_atrest_is_envelope(eraw, plen) &&
              !contains(eraw, plen, "Alice"),
          "presence event log saves encrypted");
    free(eraw);
#if !defined(_WIN32)
    {
        int prm = 0;
        (void)kl_file_mode(prdir, &prm);
        check((prm & 0777) == 0700,
              "presence directory is created with mode 0700");
    }
#endif

    // Without the passphrase the stores cannot be read.
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_atrest_clear_session();
    PersonBook *pb2 = person_store_load(serr, sizeof serr);
    FaceBook *fb2 = face_book_load(serr, sizeof serr);
    VoiceBook *vb2 = voice_book_load(serr, sizeof serr);
    PresenceEvent evs[4];
    int n = presence_events_read(evs, 4);
    check(!pb2 && !fb2 && !vb2 && n < 0,
          "encrypted stores refuse to load without a passphrase");
    if (pb2) person_store_free(pb2);
    if (fb2) face_book_free(fb2);
    if (vb2) voice_book_free(vb2);

    // Restoring the passphrase makes the same files readable again.
    kl_env_set("KEPLER_ATREST_PASSPHRASE", "file-pass-123");
    kl_atrest_clear_session();
    pb = person_store_load(serr, sizeof serr);
    const PersonRecord *pa = pb ? person_find(pb, "Alice") : NULL;
    check(pb && pa && strstr(pa->notes, "private note marker") != NULL,
          "person store reloads with the right passphrase");
    person_store_free(pb);

    n = presence_events_read(evs, 4);
    check(n == 1 && !strcmp(evs[0].name, "Alice"),
          "presence event log reloads with the right passphrase");

    // Clearing the session removes cached keys for the next process/test.
    kl_atrest_clear_session();
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    free(e1);
    free(root);
    printf("\nat-rest: %s (%d failures)\n",
           fails ? "FAILED" : "all checks passed", fails);
    return fails ? 1 : 0;
}
