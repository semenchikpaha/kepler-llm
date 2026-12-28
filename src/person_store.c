// person_store.c — shared person profiles (see include/person_store.h).
#include "person_store.h"

#include "agent_tools_internal.h"
#include "face_profile.h"
#include "kl_json.h"
#include "kl_platform.h"
#include "kl_util.h"
#include "presence.h"
#include "voice_profile.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PERSON_MAX_FILE (4u << 20)

struct PersonBook {
    PersonRecord *v;
    int n, cap;
};

const char *person_store_path(void) {
    static char path[1024];
    const char *env = getenv("KEPLER_PERSONS_FILE");
    if (env && *env) return env;
    char dir[768];
    if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir, sizeof dir) != 0)
        snprintf(dir, sizeof dir, ".");
    snprintf(path, sizeof path, "%s/persons/persons.json", dir);
    return path;
}

static void ptrim(const char *in, char out[PERSON_NAME_MAX]) {
    if (!in) { out[0] = 0; return; }
    while (*in == ' ' || *in == '\t' || *in == '\r' || *in == '\n') in++;
    const char *e = in + strlen(in);
    while (e > in && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' ||
                      e[-1] == '\n'))
        e--;
    size_t n = (size_t)(e - in);
    if (n >= PERSON_NAME_MAX) n = PERSON_NAME_MAX - 1;
    memcpy(out, in, n);
    out[n] = 0;
}

int person_valid_name(const char *name) {
    if (!name || !*name) return 0;
    while (*name == ' ' || *name == '\t') name++;
    if (!*name) return 0;
    size_t n = strlen(name);
    if (n >= PERSON_NAME_MAX) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) return 0;
        if (*p == ':' || *p == '"' || *p == '\\' || *p == '[' || *p == ']')
            return 0;
    }
    return 1;
}

int person_valid_id(const char *id) {
    if (!id || !*id || strlen(id) >= PERSON_ID_MAX) return 0;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++)
        if (!(isalnum(*p) || *p == '-' || *p == '_')) return 0;
    return 1;
}

static int role_valid(const char *r) {
    return r && (!strcmp(r, "owner") || !strcmp(r, "member") ||
                !strcmp(r, "guest"));
}

static int status_valid(const char *s) {
    return s && (!strcmp(s, "confirmed") || !strcmp(s, "provisional"));
}

static int name_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return *a == 0 && *b == 0;
}

static int guestish(const char *name) {
    return voice_profile_is_guest_name(name);
}

static int rec_has_name(const PersonRecord *r, const char *name) {
    if (!r || !name || !*name) return 0;
    if (name_eq(r->name, name)) return 1;
    for (int i = 0; i < r->nalias; i++)
        if (name_eq(r->aliases[i], name)) return 1;
    return 0;
}

static int book_find_index(const PersonBook *b, const char *name_or_id) {
    if (!b || !name_or_id || !*name_or_id) return -1;
    for (int i = 0; i < b->n; i++)
        if (strcmp(b->v[i].id, name_or_id) == 0) return i;
    char clean[PERSON_NAME_MAX];
    ptrim(name_or_id, clean);
    // Prefer canonical names over aliases so a new guest-N slot never gets
    // captured by a stale alias.
    for (int i = 0; i < b->n; i++)
        if (name_eq(b->v[i].name, clean)) return i;
    if (guestish(clean)) return -1;
    for (int i = 0; i < b->n; i++)
        for (int a = 0; a < b->v[i].nalias; a++)
            if (name_eq(b->v[i].aliases[a], clean)) return i;
    return -1;
}

const PersonRecord *person_find(const PersonBook *b, const char *name_or_id) {
    int i = book_find_index(b, name_or_id);
    return i >= 0 ? &b->v[i] : NULL;
}

int person_lookup_id(const PersonBook *b, const char *name, char *out,
                     size_t cap) {
    if (out && cap) out[0] = 0;
    int i = book_find_index(b, name);
    if (i < 0) return 0;
    if (out && cap) snprintf(out, cap, "%s", b->v[i].id);
    return 1;
}

int person_store_count(const PersonBook *b) { return b ? b->n : 0; }

const PersonRecord *person_store_at(const PersonBook *b, int i) {
    return b && i >= 0 && i < b->n ? &b->v[i] : NULL;
}

static int book_add_record(PersonBook *b, const PersonRecord *r) {
    if (!b || !r) return -1;
    if (b->n >= PERSON_MAX) return -1;
    if (b->n == b->cap) {
        int nc = b->cap ? b->cap * 2 : 8;
        if (nc > PERSON_MAX) nc = PERSON_MAX;
        if (nc <= b->n) return -1;
        PersonRecord *nv = realloc(b->v, (size_t)nc * sizeof *nv);
        if (!nv) return -1;
        b->v = nv;
        b->cap = nc;
    }
    b->v[b->n++] = *r;
    return 0;
}

static int book_id_exists(const PersonBook *b, const char *id) {
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->v[i].id, id)) return 1;
    return 0;
}

static void make_id(PersonBook *b, const char *name, char out[PERSON_ID_MAX]) {
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        unsigned char c = *p;
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        h ^= c;
        h *= 1099511628211ULL;
    }
    h ^= (uint64_t)time(NULL);
    for (int attempt = 0; attempt < 256; attempt++) {
        uint64_t x = h + (uint64_t)attempt * 0x9e3779b97f4a7c15ULL;
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33;
        snprintf(out, PERSON_ID_MAX, "p-%012llx",
                 (unsigned long long)(x & 0xffffffffffffULL));
        if (!book_id_exists(b, out)) return;
    }
    snprintf(out, PERSON_ID_MAX, "p-%012llx",
             (unsigned long long)(time(NULL) & 0xffffffffffffULL));
}

static int book_has_owner(const PersonBook *b) {
    for (int i = 0; i < b->n; i++)
        if (!strcmp(b->v[i].role, "owner")) return 1;
    return 0;
}

PersonRecord *person_ensure(PersonBook *b, const char *name, const char *role,
                            const char *status) {
    if (!b || !name || !person_valid_name(name)) return NULL;
    char clean[PERSON_NAME_MAX];
    ptrim(name, clean);
    int idx = book_find_index(b, clean);
    long long now = (long long)time(NULL);
    if (idx >= 0) {
        PersonRecord *r = &b->v[idx];
        if (role && *role && role_valid(role) && strcmp(r->role, role) != 0)
            snprintf(r->role, sizeof r->role, "%s", role);
        if (status && *status && status_valid(status) &&
            strcmp(r->status, status) != 0)
            snprintf(r->status, sizeof r->status, "%s", status);
        r->last_seen = now;
        return r;
    }
    PersonRecord rec;
    memset(&rec, 0, sizeof rec);
    snprintf(rec.name, sizeof rec.name, "%s", clean);
    make_id(b, clean, rec.id);
    const char *r0 = role && *role && role_valid(role)
                         ? role
                         : (book_has_owner(b) ? "member" : "owner");
    snprintf(rec.role, sizeof rec.role, "%s", r0);
    const char *s0 = status && *status && status_valid(status)
                         ? status
                         : ((guestish(clean) || strcmp(r0, "guest") == 0)
                                ? "provisional"
                                : "confirmed");
    snprintf(rec.status, sizeof rec.status, "%s", s0);
    rec.first_seen = rec.last_seen = now;
    if (book_add_record(b, &rec) != 0) return NULL;
    return &b->v[b->n - 1];
}

int person_set_role(PersonBook *b, const char *name_or_id, const char *role,
                    char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!b || !role_valid(role)) {
        if (err) snprintf(err, cap, "person store: role must be owner, member or guest");
        return -1;
    }
    int idx = book_find_index(b, name_or_id);
    if (idx < 0) {
        if (err) snprintf(err, cap, "person store: unknown person \"%s\"",
                          name_or_id ? name_or_id : "");
        return -1;
    }
    for (int i = 0; i < b->n; i++)
        if (i != idx && !strcmp(role, "owner") &&
            !strcmp(b->v[i].role, "owner"))
            snprintf(b->v[i].role, sizeof b->v[i].role, "%s", "member");
    snprintf(b->v[idx].role, sizeof b->v[idx].role, "%s", role);
    return 0;
}

int person_set_status(PersonBook *b, const char *name_or_id,
                      const char *status, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!b || !status_valid(status)) {
        if (err) snprintf(err, cap,
                          "person store: status must be confirmed or provisional");
        return -1;
    }
    int idx = book_find_index(b, name_or_id);
    if (idx < 0) {
        if (err) snprintf(err, cap, "person store: unknown person \"%s\"",
                          name_or_id ? name_or_id : "");
        return -1;
    }
    snprintf(b->v[idx].status, sizeof b->v[idx].status, "%s", status);
    return 0;
}

int person_set_notes(PersonBook *b, const char *name_or_id, const char *notes,
                     char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    int idx = book_find_index(b, name_or_id);
    if (idx < 0) {
        if (err) snprintf(err, cap, "person store: unknown person \"%s\"",
                          name_or_id ? name_or_id : "");
        return -1;
    }
    if (!notes) notes = "";
    if (strlen(notes) >= PERSON_NOTES_MAX) {
        if (err) snprintf(err, cap, "person store: notes are too long");
        return -1;
    }
    for (const unsigned char *p = (const unsigned char *)notes; *p; p++)
        if (*p < 0x20 && *p != '\n' && *p != '\t') {
            if (err) snprintf(err, cap, "person store: notes contain control chars");
            return -1;
        }
    snprintf(b->v[idx].notes, sizeof b->v[idx].notes, "%s", notes);
    return 0;
}

int person_add_alias(PersonBook *b, const char *name_or_id, const char *alias,
                     char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    int idx = book_find_index(b, name_or_id);
    if (idx < 0) {
        if (err) snprintf(err, cap, "person store: unknown person \"%s\"",
                          name_or_id ? name_or_id : "");
        return -1;
    }
    if (!alias || !*alias) return 0;
    if (!person_valid_name(alias)) {
        if (err) snprintf(err, cap, "person store: invalid alias");
        return -1;
    }
    char clean[PERSON_NAME_MAX];
    ptrim(alias, clean);
    if (guestish(clean)) return 0; // ephemeral guest slots are reusable
    if (name_eq(b->v[idx].name, clean)) return 0;
    for (int i = 0; i < b->v[idx].nalias; i++)
        if (name_eq(b->v[idx].aliases[i], clean)) return 0;
    if (b->v[idx].nalias >= PERSON_ALIAS_MAX) return 0; // bounded
    snprintf(b->v[idx].aliases[b->v[idx].nalias++],
             sizeof b->v[idx].aliases[0], "%s", clean);
    return 0;
}

int person_touch(PersonBook *b, const char *name_or_id) {
    int idx = book_find_index(b, name_or_id);
    if (idx < 0) return 0;
    b->v[idx].last_seen = (long long)time(NULL);
    return 1;
}

// ---- JSON load / save ------------------------------------------------------

static int parse_ll(KlJsonCur obj, const char *key, long long def,
                    long long *out) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) { *out = def; return 0; }
    kl_json_ws(&v);
    if (v.p >= v.e || !(*v.p == '-' || (*v.p >= '0' && *v.p <= '9')))
        return -1;
    *out = kl_json_ll(v);
    if (*out < 0) return -1;
    return 0;
}

PersonBook *person_store_load(char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    PersonBook *b = calloc(1, sizeof *b);
    if (!b) {
        if (err) snprintf(err, cap, "person store: out of memory");
        return NULL;
    }
    const char *path = person_store_path();
    if (!kl_file_exists(path)) return b;
    char *text = NULL;
    size_t len = 0;
    char rerr[256] = "";
    if (kl_file_read_all(path, PERSON_MAX_FILE, 0, &text, &len, rerr,
                         sizeof rerr) != 0) {
        if (err) snprintf(err, cap, "cannot read %s: %s", path,
                          rerr[0] ? rerr : "read failed");
        person_store_free(b);
        return NULL;
    }
    const char *doc_end = NULL;
    if (kl_json_skip(text, text + len, &doc_end, 0) != 0) {
        if (err) snprintf(err, cap, "person store: malformed JSON in %s", path);
        free(text);
        person_store_free(b);
        return NULL;
    }
    while (doc_end < text + len &&
           (*doc_end == ' ' || *doc_end == '\t' || *doc_end == '\n' ||
            *doc_end == '\r'))
        doc_end++;
    if (doc_end != text + len) {
        if (err) snprintf(err, cap, "person store: trailing data in %s", path);
        free(text);
        person_store_free(b);
        return NULL;
    }
    KlJsonCur root = { text, text + len };
    KlJsonCur persons;
    if (!kl_json_member(root, "persons", &persons) ||
        persons.p >= persons.e || *persons.p != '[') {
        if (err) snprintf(err, cap, "person store: missing persons array in %s",
                          path);
        free(text);
        person_store_free(b);
        return NULL;
    }
    KlJsonCur entry;
    int got;
    while ((got = kl_json_arr_next(&persons, &entry)) == 1) {
        KlJsonCur v;
        char *id = kl_json_member(entry, "id", &v) ? kl_json_str(&v) : NULL;
        char *name = kl_json_member(entry, "name", &v) ? kl_json_str(&v) : NULL;
        char *role = kl_json_member(entry, "role", &v) ? kl_json_str(&v) : NULL;
        char *status = kl_json_member(entry, "status", &v)
                           ? kl_json_str(&v) : NULL;
        char *notes = kl_json_member(entry, "notes", &v) ? kl_json_str(&v) : NULL;
        int bad = 0;
        if (!id || !person_valid_id(id) || book_id_exists(b, id)) bad = 1;
        if (!name || !person_valid_name(name) || book_find_index(b, name) >= 0)
            bad = 1;
        if (!role) role = strdup("member");
        if (!status) status = strdup("confirmed");
        if (!notes) notes = strdup("");
        if (!role || !status || !notes || !role_valid(role) ||
            !status_valid(status) || strlen(notes) >= PERSON_NOTES_MAX)
            bad = 1;
        PersonRecord rec;
        memset(&rec, 0, sizeof rec);
        if (!bad) {
            ptrim(name, rec.name);
            snprintf(rec.id, sizeof rec.id, "%s", id);
            snprintf(rec.role, sizeof rec.role, "%s", role);
            snprintf(rec.status, sizeof rec.status, "%s", status);
            snprintf(rec.notes, sizeof rec.notes, "%s", notes);
            if (parse_ll(entry, "first_seen", 0, &rec.first_seen) != 0 ||
                parse_ll(entry, "last_seen", rec.first_seen, &rec.last_seen) != 0)
                bad = 1;
        }
        if (!bad) {
            KlJsonCur al;
            if (kl_json_member(entry, "aliases", &al) && al.p < al.e &&
                *al.p == '[') {
                KlJsonCur ae;
                int ag;
                while ((ag = kl_json_arr_next(&al, &ae)) == 1) {
                    char *s = kl_json_str(&ae);
                    if (!s || !person_valid_name(s) ||
                        rec.nalias >= PERSON_ALIAS_MAX) {
                        free(s);
                        bad = 1;
                        break;
                    }
                    char al[PERSON_NAME_MAX];
                    ptrim(s, al);
                    if (!name_eq(rec.name, al) && !rec_has_name(&rec, al))
                        snprintf(rec.aliases[rec.nalias++], PERSON_NAME_MAX,
                                 "%s", al);
                    free(s);
                }
                if (ag != 0) bad = 1;
            }
        }
        if (!bad && book_add_record(b, &rec) != 0) bad = 1;
        free(id); free(name); free(role); free(status); free(notes);
        if (bad) {
            if (err) snprintf(err, cap, "person store: invalid entry in %s", path);
            free(text);
            person_store_free(b);
            return NULL;
        }
    }
    free(text);
    if (got != 0) {
        if (err) snprintf(err, cap, "person store: malformed persons array");
        person_store_free(b);
        return NULL;
    }
    return b;
}

void person_store_free(PersonBook *b) {
    if (!b) return;
    free(b->v);
    free(b);
}

static int json_put_str(FILE *f, const char *s) {
    if (fputc('"', f) == EOF) return -1;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '"' || *p == '\\') {
            if (fputc('\\', f) == EOF || fputc(*p, f) == EOF) return -1;
        } else if (*p == '\n') {
            if (fputs("\\n", f) == EOF) return -1;
        } else if (*p == '\r') {
            if (fputs("\\r", f) == EOF) return -1;
        } else if (*p == '\t') {
            if (fputs("\\t", f) == EOF) return -1;
        } else if (*p < 0x20) {
            if (fprintf(f, "\\u%04x", *p) < 0) return -1;
        } else if (fputc(*p, f) == EOF) {
            return -1;
        }
    }
    return fputc('"', f) == EOF ? -1 : 0;
}

static int write_persons_json(FILE *f, void *ctx) {
    const PersonBook *b = ctx;
    if (fputs("{\n  \"version\": 1,\n  \"persons\": [\n", f) == EOF) return -1;
    for (int i = 0; i < b->n; i++) {
        const PersonRecord *r = &b->v[i];
        if (fputs("    {\"id\": ", f) == EOF || json_put_str(f, r->id) ||
            fputs(", \"name\": ", f) == EOF || json_put_str(f, r->name) ||
            fputs(", \"role\": ", f) == EOF || json_put_str(f, r->role) ||
            fputs(", \"status\": ", f) == EOF || json_put_str(f, r->status) ||
            fputs(", \"aliases\": [", f) == EOF)
            return -1;
        for (int a = 0; a < r->nalias; a++) {
            if (fputs(a ? ", " : "", f) == EOF || json_put_str(f, r->aliases[a]))
                return -1;
        }
        if (fputs("], \"notes\": ", f) == EOF || json_put_str(f, r->notes) ||
            fprintf(f, ", \"first_seen\": %lld, \"last_seen\": %lld}%s\n",
                    r->first_seen, r->last_seen, i + 1 < b->n ? "," : "") < 0)
            return -1;
    }
    if (fputs("  ]\n}\n", f) == EOF) return -1;
    return 0;
}

int person_store_save(const PersonBook *b, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    if (!b) {
        if (err) snprintf(err, cap, "person store: no book");
        return -1;
    }
    const char *path = person_store_path();
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = 0;
        if (dir[0]) kl_mkdir_p(dir);
    }
    char lockpath[1100];
    snprintf(lockpath, sizeof lockpath, "%s.lock", path);
    char lerr[256] = "";
    void *lk = kl_file_lock(lockpath, 1, 0, lerr, sizeof lerr);
    if (!lk) {
        if (err) snprintf(err, cap, "cannot lock %s: %s", path,
                          lerr[0] ? lerr : "lock failed");
        return -1;
    }
    char werr[256] = "";
    int rc = kl_write_file_atomic_mode(path, write_persons_json, (void *)b,
                                       0600, werr, sizeof werr);
    kl_file_unlock(lk);
    if (rc != 0) {
        if (err) snprintf(err, cap, "cannot save %s: %s", path,
                          werr[0] ? werr : "write failed");
        return -1;
    }
    return 0;
}

// ---- prompt lines ----------------------------------------------------------

char *person_prompt_line(const PersonBook *b, const char *name_or_id) {
    const PersonRecord *r = person_find(b, name_or_id);
    if (!r) return strdup("");
    char aliases[PERSON_ALIAS_MAX * (PERSON_NAME_MAX + 2) + 1] = "";
    size_t off = 0;
    for (int i = 0; i < r->nalias; i++) {
        if (off && off + 2 < sizeof aliases) {
            aliases[off++] = ',';
            aliases[off++] = ' ';
            aliases[off] = 0;
        }
        off += (size_t)snprintf(aliases + off, sizeof aliases - off, "%s",
                                r->aliases[i]);
        if (off >= sizeof aliases) { aliases[sizeof aliases - 1] = 0; break; }
    }
    char notes[PERSON_NOTES_MAX];
    snprintf(notes, sizeof notes, "%s", r->notes);
    for (char *p = notes; *p; p++)
        if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    if (notes[0] && aliases[0])
        return kl_asprintf("[Person profile: id=%s, name=%s, role=%s, status=%s, "
                           "aliases=%s; notes: %s]",
                           r->id, r->name, r->role, r->status, aliases, notes);
    if (notes[0])
        return kl_asprintf("[Person profile: id=%s, name=%s, role=%s, status=%s; "
                           "notes: %s]",
                           r->id, r->name, r->role, r->status, notes);
    if (aliases[0])
        return kl_asprintf("[Person profile: id=%s, name=%s, role=%s, status=%s, "
                           "aliases=%s]",
                           r->id, r->name, r->role, r->status, aliases);
    return kl_asprintf("[Person profile: id=%s, name=%s, role=%s, status=%s]",
                       r->id, r->name, r->role, r->status);
}

char *person_brief_line(const PersonBook *b, const char *name_or_id) {
    const PersonRecord *r = person_find(b, name_or_id);
    if (!r) return strdup("");
    return kl_asprintf("%s (id=%s, role=%s, status=%s)", r->name, r->id,
                       r->role, r->status);
}

int person_store_id_for_name(const char *name, char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    if (!name || !*name) return 0;
    char err[256] = "";
    PersonBook *b = person_store_load(err, sizeof err);
    if (!b) return 0;
    int found = person_lookup_id(b, name, out, cap);
    person_store_free(b);
    return found;
}

// ---- cross-book operations -------------------------------------------------

static void person_presence_scrub(const char *name) {
    PresenceSnapshot s;
    if (!name || !*name || presence_read(&s, NULL, 0) != 0) return;
    int changed = 0, w = 0;
    for (int i = 0; i < s.nfaces; i++) {
        if (s.faces[i].known && name_eq(s.faces[i].name, name)) {
            changed = 1;
            continue;
        }
        if (w != i) s.faces[w] = s.faces[i];
        w++;
    }
    s.nfaces = w;
    if (s.voice.identified && name_eq(s.voice.name, name)) {
        s.voice.identified = 0;
        s.voice.speaking = 0;
        s.voice.name[0] = 0;
        s.voice.role[0] = 0;
        changed = 1;
    }
    if (changed) {
        (void)presence_write_camera(&s.camera, s.faces, s.nfaces, NULL, 0);
        (void)presence_write_voice(&s.voice, NULL, 0);
    }
}

static const char *pick_role(const char *a, const char *b) {
    if (a && !strcmp(a, "owner")) return "owner";
    if (b && !strcmp(b, "owner")) return "owner";
    if (a && *a) return a;
    if (b && *b) return b;
    return NULL;
}

static void sync_one(PersonBook *b, const char *nm, const char *role_in,
                     int *store_changed, char *err, size_t cap, int *ok) {
    const PersonRecord *cur = person_find(b, nm);
    char role[PERSON_ROLE_MAX] = "";
    const char *picked = pick_role(role_in, cur ? cur->role : NULL);
    if (picked) snprintf(role, sizeof role, "%s", picked);
    const char *st = (guestish(nm) || (role[0] && !strcmp(role, "guest")))
                         ? "provisional" : "confirmed";
    if (cur && !strcmp(cur->status, "confirmed")) st = "confirmed";
    if (!cur || (role[0] && strcmp(cur->role, role) != 0) ||
        strcmp(cur->status, st) != 0)
        *store_changed = 1;
    PersonRecord *r = person_ensure(b, nm, role[0] ? role : NULL, st);
    if (!r) {
        if (err) snprintf(err, cap, "person store: cannot add \"%s\"", nm);
        *ok = 0;
    }
}

static int sync_books(PersonBook *b, FaceBook *fb, VoiceBook *vb,
                      int *face_changed, int *voice_changed,
                      int *store_changed, char *err, size_t cap) {
    int ok = 1;
    int nv = voice_book_unique_count(vb);
    for (int i = 0; i < nv && ok; i++) {
        const char *nm = voice_book_unique_name(vb, i);
        sync_one(b, nm, voice_book_role(vb, nm), store_changed, err, cap, &ok);
        if (!ok) break;
        const PersonRecord *r = person_find(b, nm);
        const char *old = voice_book_person(vb, nm);
        if (r && (!old || strcmp(old, r->id) != 0)) {
            if (voice_book_set_person(vb, nm, r->id) == 0) *voice_changed = 1;
        }
    }
    int nf = face_book_unique_count(fb);
    for (int i = 0; i < nf && ok; i++) {
        const char *nm = face_book_unique_name(fb, i);
        const char *role = pick_role(voice_book_role(vb, nm),
                                     face_book_role(fb, nm));
        sync_one(b, nm, role, store_changed, err, cap, &ok);
        if (!ok) break;
        const PersonRecord *r = person_find(b, nm);
        const char *old = face_book_person(fb, nm);
        if (r && (!old || strcmp(old, r->id) != 0)) {
            if (face_book_set_person(fb, nm, r->id) == 0) *face_changed = 1;
        }
    }
    return ok ? 0 : -1;
}

int person_store_sync(char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    PersonBook *b = person_store_load(err, cap);
    if (!b) return -1;
    FaceBook *fb = face_book_load(err, cap);
    if (!fb) { person_store_free(b); return -1; }
    VoiceBook *vb = voice_book_load(err, cap);
    if (!vb) { face_book_free(fb); person_store_free(b); return -1; }
    int face_changed = 0, voice_changed = 0, store_changed = 0;
    if (sync_books(b, fb, vb, &face_changed, &voice_changed, &store_changed,
                   err, cap) != 0) {
        face_book_free(fb); voice_book_free(vb); person_store_free(b);
        return -1;
    }
    if (store_changed && b->n > 0 && person_store_save(b, err, cap) != 0) {
        face_book_free(fb); voice_book_free(vb); person_store_free(b);
        return -1;
    }
    if (face_changed && face_book_save(fb, err, cap) != 0) {
        face_book_free(fb); voice_book_free(vb); person_store_free(b);
        return -1;
    }
    if (voice_changed && voice_book_save(vb, err, cap) != 0) {
        face_book_free(fb); voice_book_free(vb); person_store_free(b);
        return -1;
    }
    int updated = 0;
    char *merr = NULL;
    if (agent_memory_sync_person_ids(b, &updated, &merr) != 0) {
        if (err) snprintf(err, cap, "%s", merr ? merr : "memory sync failed");
        free(merr);
        face_book_free(fb); voice_book_free(vb); person_store_free(b);
        return -1;
    }
    free(merr);
    face_book_free(fb);
    voice_book_free(vb);
    person_store_free(b);
    return 0;
}

int person_store_merge(const char *from_in, const char *to_in, char *err,
                       size_t cap) {
    if (err && cap) err[0] = 0;
    if (!from_in || !to_in || !person_valid_name(from_in) ||
        !person_valid_name(to_in)) {
        if (err) snprintf(err, cap, "person store: merge needs two valid names");
        return -1;
    }
    char from[PERSON_NAME_MAX], to[PERSON_NAME_MAX];
    ptrim(from_in, from);
    ptrim(to_in, to);
    if (name_eq(from, to)) return 0;
    PersonBook *b = person_store_load(err, cap);
    if (!b) return -1;
    FaceBook *fb = face_book_load(err, cap);
    if (!fb) { person_store_free(b); return -1; }
    VoiceBook *vb = voice_book_load(err, cap);
    if (!vb) { face_book_free(fb); person_store_free(b); return -1; }

    int fi = book_find_index(b, from), ti = book_find_index(b, to);
    char target_name[PERSON_NAME_MAX];
    snprintf(target_name, sizeof target_name, "%s", to);
    if (ti >= 0)
        snprintf(target_name, sizeof target_name, "%s", b->v[ti].name);
    char from_canon[PERSON_NAME_MAX];
    snprintf(from_canon, sizeof from_canon, "%s", from);
    if (fi >= 0)
        snprintf(from_canon, sizeof from_canon, "%s", b->v[fi].name);

    const char *role = NULL;
    char role_buf[PERSON_ROLE_MAX] = "";
    if (ti >= 0) role = b->v[ti].role;
    else if (voice_book_role(vb, target_name)) {
        snprintf(role_buf, sizeof role_buf, "%s",
                 voice_book_role(vb, target_name));
        role = role_buf;
    } else if (face_book_role(fb, target_name)) {
        snprintf(role_buf, sizeof role_buf, "%s",
                 face_book_role(fb, target_name));
        role = role_buf;
    } else if (fi >= 0 && strcmp(b->v[fi].role, "guest") != 0) {
        snprintf(role_buf, sizeof role_buf, "%s", b->v[fi].role);
        role = role_buf;
    }
    const char *status = NULL;
    if (ti < 0) {
        if (!guestish(target_name) && (!role || strcmp(role, "guest") != 0))
            status = "confirmed";
    }
    PersonRecord *tr = person_ensure(b, target_name, role, status);
    if (!tr) {
        if (err) snprintf(err, cap, "person store: cannot create \"%s\"",
                          target_name);
        face_book_free(fb); voice_book_free(vb); person_store_free(b);
        return -1;
    }
    char target_id[PERSON_ID_MAX];
    snprintf(target_id, sizeof target_id, "%s", tr->id);
    char source_id[PERSON_ID_MAX] = "";
    char notes_from[PERSON_NOTES_MAX] = "";
    char aliases_from[PERSON_ALIAS_MAX][PERSON_NAME_MAX];
    int nalias_from = 0;
    if (fi >= 0) {
        snprintf(source_id, sizeof source_id, "%s", b->v[fi].id);
        snprintf(notes_from, sizeof notes_from, "%s", b->v[fi].notes);
        for (int i = 0; i < b->v[fi].nalias &&
                        nalias_from < PERSON_ALIAS_MAX; i++)
            snprintf(aliases_from[nalias_from++], PERSON_NAME_MAX, "%s",
                     b->v[fi].aliases[i]);
    }
    if (source_id[0] && strcmp(source_id, target_id) != 0) {
        // Remove the source record before adding its name as an alias so the
        // canonical-name uniqueness invariant holds while saving.
        for (int i = 0; i < b->n; i++) {
            if (strcmp(b->v[i].id, source_id) != 0) continue;
            if (i + 1 < b->n)
                memmove(&b->v[i], &b->v[i + 1],
                        sizeof b->v[0] * (size_t)(b->n - i - 1));
            b->n--;
            break;
        }
    }
    (void)person_add_alias(b, target_id, from_canon, err, cap);
    for (int i = 0; i < nalias_from; i++)
        (void)person_add_alias(b, target_id, aliases_from[i], err, cap);
    ti = book_find_index(b, target_id);
    if (ti >= 0 && notes_from[0] && !b->v[ti].notes[0])
        snprintf(b->v[ti].notes, sizeof b->v[ti].notes, "%s", notes_from);
    if (person_store_save(b, err, cap) != 0) {
        face_book_free(fb); voice_book_free(vb); person_store_free(b);
        return -1;
    }

    // Face book: move prints from -> target, preserve/transfer owner role.
    int face_changed = 0, voice_changed = 0;
    const char *fr = face_book_role(fb, from_canon);
    const char *trf = face_book_role(fb, target_name);
    if (!trf || !*trf) trf = NULL;
    if (fr && strcmp(from_canon, target_name) != 0) {
        char add_role[FACE_ROLE_MAX];
        snprintf(add_role, sizeof add_role, "%s",
                 trf ? trf : (strcmp(fr, "owner") == 0 ? "member" : fr));
        int cn = face_book_count(fb);
        for (int i = 0; i < cn; i++) {
            if (strcmp(face_book_name(fb, i), from_canon) != 0) continue;
            int dim = 0;
            const float *vec = face_book_vec(fb, i, &dim);
            char e2[256] = "";
            if (face_book_add_role(fb, target_name, add_role, vec, dim, e2,
                                   sizeof e2) != 0) {
                if (err) snprintf(err, cap, "person merge: %s", e2);
                face_book_free(fb); voice_book_free(vb); person_store_free(b);
                return -1;
            }
        }
        (void)face_book_forget(fb, from_canon);
        if (!strcmp(fr, "owner") &&
            (!face_book_role(fb, target_name) ||
             strcmp(face_book_role(fb, target_name), "owner") != 0))
            (void)face_book_set_role(fb, target_name, "owner", NULL, 0);
        face_changed = 1;
    }
    if (face_book_role(fb, target_name) &&
        (strcmp(face_book_person(fb, target_name), target_id) != 0)) {
        if (face_book_set_person(fb, target_name, target_id) == 0)
            face_changed = 1;
    }
    if (face_changed && face_book_save(fb, err, cap) != 0) {
        face_book_free(fb); voice_book_free(vb); person_store_free(b);
        return -1;
    }

    // Voice book.
    const char *vr = voice_book_role(vb, from_canon);
    const char *trv = voice_book_role(vb, target_name);
    if (vr && strcmp(from_canon, target_name) != 0) {
        char add_role[VP_ROLE_MAX];
        snprintf(add_role, sizeof add_role, "%s",
                 trv ? trv : (strcmp(vr, "owner") == 0 ? "member" : vr));
        int cn = voice_book_count(vb);
        for (int i = 0; i < cn; i++) {
            if (strcmp(voice_book_name(vb, i), from_canon) != 0) continue;
            int dim = 0;
            const float *vec = voice_book_vec(vb, i, &dim);
            char e2[256] = "";
            if (voice_book_add_role(vb, target_name, add_role, vec, dim, e2,
                                    sizeof e2) != 0) {
                if (err) snprintf(err, cap, "person merge: %s", e2);
                face_book_free(fb); voice_book_free(vb); person_store_free(b);
                return -1;
            }
        }
        (void)voice_book_forget(vb, from_canon);
        if (!strcmp(vr, "owner") &&
            (!voice_book_role(vb, target_name) ||
             strcmp(voice_book_role(vb, target_name), "owner") != 0))
            (void)voice_book_set_role(vb, target_name, "owner", NULL, 0);
        voice_changed = 1;
    }
    if (voice_book_role(vb, target_name) &&
        (strcmp(voice_book_person(vb, target_name), target_id) != 0)) {
        if (voice_book_set_person(vb, target_name, target_id) == 0)
            voice_changed = 1;
    }
    if (voice_changed && voice_book_save(vb, err, cap) != 0) {
        face_book_free(fb); voice_book_free(vb); person_store_free(b);
        return -1;
    }

    int moved = 0;
    char *merr = NULL;
    (void)agent_memory_rename_speaker(from_canon, target_name, &moved, &merr);
    free(merr);
    person_presence_scrub(from_canon);
    face_book_free(fb);
    voice_book_free(vb);
    person_store_free(b);
    return 0;
}

int person_store_forget(const char *name_or_id, int *removed_out, char *err,
                        size_t cap) {
    if (err && cap) err[0] = 0;
    if (removed_out) *removed_out = 0;
    if (!name_or_id || !*name_or_id) {
        if (err) snprintf(err, cap, "person forget needs a name or id");
        return -1;
    }
    char names[PERSON_ALIAS_MAX + 3][PERSON_NAME_MAX];
    int nn = 0;
    char input[PERSON_NAME_MAX];
    ptrim(name_or_id, input);
    if (input[0]) snprintf(names[nn++], PERSON_NAME_MAX, "%s", input);
    PersonBook *b = person_store_load(err, cap);
    if (!b) return -1;
    int idx = book_find_index(b, name_or_id);
    int person_removed = 0;
    if (idx >= 0) {
        PersonRecord rec = b->v[idx];
        int present = 0;
        for (int i = 0; i < nn; i++)
            if (name_eq(names[i], rec.name)) present = 1;
        if (!present && nn < (int)(sizeof names / sizeof names[0]))
            snprintf(names[nn++], PERSON_NAME_MAX, "%s", rec.name);
        for (int a = 0; a < rec.nalias &&
                        nn < (int)(sizeof names / sizeof names[0]); a++) {
            present = 0;
            for (int i = 0; i < nn; i++)
                if (name_eq(names[i], rec.aliases[a])) present = 1;
            if (!present)
                snprintf(names[nn++], PERSON_NAME_MAX, "%s", rec.aliases[a]);
        }
        if (idx + 1 < b->n)
            memmove(&b->v[idx], &b->v[idx + 1],
                    sizeof b->v[0] * (size_t)(b->n - idx - 1));
        b->n--;
        person_removed = 1;
        if (person_store_save(b, err, cap) != 0) {
            person_store_free(b);
            return -1;
        }
    }
    person_store_free(b);
    int removed = person_removed;

    FaceBook *fb = face_book_load(err, cap);
    if (!fb) return -1;
    int fc = 0;
    for (int i = 0; i < nn; i++) fc += face_book_forget(fb, names[i]);
    if (fc > 0 && face_book_save(fb, err, cap) != 0) {
        face_book_free(fb);
        return -1;
    }
    face_book_free(fb);
    removed += fc ? 1 : 0;

    VoiceBook *vb = voice_book_load(err, cap);
    if (!vb) return -1;
    int vc = 0;
    for (int i = 0; i < nn; i++) vc += voice_book_forget(vb, names[i]);
    if (vc > 0 && voice_book_save(vb, err, cap) != 0) {
        voice_book_free(vb);
        return -1;
    }
    voice_book_free(vb);
    removed += vc ? 1 : 0;

    for (int i = 0; i < nn; i++) {
        char *out = NULL, *merr = NULL;
        if (agent_memory_forget_speaker(NULL, NULL, names[i], 1, &out, &merr) != 0) {
            if (err) snprintf(err, cap, "%s", merr ? merr : "memory forget failed");
            free(out); free(merr);
            return -1;
        }
        free(out); free(merr);
        person_presence_scrub(names[i]);
    }
    if (removed_out) *removed_out = removed;
    return 0;
}
