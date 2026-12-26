// agent_edit.c — safe text edits, undo snapshots and edit/audit journals.
//
// edit_file works on an existing text file, either replacing exact old/new
// text (one occurrence by default) or applying a standard unified diff with
// one or more hunks. Before writing, the previous bytes are saved under
// $KEPLER_EDIT_DIR (default $XDG_STATE_HOME/kepler/edit) together with a
// JSONL change record; undo_edit verifies the current file still matches the
// recorded after-image and restores the snapshot. Successful file writes and
// side-effect tool calls are appended to the change/audit JSONL logs.
#include "agent_tools.h"
#include "agent_tools_internal.h"
#include "kl_json.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define EDIT_MAX_BYTES   (1024 * 1024)
#define EDIT_MAX_PATCH   (1024 * 1024)
#define EDIT_MAX_LOG     (4 * 1024 * 1024)
#define EDIT_LOG_DEFAULT 20
#define EDIT_LOG_MAX     200

typedef struct {
    const char *p;
    size_t n;
    int nl;
} EditLine;

#define EDIT_PATH_MAX 4096

typedef struct {
    long long id, ts, target, before, after;
    int undoable;
    char op[16];
    char tool[64];
    char path[EDIT_PATH_MAX];
    char before_hash[32];
    char after_hash[32];
    char detail[256];
} ChangeRec;

static int edit_has_image_ext(const char *p) {
    const char *dot = strrchr(p, '.');
    if (!dot) return 0;
    return !strcasecmp(dot, ".png") || !strcasecmp(dot, ".jpg") ||
           !strcasecmp(dot, ".jpeg") || !strcasecmp(dot, ".webp") ||
           !strcasecmp(dot, ".bmp") || !strcasecmp(dot, ".gif");
}

static unsigned long long edit_hash(const void *data, size_t n) {
    const unsigned char *p = data;
    unsigned long long h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static char *edit_dir_dup(void) {
    const char *env = getenv("KEPLER_EDIT_DIR");
    if (env && *env) {
        size_t n = strlen(env);
        while (n > 1 && (env[n - 1] == '/' || env[n - 1] == '\\')) n--;
        return kl_asprintf("%.*s", (int)n, env);
    }
    char dir[PATH_MAX];
    if (kl_platform_app_dir(KLLM_APPDIR_STATE, "kepler", dir,
                            sizeof dir) != 0)
        return NULL;
    return kl_asprintf("%s/edit", dir);
}

static char *edit_join(const char *dir, const char *name) {
    return kl_asprintf("%s/%s", dir, name);
}

static int edit_mkdir(const char *dir, char *err, size_t cap) {
    char e[256] = "";
    if (kl_dir_create_p(dir, 0700, e, sizeof e) == 0) return 0;
    if (err && cap)
        snprintf(err, cap, "%s", e[0] ? e : "cannot create edit state directory");
    return -1;
}

static int edit_lock(const char *dir, void **lock, char *err, size_t cap) {
    char *lp = edit_join(dir, "edit.lock");
    if (!lp) {
        if (err && cap) snprintf(err, cap, "out of memory");
        return -1;
    }
    char e[256] = "";
    *lock = kl_file_lock(lp, 1, 0, e, sizeof e);
    free(lp);
    if (!*lock) {
        if (err && cap)
            snprintf(err, cap, "%s", e[0] ? e : "cannot lock edit state");
        return -1;
    }
    return 0;
}

static int edit_append_line(const char *dir, const char *name,
                            const char *line, char *err, size_t cap) {
    char *path = edit_join(dir, name);
    if (!path) {
        if (err && cap) snprintf(err, cap, "out of memory");
        return -1;
    }
    char e[256] = "";
    FILE *f = kl_file_open_append(path, 0600, 1, e, sizeof e);
    free(path);
    if (!f) {
        if (err && cap)
            snprintf(err, cap, "%s", e[0] ? e : "cannot open edit journal");
        return -1;
    }
    size_t n = strlen(line);
    int bad = n && fwrite(line, 1, n, f) != n;
    if (!bad && fputc('\n', f) == EOF) bad = 1;
    if (!bad && fflush(f) != 0) bad = 1;
    if (ferror(f)) bad = 1;
    if (fclose(f) != 0) bad = 1;
    if (bad) {
        if (err && cap) snprintf(err, cap, "cannot append edit journal");
        return -1;
    }
    return 0;
}

// ---- line/patch helpers ----------------------------------------------------

static int split_lines(const char *s, size_t len, EditLine **out, int *nout) {
    int cap = 16, n = 0;
    EditLine *v = malloc((size_t)cap * sizeof *v);
    if (!v) return -1;
    size_t pos = 0;
    while (pos < len) {
        size_t start = pos;
        while (pos < len && s[pos] != '\n') pos++;
        size_t end = pos;
        int nl = 0;
        if (pos < len) {
            pos++;
            nl = 1;
        }
        size_t l = end - start;
        if (nl && l > 0 && s[start + l - 1] == '\r') l--;
        if (n == cap) {
            int nc = cap * 2;
            EditLine *nv = realloc(v, (size_t)nc * sizeof *nv);
            if (!nv) {
                free(v);
                return -1;
            }
            v = nv;
            cap = nc;
        }
        v[n].p = s + start;
        v[n].n = l;
        v[n].nl = nl;
        n++;
    }
    *out = v;
    *nout = n;
    return 0;
}

static int line_eq(EditLine a, EditLine b) {
    return a.n == b.n && (a.n == 0 || memcmp(a.p, b.p, a.n) == 0);
}

static size_t find_bytes(const char *hay, size_t hn, const char *nd, size_t nn) {
    if (nn == 0) return 0;
    if (hn < nn) return (size_t)-1;
    for (size_t i = 0; i + nn <= hn; i++)
        if (hay[i] == nd[0] && !memcmp(hay + i, nd, nn)) return i;
    return (size_t)-1;
}

static int read_dec(const char *line, size_t n, size_t *i, long *out) {
    size_t start = *i;
    long v = 0;
    while (*i < n && isdigit((unsigned char)line[*i])) {
        if (v > 100000000L) return -1;
        v = v * 10 + (line[*i] - '0');
        (*i)++;
    }
    if (*i == start) return -1;
    *out = v;
    return 0;
}

static int parse_hunk_header(EditLine l, long *os, long *oc,
                             long *ns, long *nc) {
    size_t i = 0;
    if (l.n < 6 || l.p[0] != '@' || l.p[1] != '@' || l.p[2] != ' ')
        return -1;
    i = 3;
    if (i >= l.n || l.p[i] != '-') return -1;
    i++;
    if (read_dec(l.p, l.n, &i, os)) return -1;
    *oc = 1;
    if (i < l.n && l.p[i] == ',') {
        i++;
        if (read_dec(l.p, l.n, &i, oc)) return -1;
    }
    if (i >= l.n || l.p[i] != ' ') return -1;
    i++;
    if (i >= l.n || l.p[i] != '+') return -1;
    i++;
    if (read_dec(l.p, l.n, &i, ns)) return -1;
    *nc = 1;
    if (i < l.n && l.p[i] == ',') {
        i++;
        if (read_dec(l.p, l.n, &i, nc)) return -1;
    }
    while (i < l.n && l.p[i] == ' ') i++;
    if (i + 1 >= l.n || l.p[i] != '@' || l.p[i + 1] != '@') return -1;
    return 0;
}

static int apply_exact(const char *src, size_t srclen,
                       const char *old, size_t oldlen,
                       const char *neu, size_t neulen, int all,
                       char **out, size_t *outlen, int *replaced,
                       char **err) {
    *out = NULL;
    *outlen = 0;
    *replaced = 0;
    if (oldlen == 0) {
        *err = strdup("old text must not be empty");
        return -1;
    }
    if (oldlen == neulen && !memcmp(old, neu, oldlen)) {
        *err = strdup("replacement is identical; nothing to change");
        return -1;
    }
    size_t count = 0, pos = 0;
    while (pos + oldlen <= srclen) {
        size_t hit = find_bytes(src + pos, srclen - pos, old, oldlen);
        if (hit == (size_t)-1) break;
        count++;
        pos += hit + oldlen;
    }
    if (count == 0) {
        *err = strdup("old text was not found in the file");
        return -1;
    }
    if (count > 1 && !all) {
        *err = kl_asprintf("old text occurs %llu times; include more context "
                           "or set replace_all=true", (unsigned long long)count);
        return -1;
    }
    KlBuf b = {0};
    if (kl_buf_add(&b, "", 0)) {
        *err = strdup("out of memory");
        return -1;
    }
    pos = 0;
    for (;;) {
        size_t hit = find_bytes(src + pos, srclen - pos, old, oldlen);
        if (hit == (size_t)-1) break;
        if (kl_buf_add(&b, src + pos, hit) ||
            kl_buf_add(&b, neu, neulen)) {
            kl_buf_free(&b);
            *err = strdup("out of memory");
            return -1;
        }
        pos += hit + oldlen;
    }
    if (kl_buf_add(&b, src + pos, srclen - pos)) {
        kl_buf_free(&b);
        *err = strdup("out of memory");
        return -1;
    }
    *out = b.p;
    *outlen = b.n;
    *replaced = (int)count;
    return 0;
}

static int apply_patch(const char *src, size_t srclen,
                       const char *patch, size_t patchlen,
                       char **out, size_t *outlen, int *nhunks,
                       char **err) {
    *out = NULL;
    *outlen = 0;
    *nhunks = 0;
    EditLine *slines = NULL, *plines = NULL;
    int sn = 0, pn = 0;
    if (split_lines(src, srclen, &slines, &sn) ||
        split_lines(patch, patchlen, &plines, &pn)) {
        free(slines);
        free(plines);
        *err = strdup("out of memory");
        return -1;
    }
    size_t maxout = (size_t)sn + (size_t)pn + 1;
    EditLine *outv = malloc(maxout * sizeof *outv);
    if (!outv) {
        free(slines);
        free(plines);
        *err = strdup("out of memory");
        return -1;
    }
    int outn = 0, cursor = 0, hunks = 0, i = 0;
    int rc = -1;
    while (i < pn) {
        EditLine l = plines[i];
        int header = l.n >= 3 && (!memcmp(l.p, "---", 3) ||
                                  !memcmp(l.p, "+++", 3));
        int githead = l.n >= 10 && !memcmp(l.p, "diff --git", 10);
        if (!header && !githead && l.n >= 6 && !memcmp(l.p, "index ", 6))
            header = 1;
        if (header || githead) {
            if (hunks > 0) {
                *err = strdup("patch edits more than one file; call edit_file "
                              "once per path");
                goto done;
            }
            i++;
            continue;
        }
        if (l.n == 0) {
            i++;
            continue;
        }
        if (!(l.n >= 2 && l.p[0] == '@' && l.p[1] == '@')) {
            if (hunks == 0) {
                *err = kl_asprintf("patch line %d is not a unified diff hunk "
                                   "header (expected @@ -old +new @@)",
                                   i + 1);
            } else {
                *err = kl_asprintf("unexpected patch line %d outside a hunk",
                                   i + 1);
            }
            goto done;
        }
        long os = 0, oc = 0, ns = 0, nc = 0;
        if (parse_hunk_header(l, &os, &oc, &ns, &nc) || oc < 0 || nc < 0 ||
            os < 0 || ns < 0) {
            *err = kl_asprintf("malformed hunk header at patch line %d",
                               i + 1);
            goto done;
        }
        long pos = oc == 0 ? os : os - 1;
        if (pos < 0 || pos > sn || pos < cursor) {
            *err = kl_asprintf("hunk at patch line %d is out of range or "
                               "overlaps an earlier hunk", i + 1);
            goto done;
        }
        while (cursor < pos) outv[outn++] = slines[cursor++];
        long old_used = 0, new_used = 0;
        int last_kind = -1, last_out = -1;
        int hunk_line = i + 1;
        i++;
        while (i < pn && (old_used < oc || new_used < nc)) {
            EditLine b = plines[i];
            if (b.n > 0 && b.p[0] == '\\') {
                if ((last_kind == 0 || last_kind == 2) && last_out >= 0)
                    outv[last_out].nl = 0;
                i++;
                continue;
            }
            if (b.n == 0) {
                b.p = "";
                b.n = 0;
            }
            char tag = b.n ? b.p[0] : ' ';
            if (tag != ' ' && tag != '-' && tag != '+') {
                *err = kl_asprintf("invalid line in hunk at patch line %d "
                                   "(must start with space, '-' or '+')",
                                   i + 1);
                goto done;
            }
            EditLine body;
            body.p = b.n ? b.p + 1 : b.p;
            body.n = b.n ? b.n - 1 : 0;
            body.nl = 1;
            if (tag == ' ') {
                if (old_used >= oc || new_used >= nc) {
                    *err = kl_asprintf("hunk at patch line %d has too many "
                                       "context lines", hunk_line);
                    goto done;
                }
                if (cursor >= sn || !line_eq(slines[cursor], body)) {
                    *err = kl_asprintf("hunk at patch line %d does not match "
                                       "source line %ld", hunk_line,
                                       (long)cursor + 1);
                    goto done;
                }
                outv[outn] = slines[cursor];
                last_out = outn++;
                last_kind = 0;
                cursor++;
                old_used++;
                new_used++;
            } else if (tag == '-') {
                if (old_used >= oc) {
                    *err = kl_asprintf("hunk at patch line %d removes too "
                                       "many lines", hunk_line);
                    goto done;
                }
                if (cursor >= sn || !line_eq(slines[cursor], body)) {
                    *err = kl_asprintf("hunk at patch line %d does not match "
                                       "source line %ld for removal",
                                       hunk_line, (long)cursor + 1);
                    goto done;
                }
                cursor++;
                old_used++;
                last_kind = 1;
                last_out = -1;
            } else {
                if (new_used >= nc) {
                    *err = kl_asprintf("hunk at patch line %d adds too many "
                                       "lines", hunk_line);
                    goto done;
                }
                outv[outn].p = body.p;
                outv[outn].n = body.n;
                outv[outn].nl = 1;
                last_out = outn++;
                last_kind = 2;
                new_used++;
            }
            i++;
        }
        while (i < pn && plines[i].n > 0 && plines[i].p[0] == '\\') {
            if ((last_kind == 0 || last_kind == 2) && last_out >= 0)
                outv[last_out].nl = 0;
            i++;
        }
        if (old_used != oc || new_used != nc) {
            *err = kl_asprintf("hunk at patch line %d ended early "
                               "(expected -%ld +%ld, got -%ld +%ld)",
                               hunk_line, oc, nc, old_used, new_used);
            goto done;
        }
        hunks++;
    }
    if (hunks == 0) {
        *err = strdup("patch has no @@ hunks; use old/new for a simple edit");
        goto done;
    }
    while (cursor < sn) outv[outn++] = slines[cursor++];
    const char *eol = "\n";
    size_t eollen = 1;
    const char *first_nl = memchr(src, '\n', srclen);
    if (first_nl && first_nl > src && first_nl[-1] == '\r') {
        eol = "\r\n";
        eollen = 2;
    }
    KlBuf b = {0};
    if (kl_buf_add(&b, "", 0)) {
        *err = strdup("out of memory");
        goto done;
    }
    for (int k = 0; k < outn; k++) {
        if (kl_buf_add(&b, outv[k].p, outv[k].n) ||
            (outv[k].nl && kl_buf_add(&b, eol, eollen))) {
            kl_buf_free(&b);
            *err = strdup("out of memory");
            goto done;
        }
    }
    if (b.n == srclen && (b.n == 0 || !memcmp(b.p, src, b.n))) {
        kl_buf_free(&b);
        *err = strdup("patch makes no changes to the file");
        goto done;
    }
    *out = b.p;
    *outlen = b.n;
    *nhunks = hunks;
    rc = 0;
done:
    free(slines);
    free(plines);
    free(outv);
    return rc;
}

// ---- journal storage -------------------------------------------------------

static int parse_dec_ll(const char *s, size_t n, long long *out) {
    size_t i = 0;
    while (i < n && isspace((unsigned char)s[i])) i++;
    int digits = 0;
    long long v = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        if (v > (LLONG_MAX - 9) / 10) return -1;
        v = v * 10 + (s[i] - '0');
        i++;
        digits++;
    }
    if (!digits) return -1;
    while (i < n && isspace((unsigned char)s[i])) i++;
    if (i != n) return -1;
    *out = v;
    return 0;
}

static int next_id_read(const char *dir, long long *out, char *err, size_t cap) {
    char *p = edit_join(dir, "next.id");
    if (!p) {
        if (err && cap) snprintf(err, cap, "out of memory");
        return -1;
    }
    char *data = NULL;
    size_t len = 0;
    char e[256] = "";
    int rc = kl_file_read_all(p, 64, 0, &data, &len, e, sizeof e);
    free(p);
    if (rc == -2) {
        *out = 1;
        return 0;
    }
    if (rc != 0) {
        if (err && cap)
            snprintf(err, cap, "read next id: %s", e[0] ? e : "I/O error");
        return -1;
    }
    long long v = 0;
    int prc = parse_dec_ll(data, len, &v);
    free(data);
    if (prc || v <= 0) {
        if (err && cap) snprintf(err, cap, "edit id counter is corrupt");
        return -1;
    }
    *out = v;
    return 0;
}

static int allocate_id(const char *dir, long long *out, char *err, size_t cap) {
    long long next = 0;
    if (next_id_read(dir, &next, err, cap)) return -1;
    if (next == LLONG_MAX) {
        if (err && cap) snprintf(err, cap, "edit id counter overflow");
        return -1;
    }
    char *p = edit_join(dir, "next.id");
    if (!p) {
        if (err && cap) snprintf(err, cap, "out of memory");
        return -1;
    }
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%lld\n", next + 1);
    int rc = kl_write_file_atomic_bytes(p, tmp, strlen(tmp), 0600, err, cap);
    free(p);
    if (rc != 0) return -1;
    *out = next;
    return 0;
}

static int buf_json_quote(KlBuf *b, const char *s) {
    return kl_json_quote(b, s ? s : "");
}

static int append_edit_record(const char *dir, long long id, const char *tool,
                              const char *path, size_t before, size_t after,
                              unsigned long long bhash, unsigned long long ahash,
                              const char *detail, char *err, size_t cap) {
    KlBuf b = {0};
    int rc = -1;
    char bh[32], ah[32];
    snprintf(bh, sizeof bh, "%016llx", bhash);
    snprintf(ah, sizeof ah, "%016llx", ahash);
    if (kl_buf_s(&b, "{\"id\":") ||
        kl_buf_addf(&b, "%lld", id) ||
        kl_buf_addf(&b, ",\"ts\":%lld,\"op\":\"edit\",\"tool\":", (long long)time(NULL)) ||
        buf_json_quote(&b, tool) ||
        kl_buf_s(&b, ",\"path\":") || buf_json_quote(&b, path) ||
        kl_buf_addf(&b, ",\"before\":%llu,\"after\":%llu,\"before_hash\":\"%s\",\"after_hash\":\"%s\",\"undoable\":true,\"detail\":",
                    (unsigned long long)before, (unsigned long long)after,
                    bh, ah) ||
        buf_json_quote(&b, detail ? detail : "") ||
        kl_buf_s(&b, "}"))
        goto done;
    rc = edit_append_line(dir, "changes.jsonl", b.p, err, cap);
done:
    if (rc && err && cap && !err[0]) snprintf(err, cap, "out of memory");
    kl_buf_free(&b);
    return rc;
}

static int append_undo_record(const char *dir, long long id, long long target,
                              const char *path, size_t before, size_t after,
                              unsigned long long bhash,
                              unsigned long long ahash, char *err, size_t cap) {
    KlBuf b = {0};
    int rc = -1;
    if (kl_buf_s(&b, "{\"id\":") ||
        kl_buf_addf(&b, "%lld", id) ||
        kl_buf_addf(&b, ",\"ts\":%lld,\"op\":\"undo\",\"tool\":\"undo_edit\",\"target\":%lld,\"path\":",
                    (long long)time(NULL), target) ||
        buf_json_quote(&b, path) ||
        kl_buf_addf(&b, ",\"before\":%llu,\"after\":%llu,\"before_hash\":\"%016llx\",\"after_hash\":\"%016llx\",\"undoable\":false}",
                    (unsigned long long)before, (unsigned long long)after,
                    bhash, ahash))
        goto done;
    rc = edit_append_line(dir, "changes.jsonl", b.p, err, cap);
done:
    if (rc && err && cap && !err[0]) snprintf(err, cap, "out of memory");
    kl_buf_free(&b);
    return rc;
}

static int json_get_ll(const KlJsonCur *obj, const char *key, long long *out) {
    KlJsonCur v;
    if (!kl_json_member(*obj, key, &v)) return -1;
    long long x = kl_json_ll(v);
    if (x < 0) return -1;
    *out = x;
    return 0;
}

static int json_get_str(const KlJsonCur *obj, const char *key, char *out,
                        size_t cap) {
    KlJsonCur v;
    if (!kl_json_member(*obj, key, &v)) return -1;
    char *s = kl_json_str(&v);
    if (!s) return -1;
    int rc = strlen(s) < cap ? 0 : -1;
    if (rc == 0) snprintf(out, cap, "%s", s);
    free(s);
    return rc;
}

static int parse_change_line(const char *line, size_t len, ChangeRec *r) {
    memset(r, 0, sizeof *r);
    KlJsonCur root = { line, line + len };
    kl_json_ws(&root);
    if (root.p >= root.e || *root.p != '{') return -1;
    if (json_get_ll(&root, "id", &r->id) || json_get_ll(&root, "ts", &r->ts) ||
        json_get_str(&root, "op", r->op, sizeof r->op) ||
        json_get_str(&root, "path", r->path, sizeof r->path))
        return -1;
    if (json_get_str(&root, "tool", r->tool, sizeof r->tool))
        snprintf(r->tool, sizeof r->tool, "%s", r->op);
    (void)json_get_ll(&root, "before", &r->before);
    (void)json_get_ll(&root, "after", &r->after);
    (void)json_get_ll(&root, "target", &r->target);
    (void)json_get_str(&root, "before_hash", r->before_hash,
                       sizeof r->before_hash);
    (void)json_get_str(&root, "after_hash", r->after_hash,
                       sizeof r->after_hash);
    (void)json_get_str(&root, "detail", r->detail, sizeof r->detail);
    KlJsonCur v;
    if (kl_json_member(root, "undoable", &v)) r->undoable = kl_json_bool(v);
    return 0;
}

static int json_get_bool(const KlJsonCur *obj, const char *key, int *out) {
    KlJsonCur v;
    if (!kl_json_member(*obj, key, &v)) return -1;
    *out = kl_json_bool(v);
    return 0;
}

static void format_time_utc(long long ts, char *out, size_t cap) {
    time_t t = (time_t)ts;
    struct tm tm;
    if (kl_time_utc(t, &tm) == 0 &&
        strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", &tm) > 0)
        return;
    snprintf(out, cap, "ts:%lld", ts);
}

typedef struct {
    const char *p;
    size_t n;
} RawLine;

static RawLine *split_raw_lines(const char *buf, size_t len, int *nout) {
    int cap = 32, n = 0;
    RawLine *v = malloc((size_t)cap * sizeof *v);
    if (!v) return NULL;
    size_t pos = 0;
    while (pos < len) {
        size_t start = pos;
        while (pos < len && buf[pos] != '\n') pos++;
        size_t end = pos;
        if (pos < len) pos++;
        if (end > start && buf[end - 1] == '\r') end--;
        if (n == cap) {
            int nc = cap * 2;
            RawLine *nv = realloc(v, (size_t)nc * sizeof *nv);
            if (!nv) {
                free(v);
                return NULL;
            }
            v = nv;
            cap = nc;
        }
        if (end > start) {
            v[n].p = buf + start;
            v[n].n = end - start;
            n++;
        }
    }
    *nout = n;
    return v;
}

static int read_journal(const char *dir, const char *name, char **buf,
                        size_t *len, int *missing) {
    char *path = edit_join(dir, name);
    if (!path) return -1;
    char e[256] = "";
    int rc = kl_file_read_all(path, EDIT_MAX_LOG, 0, buf, len, e, sizeof e);
    free(path);
    if (rc == -2) {
        *missing = 1;
        *buf = NULL;
        *len = 0;
        return 0;
    }
    if (rc != 0) return -1;
    *missing = 0;
    return 0;
}

// Reject edits/undo on paths that changed type or gained a symlink.
static int read_existing_text(const char *path, char **buf, size_t *len,
                              char **err) {
    *buf = NULL;
    *len = 0;
    KlFileInfo st;
    if (kl_file_info(path, &st) != 0) {
        int e = errno;
        *err = kl_asprintf("cannot stat %s: %s", path, strerror(e));
        return -1;
    }
    if (!st.regular) {
        *err = kl_asprintf("%s is not a regular file", path);
        return -1;
    }
    if (!st.regular_nofollow) {
        *err = kl_asprintf("refusing to edit symlink %s", path);
        return -1;
    }
    char e[256] = "";
    int rc = kl_file_read_all(path, EDIT_MAX_BYTES, 1, buf, len, e, sizeof e);
    if (rc != 0) {
        *err = kl_asprintf("cannot read %s: %s", path,
                           e[0] ? e : "file is missing or too large");
        return -1;
    }
    if (memchr(*buf, 0, *len)) {
        free(*buf);
        *buf = NULL;
        *len = 0;
        *err = kl_asprintf("%s looks like a binary file (NUL byte)", path);
        return -1;
    }
    return 0;
}

static int edit_commit(const char *path, const char *src, size_t srclen,
                       const char *dst, size_t dstlen, int mode,
                       const char *detail, char **out) {
    char *dir = edit_dir_dup();
    if (!dir) {
        *out = strdup("ERROR: cannot locate edit state directory "
                      "(set HOME, XDG_STATE_HOME or KEPLER_EDIT_DIR).");
        return -1;
    }
    char *backups = edit_join(dir, "backups");
    char derr[256] = "";
    void *lock = NULL;
    char *bpath = NULL;
    int rc = -1, wrote_target = 0;
    if (!backups || edit_mkdir(dir, derr, sizeof derr) != 0 ||
        edit_mkdir(backups, derr, sizeof derr) != 0) {
        *out = kl_asprintf("ERROR: cannot prepare edit journal: %s",
                           derr[0] ? derr : "out of memory");
        goto done_unlocked;
    }
    if (edit_lock(dir, &lock, derr, sizeof derr) != 0) {
        *out = kl_asprintf("ERROR: cannot lock edit journal: %s", derr);
        goto done_unlocked;
    }
    long long id = 0;
    if (allocate_id(dir, &id, derr, sizeof derr) != 0) {
        *out = kl_asprintf("ERROR: cannot allocate edit change id: %s", derr);
        goto done;
    }
    bpath = kl_asprintf("%s/%lld.bin", backups, id);
    if (!bpath || kl_write_file_atomic_bytes(bpath, src, srclen, 0600,
                                             derr, sizeof derr) != 0) {
        *out = kl_asprintf("ERROR: cannot save undo snapshot: %s",
                           derr[0] ? derr : "out of memory");
        goto done;
    }
    int wmode = mode > 0 ? mode : 0644;
    if (kl_write_file_atomic_bytes(path, dst, dstlen, wmode,
                                   derr, sizeof derr) != 0) {
        char re[128] = "";
        kl_file_remove(bpath, re, sizeof re);
        *out = kl_asprintf("ERROR: cannot write %s: %s", path, derr);
        goto done;
    }
    wrote_target = 1;
    if (append_edit_record(dir, id, "edit_file", path, srclen, dstlen,
                           edit_hash(src, srclen), edit_hash(dst, dstlen),
                           detail, derr, sizeof derr) != 0) {
        char rerr[256] = "";
        int rb = kl_write_file_atomic_bytes(path, src, srclen, wmode,
                                            rerr, sizeof rerr);
        char re[128] = "";
        if (rb == 0) {
            kl_file_remove(bpath, re, sizeof re);
            *out = kl_asprintf("ERROR: could not record edit change: %s "
                               "(original file restored)", derr);
        } else {
            *out = kl_asprintf("ERROR: could not record edit change: %s; "
                               "rollback failed: %s (backup at %s)",
                               derr, rerr[0] ? rerr : "write failed", bpath);
        }
        goto done;
    }
    *out = kl_asprintf("edited %s: %s (%llu -> %llu bytes, change #%lld)",
                       path, detail, (unsigned long long)srclen,
                       (unsigned long long)dstlen, id);
    rc = 0;
done:
    if (lock) kl_file_unlock(lock);
    (void)wrote_target;
done_unlocked:
    free(bpath);
    free(backups);
    free(dir);
    return rc;
}

// ---- public tools ----------------------------------------------------------

int agent_edit_file(const char *args, char **out) {
    if (!out) return -1;
    *out = NULL;
    char raw[PATH_MAX], path[PATH_MAX];
    if (agent_arg_str(args, "path", raw, sizeof raw) != 0 || !raw[0]) {
        *out = strdup("ERROR: edit_file needs a non-empty \"path\".");
        return -1;
    }
    if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
        *out = kl_asprintf("ERROR: path too long: %s", raw);
        return -1;
    }
    KlFileInfo st;
    if (kl_file_info(path, &st) == 0 && st.regular &&
        edit_has_image_ext(path)) {
        *out = kl_asprintf("ERROR: refusing to edit image %s; use a text file "
                           "or a new path.", path);
        return -1;
    }
    char *src = NULL, *err = NULL;
    size_t srclen = 0;
    if (read_existing_text(path, &src, &srclen, &err) != 0) {
        *out = kl_asprintf("ERROR: %s", err ? err : "cannot read file");
        free(err);
        return -1;
    }
    char *patch = agent_arg_dup(args, "patch");
    char *old = agent_arg_dup(args, "old");
    char *neu = agent_arg_dup(args, "new");
    char *rep = agent_arg_dup(args, "replace_all");
    int replace_all = 0;
    if (rep) {
        if (!strcasecmp(rep, "true") || !strcmp(rep, "1") ||
            !strcasecmp(rep, "yes") || !strcasecmp(rep, "on"))
            replace_all = 1;
        else if (strcasecmp(rep, "false") && strcmp(rep, "0") &&
                 strcasecmp(rep, "no") && strcasecmp(rep, "off")) {
            *out = kl_asprintf("ERROR: \"replace_all\" must be true or false.");
            goto done;
        }
    }
    if (patch && (old || neu)) {
        *out = strdup("ERROR: use either \"patch\" or \"old\"/\"new\", not both.");
        goto done;
    }
    if (patch && replace_all) {
        *out = strdup("ERROR: \"replace_all\" only applies to old/new edits.");
        goto done;
    }
    if (!patch && (old || neu)) {
        if (!old || !neu) {
            *out = strdup("ERROR: old/new edits need both \"old\" and \"new\".");
            goto done;
        }
    } else if (!patch) {
        *out = strdup("ERROR: edit_file needs \"old\"/\"new\" or a unified \"patch\".");
        goto done;
    }
    char *dst = NULL, *detail = NULL;
    size_t dstlen = 0;
    if (patch) {
        size_t plen = strlen(patch);
        if (plen > EDIT_MAX_PATCH) {
            *out = kl_asprintf("ERROR: patch is too large (%zu bytes, limit %d).",
                               plen, EDIT_MAX_PATCH);
            goto done;
        }
        int hunks = 0;
        if (apply_patch(src, srclen, patch, plen, &dst, &dstlen, &hunks,
                        &err) != 0) {
            *out = kl_asprintf("ERROR: %s", err ? err : "patch failed");
            free(err);
            goto done;
        }
        detail = kl_asprintf("%d patch hunk%s", hunks, hunks == 1 ? "" : "s");
    } else {
        int replaced = 0;
        if (apply_exact(src, srclen, old, strlen(old), neu, strlen(neu),
                        replace_all, &dst, &dstlen, &replaced, &err) != 0) {
            *out = kl_asprintf("ERROR: %s", err ? err : "replacement failed");
            free(err);
            goto done;
        }
        detail = kl_asprintf("replaced %d occurrence%s", replaced,
                             replaced == 1 ? "" : "s");
    }
    if (dstlen > EDIT_MAX_BYTES) {
        *out = kl_asprintf("ERROR: edit result is too large (%zu bytes, limit %d).",
                           dstlen, EDIT_MAX_BYTES);
        free(dst);
        goto done;
    }
    int mode = 0644;
    if (kl_file_mode(path, &mode) != 0 || mode <= 0) mode = 0644;
    int rc = edit_commit(path, src, srclen, dst, dstlen, mode, detail, out);
    free(dst);
    free(detail);
    free(src);
    free(patch);
    free(old);
    free(neu);
    free(rep);
    return rc;
done:
    free(src);
    free(patch);
    free(old);
    free(neu);
    free(rep);
    return -1;
}

static char *trailing_ll_dup(const char *args, const char *key, int *present,
                             int *bad) {
    *present = 0;
    *bad = 0;
    char *s = agent_arg_dup(args, key);
    if (!s) return NULL;
    *present = 1;
    char *end = NULL;
    errno = 0;
    long long v = strtoll(s, &end, 10);
    int ok = end != s && *end == 0 && errno != ERANGE && v > 0;
    if (!ok) {
        *bad = 1;
        free(s);
        return NULL;
    }
    return s;
}

int agent_edit_undo(const char *args, char **out) {
    if (!out) return -1;
    *out = NULL;
    int has_id = 0, bad_id = 0, has_path = 0;
    char *idarg = trailing_ll_dup(args, "id", &has_id, &bad_id);
    long long want_id = idarg ? strtoll(idarg, NULL, 10) : 0;
    free(idarg);
    if (bad_id) {
        *out = strdup("ERROR: undo_edit \"id\" must be a positive integer.");
        return -1;
    }
    int force = 0;
    char *farg = agent_arg_dup(args, "force");
    if (farg) {
        if (!strcasecmp(farg, "true") || !strcmp(farg, "1") ||
            !strcasecmp(farg, "yes") || !strcasecmp(farg, "on"))
            force = 1;
        else if (strcasecmp(farg, "false") && strcmp(farg, "0") &&
                 strcasecmp(farg, "no") && strcasecmp(farg, "off")) {
            free(farg);
            *out = strdup("ERROR: \"force\" must be true or false.");
            return -1;
        }
        free(farg);
    }
    char raw[PATH_MAX] = "", path[PATH_MAX] = "";
    if (agent_arg_str(args, "path", raw, sizeof raw) == 0 && raw[0]) {
        has_path = 1;
        if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
            *out = kl_asprintf("ERROR: path too long: %s", raw);
            return -1;
        }
    }
    if (has_id && has_path) {
        *out = strdup("ERROR: give either \"id\" or \"path\" to undo_edit.");
        return -1;
    }
    char *dir = edit_dir_dup();
    if (!dir) {
        *out = strdup("ERROR: cannot locate edit state directory "
                      "(set HOME, XDG_STATE_HOME or KEPLER_EDIT_DIR).");
        return -1;
    }
    char derr[256] = "";
    void *lock = NULL;
    char *buf = NULL, *cur = NULL, *prev = NULL, *backup = NULL;
    size_t blen = 0, curlen = 0, prevlen = 0;
    int rc = -1;
    if (edit_mkdir(dir, derr, sizeof derr) != 0 ||
        edit_lock(dir, &lock, derr, sizeof derr) != 0) {
        *out = kl_asprintf("ERROR: cannot open edit journal: %s", derr);
        goto done;
    }
    int missing = 0;
    if (read_journal(dir, "changes.jsonl", &buf, &blen, &missing) != 0) {
        *out = strdup("ERROR: cannot read change log.");
        goto done;
    }
    if (missing || blen == 0) {
        *out = strdup("ERROR: no undoable edits are recorded.");
        goto done;
    }
    int nl = 0;
    RawLine *lines = split_raw_lines(buf, blen, &nl);
    if (!lines) {
        *out = strdup("ERROR: out of memory reading change log.");
        goto done;
    }
    long long *undone = malloc((size_t)(nl > 0 ? nl : 1) * sizeof *undone);
    if (!undone) {
        free(lines);
        *out = strdup("ERROR: out of memory reading change log.");
        goto done;
    }
    int nun = 0;
    for (int i = 0; i < nl; i++) {
        ChangeRec r;
        if (parse_change_line(lines[i].p, lines[i].n, &r) == 0 &&
            !strcmp(r.op, "undo"))
            undone[nun++] = r.target;
    }
    int found = -1, found_undone = 0;
    ChangeRec chosen;
    memset(&chosen, 0, sizeof chosen);
    for (int i = 0; i < nl; i++) {
        ChangeRec r;
        if (parse_change_line(lines[i].p, lines[i].n, &r) != 0) continue;
        if (strcmp(r.op, "edit") || !r.undoable) continue;
        if (has_id && r.id != want_id) continue;
        if (has_path && strcmp(r.path, path)) continue;
        int used = 0;
        for (int k = 0; k < nun; k++)
            if (undone[k] == r.id) { used = 1; break; }
        if (has_id) {
            found_undone = used;
            if (!used) { found = i; chosen = r; }
            break;
        }
        if (used) continue;
        if (found < 0 || r.id > chosen.id) { found = i; chosen = r; }
    }
    free(undone);
    free(lines);
    if (found < 0) {
        if (has_id && found_undone)
            *out = kl_asprintf("ERROR: edit #%lld was already undone.", want_id);
        else if (has_id)
            *out = kl_asprintf("ERROR: no undoable edit change #%lld exists.",
                               want_id);
        else if (has_path)
            *out = kl_asprintf("ERROR: no undoable edit for %s.", path);
        else
            *out = strdup("ERROR: no undoable edits to undo.");
        goto done;
    }
    char *rerr = NULL;
    if (read_existing_text(chosen.path, &cur, &curlen, &rerr) != 0) {
        *out = kl_asprintf("ERROR: cannot undo edit #%lld: %s", chosen.id,
                           rerr ? rerr : "cannot read file");
        free(rerr);
        goto done;
    }
    unsigned long long chash = edit_hash(cur, curlen);
    char chs[32];
    snprintf(chs, sizeof chs, "%016llx", chash);
    if (!force && strcmp(chs, chosen.after_hash) != 0) {
        *out = kl_asprintf("ERROR: %s changed since edit #%lld (current %s, "
                           "expected %s); pass \"force\":true to restore anyway.",
                           chosen.path, chosen.id, chs,
                           chosen.after_hash[0] ? chosen.after_hash : "?");
        goto done;
    }
    backup = kl_asprintf("%s/backups/%lld.bin", dir, chosen.id);
    if (!backup) {
        *out = strdup("ERROR: out of memory.");
        goto done;
    }
    char bere[256] = "";
    if (kl_file_read_all(backup, EDIT_MAX_BYTES, 1, &prev, &prevlen, bere,
                         sizeof bere) != 0) {
        *out = kl_asprintf("ERROR: undo snapshot for edit #%lld is missing: %s",
                           chosen.id, bere[0] ? bere : "read failed");
        goto done;
    }
    int mode = 0644;
    if (kl_file_mode(chosen.path, &mode) != 0 || mode <= 0) mode = 0644;
    if (kl_write_file_atomic_bytes(chosen.path, prev, prevlen, mode, derr,
                                   sizeof derr) != 0) {
        *out = kl_asprintf("ERROR: cannot restore %s: %s", chosen.path, derr);
        goto done;
    }
    long long nid = 0;
    if (allocate_id(dir, &nid, derr, sizeof derr) != 0 ||
        append_undo_record(dir, nid, chosen.id, chosen.path, curlen, prevlen,
                           chash, edit_hash(prev, prevlen), derr,
                           sizeof derr) != 0) {
        char rerr2[256] = "";
        int rb = kl_write_file_atomic_bytes(chosen.path, cur, curlen, mode,
                                            rerr2, sizeof rerr2);
        if (rb == 0)
            *out = kl_asprintf("ERROR: could not record undo: %s "
                               "(file restored to pre-undo state)", derr);
        else
            *out = kl_asprintf("ERROR: could not record undo: %s; "
                               "rollback failed: %s", derr,
                               rerr2[0] ? rerr2 : "write failed");
        goto done;
    }
    *out = kl_asprintf("undid edit #%lld on %s (%llu -> %llu bytes, change #%lld)",
                       chosen.id, chosen.path, (unsigned long long)curlen,
                       (unsigned long long)prevlen, nid);
    rc = 0;
done:
    if (lock) kl_file_unlock(lock);
    free(backup);
    free(prev);
    free(cur);
    free(buf);
    free(dir);
    return rc;
}

int agent_edit_log(const char *args, char **out) {
    if (!out) return -1;
    *out = NULL;
    int limit = agent_arg_int(args, "limit", EDIT_LOG_DEFAULT);
    if (limit <= 0) limit = EDIT_LOG_DEFAULT;
    if (limit > EDIT_LOG_MAX) limit = EDIT_LOG_MAX;
    char raw[PATH_MAX] = "", path[PATH_MAX] = "";
    int has_path = 0;
    if (agent_arg_str(args, "path", raw, sizeof raw) == 0 && raw[0]) {
        has_path = 1;
        if (agent_tool_expand_path(raw, path, sizeof path) != 0) {
            *out = kl_asprintf("ERROR: path too long: %s", raw);
            return -1;
        }
    }
    char *ab = agent_arg_dup(args, "audit");
    int want_audit = 0;
    if (ab) {
        if (!strcasecmp(ab, "true") || !strcmp(ab, "1") ||
            !strcasecmp(ab, "yes") || !strcasecmp(ab, "on"))
            want_audit = 1;
        else if (strcasecmp(ab, "false") && strcmp(ab, "0") &&
                 strcasecmp(ab, "no") && strcasecmp(ab, "off")) {
            *out = strdup("ERROR: \"audit\" must be true or false.");
            free(ab);
            return -1;
        }
    }
    free(ab);
    char *dir = edit_dir_dup();
    if (!dir) {
        *out = strdup("ERROR: cannot locate edit state directory "
                      "(set HOME, XDG_STATE_HOME or KEPLER_EDIT_DIR).");
        return -1;
    }
    char *cbuf = NULL, *abuf = NULL;
    size_t clen = 0, alen = 0;
    int cmiss = 0, amiss = 0;
    if (read_journal(dir, "changes.jsonl", &cbuf, &clen, &cmiss) != 0) {
        *out = strdup("ERROR: cannot read change log.");
        free(dir);
        return -1;
    }
    if (want_audit &&
        read_journal(dir, "audit.jsonl", &abuf, &alen, &amiss) != 0) {
        *out = strdup("ERROR: cannot read audit log.");
        free(cbuf);
        free(dir);
        return -1;
    }
    int cn = 0, an = 0;
    RawLine *cl = cmiss ? NULL : split_raw_lines(cbuf, clen, &cn);
    RawLine *al = (amiss || !want_audit) ? NULL : split_raw_lines(abuf, alen, &an);
    if ((!cmiss && !cl) || (want_audit && !amiss && !al)) {
        *out = strdup("ERROR: out of memory reading logs.");
        free(cl);
        free(al);
        free(cbuf);
        free(abuf);
        free(dir);
        return -1;
    }
    KlBuf b = {0};
    if (kl_buf_s(&b, "changes:\n")) goto oom;
    int shown = 0;
    for (int i = cn - 1; i >= 0 && shown < limit; i--) {
        ChangeRec r;
        if (parse_change_line(cl[i].p, cl[i].n, &r) != 0) continue;
        if (has_path && strcmp(r.path, path)) continue;
        char ts[40];
        format_time_utc(r.ts, ts, sizeof ts);
        const char *tool = r.tool[0] ? r.tool : r.op;
        if (!strcmp(r.op, "edit")) {
            if (kl_buf_addf(&b, "#%lld %s %s %s (%lld -> %lld bytes",
                            r.id, ts, tool, r.path, r.before, r.after))
                goto oom;
            if (r.detail[0] && kl_buf_addf(&b, "; %s", r.detail)) goto oom;
            if (kl_buf_s(&b, ", undoable)\n")) goto oom;
        } else if (!strcmp(r.op, "undo")) {
            if (kl_buf_addf(&b, "#%lld %s %s %s (undo #%lld; %lld -> %lld bytes)\n",
                            r.id, ts, tool, r.path, r.target, r.before,
                            r.after))
                goto oom;
        } else {
            if (kl_buf_addf(&b, "#%lld %s %s %s (%lld bytes)\n",
                            r.id, ts, tool, r.path, r.after))
                goto oom;
        }
        shown++;
    }
    if (!shown && kl_buf_s(&b, "(none)\n")) goto oom;
    if (want_audit) {
        if (kl_buf_s(&b, "audit:\n")) goto oom;
        int as = 0;
        for (int i = an - 1; i >= 0 && as < limit; i--) {
            KlJsonCur root = { al[i].p, al[i].p + al[i].n };
            kl_json_ws(&root);
            if (root.p >= root.e || *root.p != '{') continue;
            long long ts = 0;
            char tool[64] = "", summary[512] = "", resource[1024] = "";
            char call_id[64] = "", detail[512] = "";
            int ok = 0;
            (void)json_get_ll(&root, "ts", &ts);
            (void)json_get_str(&root, "tool", tool, sizeof tool);
            (void)json_get_str(&root, "summary", summary, sizeof summary);
            (void)json_get_str(&root, "resource", resource, sizeof resource);
            (void)json_get_str(&root, "call_id", call_id, sizeof call_id);
            (void)json_get_str(&root, "detail", detail, sizeof detail);
            (void)json_get_bool(&root, "ok", &ok);
            if (has_path && strcmp(resource, path)) continue;
            char tbuf[40];
            format_time_utc(ts, tbuf, sizeof tbuf);
            if (call_id[0]) {
                if (kl_buf_addf(&b, "%s %s %s [%s]: %s", tbuf,
                                ok ? "ok" : "fail", tool, call_id, summary))
                    goto oom;
            } else if (kl_buf_addf(&b, "%s %s %s: %s", tbuf,
                                   ok ? "ok" : "fail", tool, summary)) {
                goto oom;
            }
            if (resource[0] && kl_buf_addf(&b, " -> %s", resource)) goto oom;
            if (detail[0] && kl_buf_addf(&b, " | %s", detail)) goto oom;
            if (kl_buf_c(&b, '\n')) goto oom;
            as++;
        }
        if (!as && kl_buf_s(&b, "(none)\n")) goto oom;
    }
    *out = b.p;
    free(cl);
    free(al);
    free(cbuf);
    free(abuf);
    free(dir);
    return 0;
oom:
    free(b.p);
    *out = strdup("ERROR: out of memory reading logs.");
    free(cl);
    free(al);
    free(cbuf);
    free(abuf);
    free(dir);
    return -1;
}

int agent_edit_record_audit_detail(const char *tool, const char *summary,
                                   const char *resource, const char *call_id,
                                   int ok, const char *detail) {
    char *dir = edit_dir_dup();
    if (!dir) return -1;
    char derr[256] = "";
    void *lock = NULL;
    int rc = -1;
    if (edit_mkdir(dir, derr, sizeof derr) != 0 ||
        edit_lock(dir, &lock, derr, sizeof derr) != 0)
        goto done;
    KlBuf b = {0};
    if (kl_buf_addf(&b, "{\"ts\":%lld,\"tool\":", (long long)time(NULL)) ||
        buf_json_quote(&b, tool ? tool : "") ||
        kl_buf_s(&b, ",\"call_id\":") ||
        buf_json_quote(&b, call_id ? call_id : "") ||
        kl_buf_addf(&b, ",\"ok\":%s,\"summary\":", ok ? "true" : "false") ||
        buf_json_quote(&b, summary ? summary : "") ||
        kl_buf_s(&b, ",\"resource\":") ||
        buf_json_quote(&b, resource ? resource : "")) {
        kl_buf_free(&b);
        goto done;
    }
    if (detail && *detail &&
        (kl_buf_s(&b, ",\"detail\":") || buf_json_quote(&b, detail))) {
        kl_buf_free(&b);
        goto done;
    }
    if (kl_buf_c(&b, '}')) {
        kl_buf_free(&b);
        goto done;
    }
    rc = edit_append_line(dir, "audit.jsonl", b.p, derr, sizeof derr);
    kl_buf_free(&b);
done:
    if (lock) kl_file_unlock(lock);
    free(dir);
    return rc;
}

int agent_edit_record_audit_call(const char *tool, const char *summary,
                                 const char *resource, const char *call_id,
                                 int ok) {
    return agent_edit_record_audit_detail(tool, summary, resource, call_id,
                                           ok, NULL);
}

int agent_edit_record_audit(const char *tool, const char *summary,
                            const char *resource, int ok) {
    return agent_edit_record_audit_call(tool, summary, resource, NULL, ok);
}

int agent_edit_note_write(const char *tool, const char *path, long long bytes) {
    char *dir = edit_dir_dup();
    if (!dir) return -1;
    char derr[256] = "";
    void *lock = NULL;
    int rc = -1;
    if (edit_mkdir(dir, derr, sizeof derr) != 0 ||
        edit_lock(dir, &lock, derr, sizeof derr) != 0)
        goto done;
    long long id = 0;
    if (allocate_id(dir, &id, derr, sizeof derr) != 0) goto done;
    KlBuf b = {0};
    if (kl_buf_addf(&b, "{\"id\":%lld,\"ts\":%lld,\"op\":\"write\",\"tool\":",
                    id, (long long)time(NULL)) ||
        buf_json_quote(&b, tool ? tool : "") ||
        kl_buf_s(&b, ",\"path\":") || buf_json_quote(&b, path ? path : "") ||
        kl_buf_addf(&b, ",\"before\":0,\"after\":%lld,\"undoable\":false}",
                    bytes)) {
        kl_buf_free(&b);
        goto done;
    }
    rc = edit_append_line(dir, "changes.jsonl", b.p, derr, sizeof derr);
    kl_buf_free(&b);
done:
    if (lock) kl_file_unlock(lock);
    free(dir);
    return rc;
}
