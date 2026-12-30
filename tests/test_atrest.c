// test_atrest — optional at-rest encryption primitives, envelope handling and
// transparent store roundtrips (persons, faces, voices, presence, memory
// vectors and knowledge graph are covered by the CLI integration test).
#include "kl_crypto.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "agent_tools_internal.h"
#include "face_profile.h"
#include "person_store.h"
#include "presence.h"
#include "voice_profile.h"
#include "session_log.h"
#include "session_tabs.h"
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

    // ---- per-line envelopes and encrypted journals/sidecars ----------------
    kl_env_set("KEPLER_ATREST_PASSPHRASE", "journal-pass-456");
    kl_atrest_clear_session();
    char *lenc1 = NULL, *lenc2 = NULL, *ldec = NULL;
    size_t l1 = 0, l2 = 0, ld = 0;
    int lwas = -1;
    const char *line1 = "{\"role\":\"user\",\"content\":\"line secret one\"}";
    const char *line2 = "{\"role\":\"assistant\",\"content\":\"line secret two\"}";
    rc = kl_atrest_line_encrypt(root, NULL, 0, line1, strlen(line1), &lenc1,
                                &l1, err, sizeof err);
    check(rc == 0 && lenc1 && kl_atrest_line_is_envelope(lenc1, l1) &&
              !contains(lenc1, l1, "line secret one"),
          "line envelope encrypts one record without plaintext");
    rc = lenc1 ? kl_atrest_line_encrypt(root, lenc1, l1, line2, strlen(line2),
                                        &lenc2, &l2, err, sizeof err) : -1;
    check(rc == 0 && lenc2 && kl_atrest_line_is_envelope(lenc2, l2) &&
              !contains(lenc2, l2, "line secret two"),
          "next line envelope reuses the template salt");
    rc = lenc1 ? kl_atrest_line_decode(root, lenc1, l1, &ldec, &ld, &lwas,
                                       err, sizeof err) : -1;
    check(rc == 0 && lwas == 1 && ld == strlen(line1) &&
              !memcmp(ldec, line1, ld),
          "line envelope decrypts back to the original record");
    free(ldec); ldec = NULL; ld = 0; lwas = -1;
    rc = lenc2 ? kl_atrest_line_decode(root, lenc2, l2, &ldec, &ld, &lwas,
                                       err, sizeof err) : -1;
    check(rc == 0 && lwas == 1 && ld == strlen(line2) &&
              !memcmp(ldec, line2, ld),
          "template-derived line envelope decrypts independently");
    free(ldec); ldec = NULL; ld = 0;
    if (lenc2) {
        char *ct = strstr(lenc2, "ct=");
        if (ct) ct[3] = ct[3] == 'A' ? 'B' : 'A';
    }
    rc = lenc2 ? kl_atrest_line_decode(root, lenc2, l2, &ldec, &ld, NULL,
                                       err, sizeof err) : -1;
    check(rc != 0 && !ldec, "tampered line record fails authentication");
    free(lenc2);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", "wrong journal pass");
    kl_atrest_clear_session();
    rc = lenc1 ? kl_atrest_line_decode(root, lenc1, l1, &ldec, &ld, NULL,
                                       err, sizeof err) : -1;
    check(rc != 0 && !ldec && strstr(err, "wrong passphrase") != NULL,
          "line record rejects the wrong passphrase");
    free(lenc1);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", "journal-pass-456");
    kl_atrest_clear_session();

    char sdir[PATH_MAX];
    snprintf(sdir, sizeof sdir, "%s/sessions", root);
    kl_env_set("KLLM_CHAT_LOG_DIR", sdir);
    SessionLog *jl = slog_open(sdir);
    int jok = jl != NULL;
    if (jl) {
        jok &= slog_append(jl, "user", "journal secret marker") == 0;
        jok &= slog_append(jl, "assistant", "multi\nline 日本語") == 0;
        jok &= slog_append(jl, "user", "third record") == 0;
    }
    char jpath[PATH_MAX] = "";
    if (jl) snprintf(jpath, sizeof jpath, "%s", slog_path(jl));
    if (jl) slog_close(jl);
    size_t jraw_len = 0;
    char *jraw = jpath[0] ? read_raw(jpath, &jraw_len) : NULL;
    check(jok && jraw && kl_atrest_file_is_encrypted(jpath) == 1 &&
              contains(jraw, jraw_len, "KEPLER-ATREST-LINE-V1") &&
              !contains(jraw, jraw_len, "journal secret marker") &&
              !contains(jraw, jraw_len, "multi"),
          "encrypted journal keeps per-record envelopes without plaintext");
    free(jraw);

    SessionLog *jr = jpath[0] ? slog_open_path(jpath) : NULL;
    char *jrole = NULL, *jtext = NULL;
    int jread = jr && slog_count(jr) == 3 &&
                slog_read(jr, 0, &jrole, &jtext) == 0 && jrole && jtext &&
                !strcmp(jtext, "journal secret marker");
    free(jrole); free(jtext); jrole = jtext = NULL;
    check(jread, "encrypted journal reopens and reads every record");
    if (jr) {
        int app = slog_append(jr, "assistant", "appended after reopen") == 0;
        check(app && slog_count(jr) == 4 &&
                  slog_read(jr, 3, &jrole, &jtext) == 0 && jtext &&
                  !strcmp(jtext, "appended after reopen"),
              "encrypted journal appends and indexes a new record");
        free(jrole); free(jtext); jrole = jtext = NULL;
        slog_close(jr);
    }

    // Sidecars live next to the journal and are encrypted transparently too.
    int mok = slog_meta_write(jpath, "secret-model-path", 4096, "v-test") == 0;
    SlogMeta jm;
    int mr = mok ? slog_meta_read(jpath, &jm) : -1;
    char mpath[PATH_MAX];
    snprintf(mpath, sizeof mpath, "%s.meta", jpath);
    char *mraw = read_raw(mpath, &jraw_len);
    check(mok && mr == 0 && jm.ctx == 4096 &&
              !strcmp(jm.model, "secret-model-path") && mraw &&
              kl_atrest_is_envelope(mraw, jraw_len) &&
              !contains(mraw, jraw_len, "secret-model-path"),
          "journal .meta sidecar is encrypted and round-trips");
    free(mraw);

    int cmark = slog_append_path(jpath, SLOG_ROLE_COMPACT, "") == 0;
    int cok = cmark &&
              slog_compact_append(jpath, 4, 1, 1, "summary secret") == 0;
    SlogCompact sc;
    char spath[PATH_MAX];
    snprintf(spath, sizeof spath, "%s.summary", jpath);
    char *sraw = read_raw(spath, &jraw_len);
    int scl = cok ? slog_compact_load(jpath, &sc) : 0;
    check(cok && scl == 1 && sc.summary && !strcmp(sc.summary, "summary secret") &&
              sraw && kl_atrest_is_envelope(sraw, jraw_len) &&
              !contains(sraw, jraw_len, "summary secret"),
          "journal .summary sidecar is encrypted and round-trips");
    slog_compact_free(&sc);
    free(sraw);

    // Queue, parked approval, allow/deny and tabs.state use the same envelope.
    char qpath[PATH_MAX], ppath2[PATH_MAX], apath[PATH_MAX], dpath[PATH_MAX];
    session_queue_path(jpath, qpath, sizeof qpath);
    int qok = session_queue_push_back(jpath, "queued secret\nline") == 0;
    char *qraw = read_raw(qpath, &jraw_len);
    char *qmsg = NULL;
    int qpk = session_queue_peek(jpath, &qmsg);
    check(qok && qraw && kl_atrest_is_envelope(qraw, jraw_len) &&
              !contains(qraw, jraw_len, "queued secret") &&
              qpk == 1 && qmsg && !strcmp(qmsg, "queued secret\nline") &&
              session_queue_count(jpath) == 1,
          "session .queue sidecar is encrypted and round-trips");
    free(qraw); free(qmsg);

    SessionPark park_in, park_out;
    memset(&park_in, 0, sizeof park_in);
    snprintf(park_in.tool, sizeof park_in.tool, "shell_run");
    snprintf(park_in.args, sizeof park_in.args, "{\"cmd\":\"secret args\"}");
    snprintf(park_in.message, sizeof park_in.message, "queued secret\nline");
    snprintf(park_in.call_id, sizeof park_in.call_id, "call-42");
    snprintf(park_in.hash, sizeof park_in.hash, "0123456789abcdef0123456789abcdef");
    park_in.since = 1700000000;
    session_park_path(jpath, ppath2, sizeof ppath2);
    int pok = session_park_save(jpath, &park_in) == 0;
    char *praw = read_raw(ppath2, &jraw_len);
    int pl = pok ? session_park_load(jpath, &park_out) : 0;
    check(pok && praw && kl_atrest_is_envelope(praw, jraw_len) &&
              !contains(praw, jraw_len, "secret args") &&
              pl == 1 && !strcmp(park_out.tool, "shell_run") &&
              !strcmp(park_out.args, "{\"cmd\":\"secret args\"}") &&
              park_out.since == 1700000000,
          "session .park sidecar is encrypted and round-trips");
    free(praw);
    snprintf(apath, sizeof apath, "%s.allow", jpath);
    int aok = session_park_approve(jpath) == 1;
    char *araw = read_raw(apath, &jraw_len);
    check(aok && araw && kl_atrest_is_envelope(araw, jraw_len) &&
              !contains(araw, jraw_len, "shell_run"),
          "approved session .allow sidecar is encrypted");
    free(araw);
    check(session_allow_check_call(jpath, "shell_run",
                                   "0123456789abcdef0123456789abcdef") == 1,
          "encrypted .allow sidecar authorizes the exact call once");
    snprintf(dpath, sizeof dpath, "%s.deny", jpath);
    int dok = session_deny_add(jpath, "abcdefabcdefabcdefabcdefabcdefab") == 0;
    char *draw = read_raw(dpath, &jraw_len);
    check(dok && draw && kl_atrest_is_envelope(draw, jraw_len) &&
              !contains(draw, jraw_len, "abcdefabcdefabcdefabcdefabcdefab") &&
              session_deny_check(jpath, "abcdefabcdefabcdefabcdefabcdefab") == 1,
          "session .deny sidecar is encrypted and enforced");
    free(draw);

    char tdir[PATH_MAX], tfpath[PATH_MAX];
    snprintf(tdir, sizeof tdir, "%s/tabs", root);
    kl_env_set("KEPLER_TABS_DIR", tdir);
    session_tabs_file(tfpath, sizeof tfpath);
    SessionTabSet tabs_in, tabs_out;
    memset(&tabs_in, 0, sizeof tabs_in);
    tabs_in.active = 0;
    tabs_in.n = 1;
    snprintf(tabs_in.tab[0].path, sizeof tabs_in.tab[0].path, "%s", jpath);
    int tok = session_tabs_save(&tabs_in) == 0;
    char *traw = read_raw(tfpath, &jraw_len);
    memset(&tabs_out, 0, sizeof tabs_out);
    int trc = tok ? session_tabs_load(&tabs_out) : -1;
    check(tok && trc == 0 && traw && kl_atrest_is_envelope(traw, jraw_len) &&
              !contains(traw, jraw_len, "chat-") && tabs_out.n == 1 &&
              !strcmp(tabs_out.tab[0].path, jpath),
          "tabs.state is encrypted and round-trips");
    free(traw);
    kl_env_set("KEPLER_TABS_DIR", NULL);

    // Without the passphrase an encrypted journal cannot be opened or extended
    // with plaintext, and sidecars stay unreadable.
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_atrest_clear_session();
    unsigned long long before_sz = 0, after_sz = 0;
    (void)kl_file_size(jpath, &before_sz);
    int refuse_open = slog_open_path(jpath) == NULL;
    int refuse_append = slog_append_path(jpath, "user", "plaintext leak") != 0;
    (void)kl_file_size(jpath, &after_sz);
    int refuse_meta = slog_meta_read(jpath, &jm) != 0;
    char *noq = NULL;
    int refuse_q = session_queue_peek(jpath, &noq) != 1 && !noq;
    const char *envp = getenv("KEPLER_ATREST_PASSPHRASE");
    check(refuse_open && refuse_append && before_sz == after_sz &&
              !envp,
          "encrypted journal refuses plaintext without the passphrase");
    check(refuse_meta && refuse_q,
          "encrypted sidecars stay unreadable without the passphrase");

    // Migration: plaintext journals/sidecars convert to encrypted and back.
    char mdir[PATH_MAX], mj[PATH_MAX], msum[PATH_MAX], mmeta[PATH_MAX];
    char mq[PATH_MAX], mpark[PATH_MAX], mallow[PATH_MAX], mdeny[PATH_MAX];
    char mkv[PATH_MAX], mtabs[PATH_MAX];
    snprintf(mdir, sizeof mdir, "%s/migrate", root);
    snprintf(mj, sizeof mj, "%s/chat-20260101-000000-mig.jsonl", mdir);
    snprintf(msum, sizeof msum, "%s.summary", mj);
    snprintf(mmeta, sizeof mmeta, "%s.meta", mj);
    snprintf(mq, sizeof mq, "%s.queue", mj);
    snprintf(mpark, sizeof mpark, "%s.park", mj);
    snprintf(mallow, sizeof mallow, "%s.allow", mj);
    snprintf(mdeny, sizeof mdeny, "%s.deny", mj);
    snprintf(mkv, sizeof mkv, "%s.kv", mj);
    snprintf(mtabs, sizeof mtabs, "%s/tabs.state", mdir);
    kl_mkdir_p(mdir);
    const char *orig_j =
        "{\"role\":\"user\",\"content\":\"migrate secret\"}\n"
        "{\"role\":\"compact\",\"content\":\"\"}\n"
        "{\"role\":\"assistant\",\"content\":\"migrate reply\"}\n";
    const char *orig_sum =
        "{\"boundary\":1,\"keep\":0,\"compactions\":1,\"ts\":1,"
        "\"summary\":\"migrate summary\"}\n";
    const char *orig_meta = "version=v1\nmodel=migrate-model\nctx=2048\n";
    const char *orig_q = "migrate queue\\nline\n";
    const char *orig_park = "tool=migrate_tool\nargs={}\nmessage=hi\n"
                            "call_id=c1\nhash=abc\nsince=1\n";
    const char *orig_allow = "tool=migrate_tool\nhash=abc\n";
    const char *orig_deny = "migrate-deny-digest\n";
    const char *orig_kv = "KLSNAP1\0binary-kv-secret";
    size_t orig_kv_len = 8 + strlen("binary-kv-secret");
    const char *orig_tabs = "version=1\nactive=1\ntab=migrate-tab\n";
    char werr2[128] = "";
    int files_ok =
        kl_write_file_atomic_bytes(mj, orig_j, strlen(orig_j), 0600, werr2, sizeof werr2) == 0 &&
        kl_write_file_atomic_bytes(msum, orig_sum, strlen(orig_sum), 0600, werr2, sizeof werr2) == 0 &&
        kl_write_file_atomic_bytes(mmeta, orig_meta, strlen(orig_meta), 0600, werr2, sizeof werr2) == 0 &&
        kl_write_file_atomic_bytes(mq, orig_q, strlen(orig_q), 0600, werr2, sizeof werr2) == 0 &&
        kl_write_file_atomic_bytes(mpark, orig_park, strlen(orig_park), 0600, werr2, sizeof werr2) == 0 &&
        kl_write_file_atomic_bytes(mallow, orig_allow, strlen(orig_allow), 0600, werr2, sizeof werr2) == 0 &&
        kl_write_file_atomic_bytes(mdeny, orig_deny, strlen(orig_deny), 0600, werr2, sizeof werr2) == 0 &&
        kl_write_file_atomic_bytes(mkv, orig_kv, orig_kv_len, 0600, werr2, sizeof werr2) == 0 &&
        kl_write_file_atomic_bytes(mtabs, orig_tabs, strlen(orig_tabs), 0600, werr2, sizeof werr2) == 0;
    check(files_ok, "plaintext migration fixtures written");
    kl_env_set("KLLM_CHAT_LOG_DIR", mdir);
    kl_env_set("KLLM_CHAT_MAIN_JOURNAL", mj);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", "journal-pass-456");
    kl_atrest_clear_session();
    int changed2 = 0;
    err[0] = 0;
    int mrc = slog_convert_atrest(1, &changed2, err, sizeof err);
    int all_enc =
        mrc == 0 && changed2 == 9 &&
        kl_atrest_file_is_encrypted(mj) == 1 &&
        kl_atrest_file_is_encrypted(msum) == 1 &&
        kl_atrest_file_is_encrypted(mmeta) == 1 &&
        kl_atrest_file_is_encrypted(mq) == 1 &&
        kl_atrest_file_is_encrypted(mpark) == 1 &&
        kl_atrest_file_is_encrypted(mallow) == 1 &&
        kl_atrest_file_is_encrypted(mdeny) == 1 &&
        kl_atrest_file_is_encrypted(mkv) == 1 &&
        kl_atrest_file_is_encrypted(mtabs) == 1;
    char *mraw2 = read_raw(mj, &jraw_len);
    check(all_enc && mraw2 && !contains(mraw2, jraw_len, "migrate secret") &&
              contains(mraw2, jraw_len, "KEPLER-ATREST-LINE-V1"),
          "migration encrypts journals, all sidecars and .kv");
    free(mraw2);
    SessionLog *ml = slog_open_path(mj);
    char *mrole = NULL, *mt = NULL;
    int mread = ml && slog_count(ml) == 3 &&
                slog_read(ml, 0, &mrole, &mt) == 0 && mt &&
                !strcmp(mt, "migrate secret");
    free(mrole); free(mt);
    if (ml) slog_close(ml);
    SlogCompact mc;
    int mcomp = slog_compact_load(mj, &mc) == 1 && mc.summary &&
                !strcmp(mc.summary, "migrate summary");
    if (mcomp) slog_compact_free(&mc);
    SlogMeta mm;
    int mmetaok = slog_meta_read(mj, &mm) == 0 && mm.ctx == 2048 &&
                  !strcmp(mm.model, "migrate-model");
    char *mqmsg = NULL;
    int mqok = session_queue_peek(mj, &mqmsg) == 1 && mqmsg &&
               !strcmp(mqmsg, "migrate queue\nline");
    free(mqmsg);
    check(mread && mcomp && mmetaok && mqok,
          "migrated encrypted session data reads through normal APIs");

    changed2 = 0;
    err[0] = 0;
    mrc = slog_convert_atrest(0, &changed2, err, sizeof err);
    char *dj = read_raw(mj, &jraw_len);
    char *dkv = read_raw(mkv, &jraw_len);
    char *dmeta = read_raw(mmeta, &jraw_len);
    int dec_ok = mrc == 0 && changed2 == 9 && dj && dkv &&
                 kl_atrest_file_is_encrypted(mj) == 0 &&
                 kl_atrest_file_is_encrypted(mkv) == 0 &&
                 kl_atrest_file_is_encrypted(mmeta) == 0 &&
                 contains(dj, jraw_len, "migrate secret");
    free(dj); free(dkv); free(dmeta);
    check(dec_ok, "migration decrypts every file back to plaintext");
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    kl_env_set("KLLM_CHAT_LOG_DIR", NULL);
    kl_env_set("KLLM_CHAT_MAIN_JOURNAL", NULL);
    kl_atrest_clear_session();
    SessionLog *plain = slog_open_path(mj);
    char *pr = NULL, *pt = NULL;
    int plain_read = plain && slog_read(plain, 2, &pr, &pt) == 0 && pt &&
                     !strcmp(pt, "migrate reply");
    free(pr); free(pt);
    if (plain) slog_close(plain);
    check(plain_read, "plaintext journal works after decrypt migration");

    // Daemon stores (queue and schedule/history) share the whole-file
    // at-rest envelope and convert together with `kepler person encrypt`.
    char qdir[PATH_MAX], sdir2[PATH_MAX], qpath2[PATH_MAX], spath2[PATH_MAX];
    snprintf(qdir, sizeof qdir, "%s/queue", root);
    snprintf(sdir2, sizeof sdir2, "%s/sched", root);
    snprintf(qpath2, sizeof qpath2, "%s/queue.jsonl", qdir);
    snprintf(spath2, sizeof spath2, "%s/schedule.jsonl", sdir2);
    kl_env_set("KEPLER_QUEUE_DIR", qdir);
    kl_env_set("KEPLER_SCHEDULE_DIR", sdir2);
    kl_env_set("KEPLER_ATREST_PASSPHRASE", "daemon-pass-789");
    kl_atrest_clear_session();
    long long now = 1700000000LL;
    long long qid = 0, sid = 0;
    char *oq = NULL, *os = NULL, *eq = NULL, *es = NULL;
    char *qargv[] = { "true", NULL };
    int dq_ok = agent_queue_add(qargv, 1, now + 3600, 1, 10, now, &qid, 0,
                              &oq, &eq) == 0;
    free(oq); free(eq); oq = eq = NULL;
    int sok = agent_schedule_add("daemon title secret", "daemon message secret",
                                 now + 3600, 0, now, &sid, 0, &os, &es) == 0;
    free(os); free(es); os = es = NULL;
    char *dqraw = read_raw(qpath2, &jraw_len);
    char *sraw2 = read_raw(spath2, &jraw_len);
    check(dq_ok && sok && dqraw && sraw2 &&
              kl_atrest_is_envelope(dqraw, jraw_len) &&
              kl_atrest_is_envelope(sraw2, jraw_len) &&
              !contains(dqraw, jraw_len, "true") &&
              !contains(sraw2, jraw_len, "daemon title secret"),
          "daemon queue/schedule stores save encrypted");
    free(dqraw); free(sraw2);

    oq = os = eq = es = NULL;
    int qlist = agent_queue_list(10, NULL, now, 0, &oq, &eq) == 0 && oq &&
                strstr(oq, "true") != NULL;
    int slist = agent_schedule_list(now, 10, 0, 0, &os, &es) == 0 && os &&
                strstr(os, "daemon title secret") != NULL;
    free(oq); free(eq); free(os); free(es); oq = os = eq = es = NULL;
    check(qlist && slist,
          "encrypted daemon stores load with the passphrase");

    kl_env_set("KEPLER_ATREST_PASSPHRASE", "wrong daemon pass");
    kl_atrest_clear_session();
    oq = os = eq = es = NULL;
    int qbad = agent_queue_list(10, NULL, now, 0, &oq, &eq) != 0 && eq;
    free(oq); free(eq); oq = eq = NULL;
    int sbad = agent_schedule_list(now, 10, 0, 0, &os, &es) != 0 && es;
    free(os); free(es); os = es = NULL;
    check(qbad && sbad,
          "encrypted daemon stores reject the wrong passphrase");

    int cq = 0, cs = 0;
    char *ce = NULL;
    kl_env_set("KEPLER_ATREST_PASSPHRASE", "daemon-pass-789");
    kl_atrest_clear_session();
    int dcq = agent_queue_convert_atrest(0, &cq, &ce) == 0 && cq == 1;
    free(ce); ce = NULL;
    int dcs = agent_schedule_convert_atrest(0, &cs, &ce) == 0 && cs == 1;
    free(ce); ce = NULL;
    dqraw = read_raw(qpath2, &jraw_len);
    int qplain = dqraw && !kl_atrest_is_envelope(dqraw, jraw_len) &&
                 contains(dqraw, jraw_len, "true");
    free(dqraw);
    sraw2 = read_raw(spath2, &jraw_len);
    int splain = sraw2 && !kl_atrest_is_envelope(sraw2, jraw_len) &&
                 contains(sraw2, jraw_len, "daemon title secret");
    free(sraw2);
    check(dcq && dcs && qplain && splain,
          "daemon store conversion decrypts queue and schedule to plaintext");

    int ecq = 0, ecs = 0;
    ce = NULL;
    int rcq = agent_queue_convert_atrest(1, &ecq, &ce) == 0 && ecq == 1;
    free(ce); ce = NULL;
    int rcs = agent_schedule_convert_atrest(1, &ecs, &ce) == 0 && ecs == 1;
    free(ce); ce = NULL;
    dqraw = read_raw(qpath2, &jraw_len);
    sraw2 = read_raw(spath2, &jraw_len);
    check(rcq && rcs && dqraw && sraw2 &&
              kl_atrest_is_envelope(dqraw, jraw_len) &&
              kl_atrest_is_envelope(sraw2, jraw_len) &&
              !contains(sraw2, jraw_len, "daemon message secret"),
          "daemon store conversion encrypts queue and schedule");
    if (dqraw) {
        char *ct = strstr(dqraw, "ct=");
        if (ct) ct[3] = ct[3] == 'A' ? 'B' : 'A';
        char werr3[128] = "";
        (void)kl_write_file_atomic_bytes(qpath2, dqraw, jraw_len, 0600,
                                         werr3, sizeof werr3);
    }
    free(dqraw); free(sraw2);
    oq = eq = NULL;
    int qtamper = agent_queue_list(10, NULL, now, 0, &oq, &eq) != 0 && eq;
    free(oq); free(eq);
    check(qtamper, "tampered encrypted daemon store fails authentication");
    kl_env_set("KEPLER_QUEUE_DIR", NULL);
    kl_env_set("KEPLER_SCHEDULE_DIR", NULL);

    // Clearing the session removes cached keys for the next process/test.
    kl_atrest_clear_session();
    kl_env_set("KEPLER_ATREST_PASSPHRASE", NULL);
    free(e1);
    free(root);
    printf("\nat-rest: %s (%d failures)\n",
           fails ? "FAILED" : "all checks passed", fails);
    return fails ? 1 : 0;
}
