// session_log.c — append-only JSON Lines journal for one chat session.
#include "kl_platform.h"
#include "session_log.h"
#include "kl_crypto.h"
#include "kl_json.h"
#include "kl_util.h"
#include "chat_state_proto.h"
#include "chat_sidecars.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct SessionLog {
    FILE *fp;            // append handle, NULL after a write failure or close
    char *path;
    long *off;           // byte offset of every record
    int n, cap;
    long long end;       // byte just past the last indexed record
    int broken;
    char *tpl;           // header prefix of the first encrypted record
    size_t tpl_len;
    int remote;          // 1 = main journal proxied through kepler daemon
};

// The daemon owns the persistent main chat journal. Every direct slog_*
// operation on that exact path is routed through its local socket when the
// daemon is reachable; if it is not, callers fall back to the historical
// local-file path below. A per-run/child journal is never proxied.
static int slog_proxy_path(const char *path) {
    if (slog_local_mode() || !path || !*path) return 0;
    char mainp[PATH_MAX];
    if (slog_main_path(mainp, sizeof mainp) != 0) return 0;
    return strcmp(path, mainp) == 0;
}

// Returns 0 for a reply (in *reply, ok flag in *ok), 1 when the daemon is not
// reachable (caller may use the local path), -1 for a broken request.
static int slog_proxy_call(const char *req, char **reply, int *ok) {
    if (reply) *reply = NULL;
    if (ok) *ok = 0;
    if (!req) return -1;
    char err[256] = "";
    int rc = chat_state_call(req, reply, ok, err, sizeof err);
    if (rc == 0 && ok && !*ok && reply && *reply &&
        cs_reply_bool(*reply, "not_owner", 0)) {
        /* The daemon owns a different main journal: this path is a
           non-daemon journal, so let the caller use the local file. */
        free(*reply);
        *reply = NULL;
        return 1;
    }
    return rc;
}

int slog_sidecar_read(const char *path, size_t max, char **out, size_t *len) {
    return chat_sidecar_read(path, max, out, len);
}

int slog_sidecar_write(const char *path, const char *data, size_t len) {
    return chat_sidecar_write(path, data, len);
}

int slog_sidecar_remove(const char *path) {
    return chat_sidecar_remove(path);
}

static int parse_line_ex(const char *line, char **role, char **text,
                         long long *ts, char **person, char **tool);
static int parse_line(const char *line, char **role, char **text,
                      long long *ts);
static int refresh_tail(SessionLog *l);

void slog_json_escape(FILE *f, const char *s) { kl_json_fput(f, s); }

static char *meta_path_for(const char *journal) {
    if (!journal || !*journal) return NULL;
    size_t n = strlen(journal) + 6;
    char *p = malloc(n);
    if (p) snprintf(p, n, "%s.meta", journal);
    return p;
}

int slog_meta_read(const char *journal, SlogMeta *m) {
    if (!m) return -1;
    memset(m, 0, sizeof *m);
    m->ctx = -1;
    if (slog_proxy_path(journal)) {
        char *req = cs_req_journal_path("meta_read", journal);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc == 1) {
            /* daemon unavailable: fall back to the direct file path */
        } else {
            if (pc != 0 || !ok) {
                free(reply);
                return -1;
            }
            char *model = cs_reply_str(reply, "model");
            char *version = cs_reply_str(reply, "version");
            if (model)
                snprintf(m->model, sizeof m->model, "%s", model);
            if (version)
                snprintf(m->version, sizeof m->version, "%s", version);
            free(model);
            free(version);
            long long ctx = -1;
            if (cs_reply_ll_get(reply, "ctx", &ctx))
                m->ctx = (int)ctx;
            free(reply);
            return 0;
        }
    }
    char *p = meta_path_for(journal);
    if (!p) return -1;
    char *raw = NULL;
    size_t rlen = 0;
    int rc = kl_atrest_read_file(p, 65536, 0, &raw, &rlen, NULL, 0);
    free(p);
    if (rc != 0) return -1;
    char *cur = raw;
    char *end = raw + rlen;
    while (cur < end) {
        char *nl = memchr(cur, '\n', (size_t)(end - cur));
        char *le = nl ? nl : end;
        char *line = cur;
        char *e = le;
        while (e > line && (e[-1] == '\n' || e[-1] == '\r')) --e;
        size_t ln = (size_t)(e - line);
        if (ln >= 6 && !strncmp(line, "model=", 6)) {
            char tmp[PATH_MAX];
            size_t n = ln - 6;
            if (n >= sizeof tmp) n = sizeof tmp - 1;
            memcpy(tmp, line + 6, n);
            tmp[n] = 0;
            snprintf(m->model, sizeof m->model, "%s", tmp);
        } else if (ln >= 4 && !strncmp(line, "ctx=", 4)) {
            char tmp[32];
            size_t n = ln - 4;
            if (n >= sizeof tmp) n = sizeof tmp - 1;
            memcpy(tmp, line + 4, n);
            tmp[n] = 0;
            m->ctx = atoi(tmp);
        } else if (ln >= 8 && !strncmp(line, "version=", 8)) {
            char tmp[64];
            size_t n = ln - 8;
            if (n >= sizeof tmp) n = sizeof tmp - 1;
            memcpy(tmp, line + 8, n);
            tmp[n] = 0;
            snprintf(m->version, sizeof m->version, "%s", tmp);
        }
        if (!nl) break;
        cur = nl + 1;
    }
    free(raw);
    return 0;
}

int slog_meta_write(const char *journal, const char *model, int ctx,
                    const char *version) {
    if (slog_proxy_path(journal)) {
        char *req = cs_req_meta_write(journal, model, ctx, version);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc != 1) {
            int rc = (pc == 0 && ok) ? 0 : -1;
            free(reply);
            return rc;
        }
    }
    char *p = meta_path_for(journal);
    if (!p) return -1;
    char vm[PATH_MAX], vv[sizeof ((SlogMeta*)0)->version];
    snprintf(vm, sizeof vm, "%s", model ? model : "");
    snprintf(vv, sizeof vv, "%s", version ? version : "");
    for (char *q = vm; *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
    for (char *q = vv; *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
    KlBuf b = {0};
    if (kl_buf_addf(&b, "version=%s\nmodel=%s\nctx=%d\n", vv, vm, ctx) != 0) {
        kl_buf_free(&b);
        free(p);
        return -1;
    }
    // 0600 from the first byte: the model path can name a private checkpoint.
    int rc = kl_atrest_write_file(p, b.p ? b.p : "", b.n, 0600, 0, NULL, 0);
    kl_buf_free(&b);
    free(p);
    return rc;
}

int slog_default_dir(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *d = getenv("KLLM_CHAT_LOG_DIR");
    if (d && *d) {
        if (snprintf(out, cap, "%s", d) >= (int)cap) return -1;
        return 0;
    }
    char dir[PATH_MAX];
    if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir,
                            sizeof dir) != 0)
        return -1;
    if (snprintf(out, cap, "%s/sessions", dir) >= (int)cap) return -1;
    return 0;
}

int slog_is_internal_role(const char *role) {
    if (!role) return 0;
    return !strcmp(role, SLOG_ROLE_COMPACT) || !strcmp(role, SLOG_ROLE_RESET);
}

int slog_main_enabled(void) {
    const char *e = getenv("KLLM_CHAT_MAIN");
    if (!e || !*e) return 1;
    return !(*e == '0' || *e == 'n' || *e == 'N' ||
             !strcmp(e, "off") || !strcmp(e, "false"));
}

int slog_main_path(char *out, size_t cap) {
    return chat_main_journal_path(out, cap);
}

// First encrypted line header (<= 256 bytes) is enough to reuse the same salt
// for every later record in the journal, so the PBKDF2 key stays cached.
#define SLOG_TPL_MAX 256

static void capture_template(const char *line, size_t got, char **tpl,
                             size_t *tpl_len) {
    if (!tpl || *tpl || !line || got == 0) return;
    size_t n = got < SLOG_TPL_MAX ? got : SLOG_TPL_MAX;
    char *s = malloc(n + 1);
    if (!s) return;
    memcpy(s, line, n);
    s[n] = 0;
    *tpl = s;
    if (tpl_len) *tpl_len = n;
}

static int decode_journal_line(const char *path, const char *raw, size_t got,
                               char **plain, size_t *plen, int *was) {
    return kl_atrest_line_decode(path, raw, got, plain, plen, was,
                                 NULL, 0);
}

static int find_journal_template(const char *path, char **tpl,
                                 size_t *tpl_len) {
    if (tpl) *tpl = NULL;
    if (tpl_len) *tpl_len = 0;
    if (!path || !*path) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char *line = NULL;
    size_t lc = 0;
    int rc = 0;
    for (;;) {
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (kl_atrest_line_is_envelope(line, (size_t)got)) {
            char *plain = NULL;
            size_t plen = 0;
            if (decode_journal_line(path, line, (size_t)got, &plain, &plen,
                                    NULL) != 0) {
                rc = -1;
                break;
            }
            free(plain);
            capture_template(line, (size_t)got, tpl, tpl_len);
            break;
        }
        if (line[got - 1] != '\n') break;
    }
    free(line);
    fclose(f);
    if (rc != 0 && tpl) {
        free(*tpl);
        *tpl = NULL;
    }
    return rc;
}

// Cheap role test on an unparsed journal line: service markers are the only
// internal roles and never need a full JSON decode to skip.
static int line_is_internal(const char *line) {
    if (!line) return 0;
    while (*line == ' ' || *line == '\t') line++;
    if (strncmp(line, "{\"role\":\"", 9) != 0) return 0;
    const char *p = line + 9;
    size_t n = 0;
    while (p[n] && p[n] != '"' && n < 15) n++;
    if (p[n] != '"' || strncmp(p + n, "\",\"content\":\"", 13) != 0) return 0;
    return ((n == 7 && !memcmp(p, SLOG_ROLE_COMPACT, 7)) ||
            (n == 5 && !memcmp(p, SLOG_ROLE_RESET, 5)));
}

static const char *default_dir(void) {
    static char buf[PATH_MAX];
    return slog_default_dir(buf, sizeof buf) == 0 ? buf : NULL;
}

// mkdir -p with private permissions; every component is attempted and an
// existing one is fine, so the data dir's parents do not have to exist yet.
static int make_dirs(const char *dir) {
    return kl_dir_create_p(dir, 0700, NULL, 0);
}

SessionLog *slog_open(const char *dir) {
    if (!dir) dir = default_dir();
    if (!dir || make_dirs(dir) != 0) return NULL;

    SessionLog *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    char path[PATH_MAX];
    time_t t = time(NULL);
    struct tm tm;
    kl_time_local(t, &tm);
    snprintf(path, sizeof path, "%s/chat-%04d%02d%02d-%02d%02d%02d-%ld.jsonl",
             dir, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, (long)kl_process_id());

    l->path = strdup(path);
    if (!l->path) { free(l); return NULL; }
    char oerr[128] = "";
    l->fp = kl_file_open_append(path, 0600, 1, oerr, sizeof oerr);
    if (!l->fp) {
        kl_file_remove(path, NULL, 0);
        free(l->path);
        free(l);
        return NULL;
    }
    setvbuf(l->fp, NULL, _IONBF, 0);   // each append is one O_APPEND write
    if (kl_file_tell(l->fp) < 0) l->broken = 1;
    return l;
}

void slog_close(SessionLog *l) {
    if (!l) return;
    if (l->fp) fclose(l->fp);
    free(l->off);
    free(l->tpl);
    free(l->path);
    free(l);
}

const char *slog_path(const SessionLog *l) { return l ? l->path : NULL; }

int slog_count(const SessionLog *l) {
    if (!l) return 0;
    if (l->remote) {
        char *req = cs_req_journal_path("journal_count", l->path);
        if (req) {
            char *reply = NULL;
            int ok = 0;
            int pc = slog_proxy_call(req, &reply, &ok);
            free(req);
            if (pc == 0 && ok) {
                long long n = 0;
                if (cs_reply_ll_get(reply, "count", &n) && n >= 0)
                    ((SessionLog *)l)->n = (int)n;
            }
            free(reply);
        }
    }
    return l->n;
}

int slog_refresh(SessionLog *l) {
    if (!l || l->remote) return -1;
    return refresh_tail(l);
}

// Switch a proxied SessionLog to a direct local file handle after the daemon
// went away. The the caller retries the operation locally only when the
// request never reached the daemon (connect failure), so no append is lost or
// duplicated. Returns 0 on success.
static int slog_remote_to_local(SessionLog *l);
static SessionLog *slog_open_path_local(const char *path);
static SessionLog *slog_open_path_create_local(const char *path);

// Record the byte offset of every complete line. A torn final append (no
// newline) is not indexed: appending after it would glue two records together.
static int index_scan(FILE *f, long **offp, int *np, long long *complete,
                      char **first_text, int *visible_n,
                      char **tplp, size_t *tpl_lenp, int verify_enc) {
    long *off = NULL;
    int n = 0, cap = 0, vis = 0;
    long long end = 0;
    char *line = NULL;
    char *tpl = NULL;
    size_t tpl_len = 0;
    int verified = 0;
    size_t lc = 0;
    for (;;) {
        long long at = kl_file_tell(f);
        if (at < 0 || at > LONG_MAX) goto fail;
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;
        if (n == cap) {
            int nc = cap ? cap * 2 : 64;
            long *p = realloc(off, sizeof *p * (size_t)nc);
            if (!p) goto fail;
            off = p;
            cap = nc;
        }
        off[n++] = (long)at;
        end = at + got;
        int enc = kl_atrest_line_is_envelope(line, (size_t)got);
        if (enc) {
            capture_template(line, (size_t)got, &tpl, &tpl_len);
            int need_plain = visible_n || first_text || (verify_enc && !verified);
            if (need_plain) {
                char *plain = NULL;
                size_t plen = 0;
                if (decode_journal_line("", line, (size_t)got, &plain, &plen,
                                        NULL) != 0) {
                    goto fail;
                }
                verified = 1;
                if (!line_is_internal(plain)) {
                    vis++;
                    if (first_text && !*first_text) {
                        char *r = NULL, *t = NULL;
                        if (parse_line(plain, &r, &t, NULL) == 0)
                            *first_text = t;
                        free(r);
                    }
                }
                free(plain);
            }
            continue;
        }
        if (!line_is_internal(line)) {
            vis++;
            if (first_text && !*first_text) {
                char *r = NULL, *t = NULL;
                if (parse_line(line, &r, &t, NULL) == 0) *first_text = t;
                free(r);
            }
        }
    }
    free(line);
    *offp = off;
    *np = n;
    if (complete) *complete = end;
    if (visible_n) *visible_n = vis;
    if (tplp) *tplp = tpl;
    else free(tpl);
    if (tpl_lenp) *tpl_lenp = tpl_len;
    return 0;
fail:
    free(line);
    free(off);
    free(tpl);
    return -1;
}

static SessionLog *slog_open_path_local(const char *path) {
    if (!path || !*path) return NULL;
    FILE *rf = fopen(path, "rb");
    if (!rf) return NULL;
    long *off = NULL;
    int n = 0;
    long long complete = 0;
    char *tpl = NULL;
    size_t tpl_len = 0;
    if (index_scan(rf, &off, &n, &complete, NULL, NULL,
                   &tpl, &tpl_len, 1) != 0) {
        fclose(rf);
        free(off);
        free(tpl);
        return NULL;
    }
    fclose(rf);
    KlFileInfo fi;
    if (kl_file_info(path, &fi) != 0 || !fi.regular) {
        free(off);
        free(tpl);
        return NULL;
    }
    if (fi.size > (unsigned long long)complete &&
        kl_file_truncate(path, (unsigned long long)complete) != 0) {
        free(off);
        free(tpl);
        return NULL;
    }
    SessionLog *l = calloc(1, sizeof *l);
    if (!l) { free(off); free(tpl); return NULL; }
    l->path = strdup(path);
    char oerr[128] = "";
    l->fp = l->path ? kl_file_open_append(path, 0600, 0, oerr, sizeof oerr)
                    : NULL;
    if (!l->fp) {
        free(l->path);
        free(off);
        free(tpl);
        free(l);
        return NULL;
    }
    setvbuf(l->fp, NULL, _IONBF, 0);   // each append is one O_APPEND write
    // fopen("a") starts its stream position at 0 even though writes go to the
    // end; without this the stream offset would report 0 and the first new
    // record would be indexed at the wrong byte.
    if (kl_file_seek(l->fp, 0, SEEK_END) != 0) l->broken = 1;
    l->off = off;
    l->n = n;
    l->cap = n;
    l->end = complete;
    l->tpl = tpl;
    l->tpl_len = tpl_len;
    return l;
}

static SessionLog *slog_open_path_create_local(const char *path) {
    if (!path || !*path) return NULL;
    const char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        char dir[PATH_MAX];
        size_t n = (size_t)(slash - path);
        if (n >= sizeof dir) return NULL;
        memcpy(dir, path, n);
        dir[n] = 0;
        if (make_dirs(dir) != 0) return NULL;
    }
    char oerr[128] = "";
    FILE *create = kl_file_open_append(path, 0600, 1, oerr, sizeof oerr);
    if (!create) return NULL;
    fclose(create);
    return slog_open_path_local(path);
}

SessionLog *slog_open_path(const char *path) {
    if (!path || !*path) return NULL;
    if (slog_proxy_path(path)) {
        char *req = cs_req_journal_open(path, 0);
        if (req) {
            char *reply = NULL;
            int ok = 0;
            int pc = slog_proxy_call(req, &reply, &ok);
            free(req);
            if (pc != 1) {
                if (pc != 0 || !ok) {
                    free(reply);
                    return NULL;
                }
                long long count = 0;
                cs_reply_ll_get(reply, "count", &count);
                free(reply);
                SessionLog *l = calloc(1, sizeof *l);
                if (!l) return NULL;
                l->path = strdup(path);
                if (!l->path) {
                    free(l);
                    return NULL;
                }
                l->remote = 1;
                l->n = (int)count;
                l->cap = l->n;
                return l;
            }
            free(reply);
        }
    }
    return slog_open_path_local(path);
}

SessionLog *slog_open_path_create(const char *path) {
    if (!path || !*path) return NULL;
    if (slog_proxy_path(path)) {
        char *req = cs_req_journal_open(path, 1);
        if (req) {
            char *reply = NULL;
            int ok = 0;
            int pc = slog_proxy_call(req, &reply, &ok);
            free(req);
            if (pc != 1) {
                if (pc != 0 || !ok) {
                    free(reply);
                    return NULL;
                }
                long long count = 0;
                cs_reply_ll_get(reply, "count", &count);
                free(reply);
                SessionLog *l = calloc(1, sizeof *l);
                if (!l) return NULL;
                l->path = strdup(path);
                if (!l->path) {
                    free(l);
                    return NULL;
                }
                l->remote = 1;
                l->n = (int)count;
                l->cap = l->n;
                return l;
            }
            free(reply);
        }
    }
    return slog_open_path_create_local(path);
}

static int slog_remote_to_local(SessionLog *l) {
    if (!l || !l->remote) return 0;
    SessionLog *nl = slog_open_path_local(l->path);
    if (!nl) return -1;
    free(l->path);
    *l = *nl;
    free(nl);
    return 0;
}

int slog_peek(const char *path, int *count, char **first_text) {
    if (count) *count = 0;
    if (first_text) *first_text = NULL;
    if (!path || !*path) return -1;
    if (slog_proxy_path(path)) {
        char *req = cs_req_journal_path("journal_peek", path);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc != 1) {
            if (pc != 0 || !ok) {
                free(reply);
                return -1;
            }
            long long n = 0;
            if (cs_reply_ll_get(reply, "count", &n) && count)
                *count = (int)n;
            if (first_text) *first_text = cs_reply_str(reply, "first");
            free(reply);
            return 0;
        }
        free(reply);
    }
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    long *off = NULL;
    int n = 0, vis = 0;
    int rc = index_scan(f, &off, &n, NULL, first_text, &vis, NULL, NULL, 1);
    fclose(f);
    free(off);
    if (rc != 0) {
        if (first_text) { free(*first_text); *first_text = NULL; }
        return -1;
    }
    if (count) *count = vis;
    return 0;
}

static int record_build(KlBuf *b, const char *role, const char *text,
                        long long ts, const char *person, const char *tool) {
    if (kl_buf_s(b, "{\"role\":") != 0 || kl_json_quote(b, role) != 0 ||
        kl_buf_s(b, ",\"content\":") != 0 || kl_json_quote(b, text) != 0 ||
        kl_buf_addf(b, ",\"ts\":%lld", ts) != 0)
        return -1;
    if (person && *person) {
        if (kl_buf_s(b, ",\"person\":") != 0 || kl_json_quote(b, person) != 0)
            return -1;
    }
    if (tool && *tool) {
        if (kl_buf_s(b, ",\"tool\":") != 0 || kl_json_quote(b, tool) != 0)
            return -1;
    }
    return kl_buf_s(b, "}\n");
}

int slog_append_path_meta(const char *path, const char *role,
                          const char *text, const char *person,
                          const char *tool) {
    if (!path || !*path) return -1;
    if (slog_proxy_path(path)) {
        char *req = cs_req_append(path, role, text, person, tool);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc != 1) {
            int rc = (pc == 0 && ok) ? 0 : -1;
            free(reply);
            return rc;
        }
        free(reply);
    }
    const char *slash = strrchr(path, '/');
    if (slash && slash != path) {
        char dir[PATH_MAX];
        size_t n = (size_t)(slash - path);
        if (n >= sizeof dir) return -1;
        memcpy(dir, path, n);
        dir[n] = 0;
        if (make_dirs(dir) != 0) return -1;
    }
    KlBuf b = {0};
    char *tpl = NULL, *enc = NULL;
    size_t tpl_len = 0, enc_len = 0;
    int rc = -1;
    if (record_build(&b, role, text, (long long)time(NULL), person, tool) != 0)
        goto done;
    const char *payload = b.p;
    size_t plen = b.n;
    if (kl_atrest_should_encrypt(path)) {
        char err[256] = "";
        if (find_journal_template(path, &tpl, &tpl_len) != 0) goto done;
        if (kl_atrest_line_encrypt(path, tpl, tpl_len, b.p, b.n - 1,
                                   &enc, &enc_len, err, sizeof err) != 0)
            goto done;
        payload = enc;
        plen = enc_len;
    }
    char oerr[128] = "";
    FILE *af = kl_file_open_append(path, 0600, 1, oerr, sizeof oerr);
    if (!af) goto done;
    size_t wrote = fwrite(payload, 1, plen, af);
    int close_rc = fclose(af);
    if (wrote == plen && close_rc == 0) rc = 0;
done:
    free(enc);
    free(tpl);
    kl_buf_free(&b);
    return rc;
}

int slog_append_path(const char *path, const char *role, const char *text) {
    return slog_append_path_meta(path, role, text, NULL, NULL);
}

// Another process (the main chat is shared by the text REPL and chatd) may
// have appended since our index was built. Rescan before appending so record
// indices stay aligned with the file.
static int refresh_tail(SessionLog *l) {
    unsigned long long sz = 0;
    if (kl_file_size(l->path, &sz) != 0) return -1;
    if ((long long)sz == l->end) return 0;
    FILE *rf = fopen(l->path, "rb");
    if (!rf) return -1;
    long *off = NULL;
    int n = 0;
    long long complete = 0;
    char *tpl = NULL;
    size_t tpl_len = 0;
    int verify = l->tpl == NULL;
    if (index_scan(rf, &off, &n, &complete, NULL, NULL,
                   &tpl, &tpl_len, verify) != 0) {
        fclose(rf);
        free(off);
        free(tpl);
        return -1;
    }
    fclose(rf);
    if ((unsigned long long)complete < sz) {
        // A torn tail (crashed writer) would glue onto the next record.
        if (kl_file_truncate(l->path, (unsigned long long)complete) != 0) {
            free(off);
            free(tpl);
            return -1;
        }
    }
    if (!l->tpl && tpl) {
        l->tpl = tpl;
        l->tpl_len = tpl_len;
    } else {
        free(tpl);
    }
    free(l->off);
    l->off = off;
    l->n = n;
    l->cap = n;
    l->end = complete;
    return 0;
}

int slog_append_meta(SessionLog *l, const char *role, const char *text,
                     const char *person, const char *tool) {
    if (l && l->remote) {
        char *req = cs_req_append(l->path, role, text, person, tool);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc == 0) {
            if (!ok) {
                free(reply);
                return -1;
            }
            long long n = 0;
            if (cs_reply_ll_get(reply, "count", &n) && n >= 0)
                l->n = (int)n;
            free(reply);
            return 0;
        }
        free(reply);
        if (pc != 1 || slog_remote_to_local(l) != 0) return -1;
    }
    if (!l || l->broken || !l->fp) return -1;
    if (refresh_tail(l) != 0) {
        l->broken = 1;
        fclose(l->fp);
        l->fp = NULL;
        return -1;
    }
    if (l->end < 0 || l->end > LONG_MAX) { l->broken = 1; return -1; }
    long long at = l->end;
    KlBuf b = {0};
    if (record_build(&b, role, text, (long long)time(NULL), person, tool) != 0) {
        kl_buf_free(&b);
        return -1;
    }
    char *enc = NULL;
    size_t enc_len = 0;
    const char *payload = b.p;
    size_t plen = b.n;
    if (kl_atrest_should_encrypt(l->path)) {
        char eerr[256] = "";
        if (kl_atrest_line_encrypt(l->path, l->tpl, l->tpl_len, b.p, b.n - 1,
                                   &enc, &enc_len, eerr, sizeof eerr) != 0) {
            free(enc);
            kl_buf_free(&b);
            l->broken = 1;
            fclose(l->fp);
            l->fp = NULL;
            return -1;
        }
        payload = enc;
        plen = enc_len;
        if (!l->tpl) capture_template(enc, enc_len, &l->tpl, &l->tpl_len);
    }
    size_t wrote = fwrite(payload, 1, plen, l->fp);
    int flush_rc = wrote == plen ? fflush(l->fp) : -1;
    if (wrote != plen || flush_rc != 0) {
        free(enc);
        kl_buf_free(&b);
        l->broken = 1;
        fclose(l->fp);
        l->fp = NULL;
        return -1;
    }
    long long len = (long long)plen;
    free(enc);
    kl_buf_free(&b);
    unsigned long long sz_after = 0;
    if (kl_file_size(l->path, &sz_after) == 0 &&
        (long long)sz_after != at + len) {
        // Another process (text REPL + chatd on the shared main journal)
        // appended between our size check and this write. Rebuild the index
        // from disk so every offset in l->off still names its own record.
        if (refresh_tail(l) != 0) {
            l->broken = 1;
            fclose(l->fp);
            l->fp = NULL;
            return -1;
        }
        return 0;
    }
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 64;
        long *p = realloc(l->off, sizeof *p * (size_t)cap);
        if (!p) {
            // The record is on disk but unindexed; stop using the journal
            // rather than read pages with a wrong index.
            l->broken = 1;
            fclose(l->fp);
            l->fp = NULL;
            return -1;
        }
        l->off = p;
        l->cap = cap;
    }
    l->off[l->n++] = (long)at;
    l->end += len;
    return 0;
}

int slog_append(SessionLog *l, const char *role, const char *text) {
    return slog_append_meta(l, role, text, NULL, NULL);
}

// Decode the escapes our writer produces (and the usual JSON set). `out` has
// room for at least end - p + 1 bytes; returns the written length.
static size_t json_unescape(const char *p, const char *end, char *out) {
    size_t n = 0;
    while (p < end) {
        unsigned char c = (unsigned char)*p++;
        if (c != '\\' || p >= end) { out[n++] = (char)c; continue; }
        unsigned char e = (unsigned char)*p++;
        switch (e) {
        case '"': out[n++] = '"'; break;
        case '\\': out[n++] = '\\'; break;
        case '/': out[n++] = '/'; break;
        case 'b': out[n++] = '\b'; break;
        case 'f': out[n++] = '\f'; break;
        case 'n': out[n++] = '\n'; break;
        case 'r': out[n++] = '\r'; break;
        case 't': out[n++] = '\t'; break;
        case 'u': {
            unsigned cp = 0;
            int k = 0;
            for (; k < 4 && p < end; k++) {
                int d = (unsigned char)*p;
                if (d >= '0' && d <= '9') d -= '0';
                else if (d >= 'a' && d <= 'f') d -= 'a' - 10;
                else if (d >= 'A' && d <= 'F') d -= 'A' - 10;
                else break;
                cp = cp * 16 + (unsigned)d;
                p++;
            }
            if (k < 4) { out[n++] = '?'; break; }   // malformed: keep going
            if (cp < 0x80) out[n++] = (char)cp;
            else if (cp < 0x800) {
                out[n++] = (char)(0xC0 | (cp >> 6));
                out[n++] = (char)(0x80 | (cp & 0x3F));
            } else {
                out[n++] = (char)(0xE0 | (cp >> 12));
                out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                out[n++] = (char)(0x80 | (cp & 0x3F));
            }
            break;
        }
        default: out[n++] = (char)e;
        }
    }
    out[n] = 0;
    return n;
}

// ---- compaction summary sidecar ------------------------------------------

static char *summary_path_for(const char *journal) {
    if (!journal || !*journal) return NULL;
    size_t n = strlen(journal) + 9;
    char *p = malloc(n);
    if (p) snprintf(p, n, "%s.summary", journal);
    return p;
}

static int parse_nonneg_ll(const char **pp, long long *out) {
    const char *p = *pp;
    if (*p < '0' || *p > '9') return -1;
    long long v = 0;
    while (*p >= '0' && *p <= '9') {
        if (v > 1000000000000000LL) return -1;
        v = v * 10 + (*p - '0');
        p++;
    }
    *pp = p;
    *out = v;
    return 0;
}

// One JSONL sidecar line:
// {"boundary":N,"keep":N,"compactions":N,"ts":N,"summary":"..."}
static int compact_parse_line(const char *line, SlogCompact *e) {
    if (!e) return -1;
    memset(e, 0, sizeof *e);
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "{\"boundary\":", 12) != 0) return -1;
    p += 12;
    long long boundary = 0, keep = 0, comp = 0, stamp = 0;
    if (parse_nonneg_ll(&p, &boundary) != 0 ||
        strncmp(p, ",\"keep\":", 8) != 0) return -1;
    p += 8;
    if (parse_nonneg_ll(&p, &keep) != 0 ||
        strncmp(p, ",\"compactions\":", 15) != 0) return -1;
    p += 15;
    if (parse_nonneg_ll(&p, &comp) != 0 ||
        strncmp(p, ",\"ts\":", 6) != 0) return -1;
    p += 6;
    if (parse_nonneg_ll(&p, &stamp) != 0 ||
        strncmp(p, ",\"summary\":\"", 12) != 0) return -1;
    p += 12;
    const char *q = p;
    while (*q) {
        if (*q == '\\' && q[1]) { q += 2; continue; }
        if (*q == '"') break;
        q++;
    }
    if (*q != '"') return -1;
    const char *after = q + 1;
    while (*after == ' ' || *after == '\t' || *after == '\r' || *after == '\n')
        after++;
    if (*after != '}') return -1;
    after++;
    while (*after == ' ' || *after == '\t' || *after == '\r' || *after == '\n')
        after++;
    if (*after) return -1;
    if (boundary > INT_MAX || keep > INT_MAX || comp > INT_MAX) return -1;
    size_t sn = (size_t)(q - p);
    char *sum = malloc(sn + 1);
    if (!sum) return -1;
    json_unescape(p, q, sum);
    e->boundary = (int)boundary;
    e->keep = (int)keep;
    e->compactions = (int)comp;
    e->ts = stamp;
    e->summary = sum;
    return 0;
}

static int compact_matches_journal(const char *journal, int boundary,
                                   int keep) {
    if (!journal || !*journal || boundary < 0 || keep < 0) return 0;
    FILE *f = fopen(journal, "rb");
    if (!f) return 0;
    char *line = NULL;
    size_t lc = 0;
    int idx = 0, ok_boundary = 0, ok_keep = 0;
    for (;;) {
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;   // torn tail is not a record
        if (idx == boundary || idx == keep) {
            char *plain = NULL;
            size_t plen = 0;
            if (decode_journal_line(journal, line, (size_t)got, &plain, &plen,
                                    NULL) != 0) {
                free(plain);
                free(line);
                fclose(f);
                return 0;
            }
            char *r = NULL, *t = NULL;
            if (parse_line(plain, &r, &t, NULL) == 0) {
                if (idx == boundary && r && !strcmp(r, SLOG_ROLE_COMPACT))
                    ok_boundary = 1;
                if (idx == keep && !slog_is_internal_role(r))
                    ok_keep = 1;
            }
            free(r);
            free(t);
            free(plain);
        }
        idx++;
    }
    free(line);
    fclose(f);
    if (boundary >= idx) return 0;
    if (keep > idx) return 0;
    if (!ok_boundary) return 0;
    if (keep < idx && !ok_keep) return 0;
    return 1;
}

int slog_compact_append(const char *journal, int boundary, int keep,
                        int compactions, const char *summary) {
    if (slog_proxy_path(journal)) {
        char *req = cs_req_compact_append(journal, boundary, keep, compactions,
                                          summary);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc != 1) {
            int rc = (pc == 0 && ok) ? 0 : -1;
            free(reply);
            return rc;
        }
        free(reply);
    }
    char *sp = summary_path_for(journal);
    if (!sp) return -1;
    if (boundary < 0 || keep < 0) { free(sp); return -1; }
    char *old = NULL;
    size_t old_len = 0;
    int rrc = kl_atrest_read_file(sp, 16u << 20, 0, &old, &old_len, NULL, 0);
    if (rrc != 0 && rrc != -2) { free(old); free(sp); return -1; }
    KlBuf b = {0};
    int rc = -1;
    if (old_len > 0) {
        if (!old || kl_buf_s(&b, old) != 0) goto done;
        if (b.n && b.p[b.n - 1] != '\n' && kl_buf_c(&b, '\n') != 0)
            goto done;
    }
    if (kl_buf_addf(&b, "{\"boundary\":%d,\"keep\":%d,\"compactions\":%d,"
                        "\"ts\":%lld,\"summary\":",
                    boundary, keep, compactions,
                    (long long)time(NULL)) != 0 ||
        kl_json_quote(&b, summary ? summary : "") != 0 ||
        kl_buf_s(&b, "}\n") != 0)
        goto done;
    if (kl_atrest_write_file(sp, b.p ? b.p : "", b.n, 0600, 0, NULL, 0) == 0)
        rc = 0;
done:
    free(old);
    kl_buf_free(&b);
    free(sp);
    return rc;
}

int slog_compact_load(const char *journal, SlogCompact *out) {
    if (out) memset(out, 0, sizeof *out);
    if (!journal || !*journal || !out) return 0;
    if (slog_proxy_path(journal)) {
        char *req = cs_req_journal_path("compact_load", journal);
        if (!req) return 0;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc != 1) {
            if (pc != 0 || !ok || !cs_reply_bool(reply, "found", 0)) {
                free(reply);
                return 0;
            }
            long long boundary = 0, keep = 0, compactions = 0, ts = 0;
            cs_reply_ll_get(reply, "boundary", &boundary);
            cs_reply_ll_get(reply, "keep", &keep);
            cs_reply_ll_get(reply, "compactions", &compactions);
            cs_reply_ll_get(reply, "ts", &ts);
            char *summary = cs_reply_str(reply, "summary");
            out->boundary = (int)boundary;
            out->keep = (int)keep;
            out->compactions = (int)compactions;
            out->ts = ts;
            out->summary = summary ? summary : strdup("");
            free(reply);
            if (!out->summary) return 0;
            return 1;
        }
        free(reply);
    }
    char *sp = summary_path_for(journal);
    if (!sp) return 0;
    char *raw = NULL;
    size_t rlen = 0;
    int rc = kl_atrest_read_file(sp, 16u << 20, 0, &raw, &rlen, NULL, 0);
    free(sp);
    if (rc != 0) return 0;
    SlogCompact best;
    memset(&best, 0, sizeof best);
    int have = 0;
    char *cur = raw;
    char *end = raw + rlen;
    while (cur < end) {
        char *nl = memchr(cur, '\n', (size_t)(end - cur));
        if (!nl) break;   // torn final append
        size_t len = (size_t)(nl - cur) + 1;
        char *line = malloc(len + 1);
        if (!line) break;
        memcpy(line, cur, len);
        line[len] = 0;
        cur = nl + 1;
        SlogCompact e;
        if (compact_parse_line(line, &e) != 0) { free(line); continue; }
        free(line);
        if (!compact_matches_journal(journal, e.boundary, e.keep)) {
            slog_compact_free(&e);
            continue;
        }
        if (have) slog_compact_free(&best);
        best = e;
        have = 1;
    }
    free(raw);
    if (!have) return 0;
    *out = best;
    return 1;
}

void slog_compact_free(SlogCompact *e) {
    if (!e) return;
    free(e->summary);
    memset(e, 0, sizeof *e);
}

int slog_last_role_record(const char *journal, const char *role) {
    if (!journal || !*journal || !role) return -1;
    if (slog_proxy_path(journal)) {
        char *req = cs_req_last_role(journal, role);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc != 1) {
            if (pc != 0 || !ok) {
                free(reply);
                return -1;
            }
            long long idx = -1;
            cs_reply_ll_get(reply, "index", &idx);
            free(reply);
            return (int)idx;
        }
        free(reply);
    }
    FILE *f = fopen(journal, "rb");
    if (!f) return -1;
    char *line = NULL;
    size_t lc = 0;
    int idx = 0, last = -1;
    for (;;) {
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;
        char *plain = NULL;
        size_t plen = 0;
        if (decode_journal_line(journal, line, (size_t)got, &plain, &plen,
                                NULL) != 0) {
            free(plain);
            free(line);
            fclose(f);
            return -1;
        }
        char *r = NULL, *t = NULL;
        if (parse_line(plain, &r, &t, NULL) == 0 && r && !strcmp(r, role))
            last = idx;
        free(r);
        free(t);
        free(plain);
        idx++;
    }
    free(line);
    fclose(f);
    return last;
}

// Parse one line of our format:
//   {"role":"...","content":"...","ts":N[,"person":"..."][,"tool":"..."]}
// Optional metadata fields are accepted in any order after content. Older
// journals without them still parse; person/tool are returned as "" when
// requested.
static int parse_line_ex(const char *line, char **role, char **text,
                         long long *ts, char **person, char **tool) {
    if (role) *role = NULL;
    if (text) *text = NULL;
    if (ts) *ts = 0;
    if (person) *person = NULL;
    if (tool) *tool = NULL;
    if (!line) return -1;
    KlJsonCur obj = { line, line + strlen(line) };
    KlJsonCur v;
    char *r = NULL, *t = NULL, *pp = NULL, *tl = NULL;
    if (!kl_json_member(obj, "role", &v) || !(r = kl_json_str(&v)) ||
        !kl_json_member(obj, "content", &v) || !(t = kl_json_str(&v)))
        goto bad;
    long long stamp = 0;
    if (kl_json_member(obj, "ts", &v)) {
        stamp = kl_json_ll(v);
        if (stamp < 0) goto bad;
    }
    if (kl_json_member(obj, "person", &v)) {
        if (!(pp = kl_json_str(&v))) goto bad;
    } else {
        pp = strdup("");
        if (!pp) goto bad;
    }
    if (kl_json_member(obj, "tool", &v)) {
        if (!(tl = kl_json_str(&v))) goto bad;
    } else {
        tl = strdup("");
        if (!tl) goto bad;
    }
    if (role) *role = r; else free(r);
    if (text) *text = t; else free(t);
    if (ts) *ts = stamp;
    if (person) *person = pp; else free(pp);
    if (tool) *tool = tl; else free(tl);
    return 0;
bad:
    free(r); free(t); free(pp); free(tl);
    return -1;
}

static int parse_line(const char *line, char **role, char **text,
                      long long *ts) {
    return parse_line_ex(line, role, text, ts, NULL, NULL);
}

static int read_at_ex(FILE *f, const char *path, long off, char **role,
                      char **text, long long *ts, char **person,
                      char **tool) {
    char *line = NULL;
    size_t cap = 0;
    if (kl_file_seek(f, off, SEEK_SET) != 0) return -1;
    long got = kl_file_getline(&line, &cap, f);
    if (got < 0) { free(line); return -1; }
    char *plain = NULL;
    size_t plen = 0;
    if (decode_journal_line(path, line, (size_t)got, &plain, &plen, NULL) !=
        0) {
        free(plain);
        free(line);
        return -1;
    }
    int rc = parse_line_ex(plain, role, text, ts, person, tool);
    free(plain);
    free(line);
    return rc;
}

static int read_at(FILE *f, const char *path, long off, char **role,
                   char **text, long long *ts) {
    return read_at_ex(f, path, off, role, text, ts, NULL, NULL);
}

int slog_visible_back(const SessionLog *l, int back) {
    if (!l || !l->path || back < 0) return -1;
    if (l->remote) {
        char *req = cs_req_journal_back(l->path, back);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc == 0) {
            if (!ok) {
                free(reply);
                return -1;
            }
            long long idx = -1;
            cs_reply_ll_get(reply, "index", &idx);
            free(reply);
            return (int)idx;
        }
        free(reply);
        if (pc != 1 || slog_remote_to_local((SessionLog *)l) != 0) return -1;
    }
    if (l->n <= 0) return -1;
    FILE *f = fopen(l->path, "rb");
    if (!f) return -1;
    int cap = back + 1;
    int *ring = malloc(sizeof(int) * (size_t)cap);
    if (!ring) { fclose(f); return -1; }
    char *line = NULL;
    size_t lc = 0;
    long long seen = 0;
    int idx = 0, rc = -1;
    for (;;) {
        if (idx >= l->n) break;
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;
        char *plain = NULL;
        size_t plen = 0;
        if (decode_journal_line(l->path, line, (size_t)got, &plain, &plen,
                                NULL) != 0) {
            free(plain);
            break;
        }
        if (!line_is_internal(plain)) {
            ring[seen % cap] = idx;
            seen++;
        }
        free(plain);
        idx++;
    }
    free(line);
    fclose(f);
    if (seen > back)
        rc = ring[(seen - 1 - (long long)back) % cap];
    free(ring);
    return rc;
}

int slog_read_ts(SessionLog *l, int i, char **role, char **text,
                 long long *ts) {
    if (role) *role = NULL;
    if (text) *text = NULL;
    if (ts) *ts = 0;
    if (l && l->remote) {
        if (i < 0) return -1;
        char *req = cs_req_journal_index("journal_read", l->path, i);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc == 0) {
            if (!ok) {
                free(reply);
                return -1;
            }
            char *r = cs_reply_str(reply, "role");
            char *t = cs_reply_str(reply, "text");
            if (!r || !t) {
                free(r); free(t); free(reply);
                return -1;
            }
            long long stamp = 0;
            cs_reply_ll_get(reply, "ts", &stamp);
            if (role) *role = r; else free(r);
            if (text) *text = t; else free(t);
            if (ts) *ts = stamp;
            free(reply);
            return 0;
        }
        free(reply);
        if (pc != 1 || slog_remote_to_local(l) != 0) return -1;
    }
    if (!l || i < 0 || i >= l->n) return -1;
    FILE *f = fopen(l->path, "rb");
    if (!f) return -1;
    int rc = read_at(f, l->path, l->off[i], role, text, ts);
    fclose(f);
    return rc;
}

int slog_read(SessionLog *l, int i, char **role, char **text) {
    return slog_read_ts(l, i, role, text, NULL);
}

int slog_each(SessionLog *l, int from, int to, SlogVisit fn, void *ctx) {
    if (!l || !fn) return -1;
    if (l->remote) {
        if (from < 0) from = 0;
        int n = slog_count(l);
        if (to < 0 || to > n) to = n;
        if (from >= to) return 0;
        for (int i = from; i < to; i++) {
            char *role = NULL, *text = NULL;
            if (slog_read_ts(l, i, &role, &text, NULL) != 0) {
                free(role); free(text);
                return -1;
            }
            int stop = fn(ctx, role, text);
            free(role);
            free(text);
            if (stop) break;
        }
        return 0;
    }
    if (from < 0) from = 0;
    if (to < 0 || to > l->n) to = l->n;
    if (from >= to) return 0;
    FILE *f = fopen(l->path, "rb");
    if (!f) return -1;
    int rc = 0;
    for (int i = from; i < to; i++) {
        char *role = NULL, *text = NULL;
        if (read_at(f, l->path, l->off[i], &role, &text, NULL) != 0) {
            rc = -1;
            break;
        }
        int stop = fn(ctx, role, text);
        free(role);
        free(text);
        if (stop) break;
    }
    fclose(f);
    return rc;
}

// Stream records of the daemon-owned main journal over the socket. Returns 0
// on success, 1 when no daemon could be contacted (caller falls back to the
// direct file), -1 on a transport or daemon error.
static int slog_proxy_scan_ex(const char *path, SlogScanVisitEx fn, void *ctx) {
    char sock[PATH_MAX];
    if (chat_state_default_socket(NULL, sock, sizeof sock) != 0) return 1;
    char err[256] = "";
    KlSocket fd = KL_SOCKET_INVALID;
    if (kl_socket_local_connect(&fd, sock, 0, err, sizeof err) != 0)
        return 1;
    char *req = cs_req_journal_path("journal_scan", path);
    if (!req) {
        kl_socket_close(fd);
        return -1;
    }
    size_t rn = strlen(req);
    int wrc = cs_send_all(fd, req, rn, err, sizeof err);
    free(req);
    if (wrc != 0) {
        kl_socket_close(fd);
        return -1;
    }
    CsLineReader r;
    cs_reader_init(&r);
    int rc = 0;
    for (;;) {
        char *line = NULL;
        int rr = cs_read_line(fd, &r, &line, 30000, err, sizeof err);
        if (rr != 1) {
            free(line);
            rc = -1;
            break;
        }
        if (!cs_reply_ok(line)) {
            if (cs_reply_bool(line, "not_owner", 0)) rc = 1;
            else rc = -1;
            free(line);
            break;
        }
        if (cs_reply_bool(line, "done", 0)) {
            free(line);
            break;
        }
        long long idx = 0, ts = 0, off = 0;
        if (!cs_reply_ll_get(line, "index", &idx) ||
            !cs_reply_ll_get(line, "ts", &ts) ||
            !cs_reply_ll_get(line, "off", &off) || idx < 0 ||
            idx > INT_MAX || off < 0) {
            free(line);
            rc = -1;
            break;
        }
        char *role = cs_reply_str(line, "role");
        char *text = cs_reply_str(line, "text");
        char *person = cs_reply_str(line, "person");
        char *tool = cs_reply_str(line, "tool");
        if (!role || !text || !person || !tool) {
            free(role); free(text); free(person); free(tool);
            free(line);
            rc = -1;
            break;
        }
        int stop = fn(ctx, (int)idx, role, text, ts, off, person, tool);
        free(role); free(text); free(person); free(tool);
        free(line);
        if (stop) break;
    }
    cs_reader_free(&r);
    kl_socket_close(fd);
    return rc;
}

typedef struct {
    SlogScanVisit fn;
    void *ctx;
} ScanNoEx;

static int scan_noex_visit(void *v, int index, const char *role,
                           const char *text, long long ts, long long off,
                           const char *person, const char *tool) {
    ScanNoEx *w = v;
    (void)person;
    (void)tool;
    return w->fn(w->ctx, index, role, text, ts, off);
}

int slog_scan_file_ex(const char *path, SlogScanVisitEx fn, void *ctx) {
    if (!path || !*path || !fn) return -1;
    if (slog_proxy_path(path)) {
        int prc = slog_proxy_scan_ex(path, fn, ctx);
        if (prc != 1) return prc;
    }
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char *line = NULL;
    size_t lc = 0;
    int idx = 0, rc = 0;
    for (;;) {
        long long at = kl_file_tell(f);
        if (at < 0 || at > LONG_MAX) { rc = -1; break; }
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;   // torn final line: not a record
        char *plain = NULL;
        size_t plen = 0;
        if (decode_journal_line(path, line, (size_t)got, &plain, &plen,
                                NULL) != 0) {
            free(plain);
            rc = -1;
            break;
        }
        char *role = NULL, *text = NULL, *person = NULL, *tool = NULL;
        long long ts = 0;
        int ok = parse_line_ex(plain, &role, &text, &ts, &person, &tool) == 0;
        free(plain);
        int stop = 0;
        if (ok)
            stop = fn(ctx, idx, role, text, ts, (long long)at,
                      person ? person : "", tool ? tool : "");
        free(role);
        free(text);
        free(person);
        free(tool);
        idx++;
        if (stop) break;
    }
    free(line);
    fclose(f);
    return rc;
}

int slog_scan_file(const char *path, SlogScanVisit fn, void *ctx) {
    if (!path || !*path || !fn) return -1;
    if (slog_proxy_path(path)) {
        ScanNoEx w;
        w.fn = fn;
        w.ctx = ctx;
        int prc = slog_proxy_scan_ex(path, scan_noex_visit, &w);
        if (prc != 1) return prc;
    }
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char *line = NULL;
    size_t lc = 0;
    int idx = 0, rc = 0;
    for (;;) {
        long long at = kl_file_tell(f);
        if (at < 0 || at > LONG_MAX) { rc = -1; break; }
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;
        char *plain = NULL;
        size_t plen = 0;
        if (decode_journal_line(path, line, (size_t)got, &plain, &plen,
                                NULL) != 0) {
            free(plain);
            rc = -1;
            break;
        }
        char *role = NULL, *text = NULL;
        long long ts = 0;
        int ok = parse_line(plain, &role, &text, &ts) == 0;
        free(plain);
        int stop = 0;
        if (ok) stop = fn(ctx, idx, role, text, ts, (long long)at);
        free(role);
        free(text);
        idx++;
        if (stop) break;
    }
    free(line);
    fclose(f);
    return rc;
}

int slog_read_offset_ex(const char *path, long long off, char **role,
                        char **text, long long *ts, char **person,
                        char **tool) {
    if (role) *role = NULL;
    if (text) *text = NULL;
    if (ts) *ts = 0;
    if (person) *person = NULL;
    if (tool) *tool = NULL;
    if (!path || !*path || off < 0 || off > LONG_MAX) return -1;
    if (slog_proxy_path(path)) {
        char *req = cs_req_journal_offset(path, off);
        if (!req) return -1;
        char *reply = NULL;
        int ok = 0;
        int pc = slog_proxy_call(req, &reply, &ok);
        free(req);
        if (pc == 0) {
            if (!ok) {
                free(reply);
                return -1;
            }
            char *r = cs_reply_str(reply, "role");
            char *t = cs_reply_str(reply, "text");
            char *pp = cs_reply_str(reply, "person");
            char *tl = cs_reply_str(reply, "tool");
            long long stamp = 0;
            int have_ts = cs_reply_ll_get(reply, "ts", &stamp);
            free(reply);
            if (!r || !t) {
                free(r); free(t); free(pp); free(tl);
                return -1;
            }
            if (!pp && !(pp = strdup(""))) {
                free(r); free(t); free(tl);
                return -1;
            }
            if (!tl && !(tl = strdup(""))) {
                free(r); free(t); free(pp);
                return -1;
            }
            if (role) *role = r; else free(r);
            if (text) *text = t; else free(t);
            if (ts) *ts = have_ts ? stamp : 0;
            if (person) *person = pp; else free(pp);
            if (tool) *tool = tl; else free(tl);
            return 0;
        }
        free(reply);
        if (pc != 1) return -1;
        /* daemon unavailable: fall back to the direct file path below */
    }
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    int rc = read_at_ex(f, path, (long)off, role, text, ts, person, tool);
    fclose(f);
    return rc;
}

int slog_read_offset(const char *path, long long off, char **role,
                     char **text, long long *ts) {
    return slog_read_offset_ex(path, off, role, text, ts, NULL, NULL);
}

// ---- plaintext <-> at-rest conversion -------------------------------------

static int name_has_suffix(const char *name, const char *suffix) {
    if (!name || !suffix) return 0;
    size_t a = strlen(name), b = strlen(suffix);
    return a >= b && !strcmp(name + a - b, suffix);
}

static int convert_journal_file(const char *path, int encrypt, int *changed,
                                char *err, size_t cap) {
    if (changed) *changed = 0;
    if (err && cap) err[0] = 0;
    char *tpl = NULL;
    size_t tpl_len = 0;
    if (encrypt && find_journal_template(path, &tpl, &tpl_len) != 0) {
        if (err && cap)
            snprintf(err, cap, "%s: cannot decrypt existing journal", path);
        free(tpl);
        return -1;
    }
    FILE *in = fopen(path, "rb");
    if (!in) {
        free(tpl);
        if (err && cap) snprintf(err, cap, "%s: cannot open", path);
        return -1;
    }
    char tmp[PATH_MAX + 48];
    if (snprintf(tmp, sizeof tmp, "%s.atrest.%ld.tmp", path,
                 (long)kl_process_id()) >= (int)sizeof tmp) {
        fclose(in);
        free(tpl);
        if (err && cap) snprintf(err, cap, "%s: path too long", path);
        return -1;
    }
    FILE *out = fopen(tmp, "wb");
    if (!out) {
        fclose(in);
        free(tpl);
        if (err && cap) snprintf(err, cap, "%s: cannot create temp file", path);
        return -1;
    }
    (void)kl_file_chmod(tmp, 0600);
    int rc = 0, did_change = 0;
    char *line = NULL;
    size_t lc = 0;
    for (;;) {
        long got = kl_file_getline(&line, &lc, in);
        if (got < 0) break;
        if (got == 0) continue;
        if (line[got - 1] != '\n') break;   // torn tail is dropped
        char *plain = NULL;
        size_t plen = 0;
        int was = 0;
        char derr[256] = "";
        if (kl_atrest_line_decode(path, line, (size_t)got, &plain, &plen,
                                  &was, derr, sizeof derr) != 0) {
            if (err && cap) snprintf(err, cap, "%s: %s", path, derr);
            rc = -1;
            break;
        }
        size_t wlen = plen;
        if (!was) {
            while (wlen && (plain[wlen - 1] == '\n' ||
                            plain[wlen - 1] == '\r'))
                wlen--;
        }
        if (encrypt && !was) {
            char *enc = NULL;
            size_t enc_len = 0;
            if (kl_atrest_line_encrypt(path, tpl, tpl_len, plain, wlen,
                                       &enc, &enc_len, derr, sizeof derr) != 0) {
                if (err && cap) snprintf(err, cap, "%s: %s", path, derr);
                free(enc);
                free(plain);
                rc = -1;
                break;
            }
            if (!tpl) capture_template(enc, enc_len, &tpl, &tpl_len);
            if (fwrite(enc, 1, enc_len, out) != enc_len) {
                if (err && cap) snprintf(err, cap, "%s: write failed", path);
                free(enc);
                free(plain);
                rc = -1;
                break;
            }
            free(enc);
            did_change = 1;
        } else if (!encrypt && was) {
            if (fwrite(plain, 1, plen, out) != plen ||
                fputc('\n', out) == EOF) {
                if (err && cap) snprintf(err, cap, "%s: write failed", path);
                free(plain);
                rc = -1;
                break;
            }
            did_change = 1;
        } else {
            if (fwrite(line, 1, (size_t)got, out) != (size_t)got) {
                if (err && cap) snprintf(err, cap, "%s: write failed", path);
                free(plain);
                rc = -1;
                break;
            }
            if (encrypt && was && !tpl)
                capture_template(line, (size_t)got, &tpl, &tpl_len);
        }
        free(plain);
    }
    free(line);
    free(tpl);
    if (fclose(in) != 0 && rc == 0) rc = -1;
    if (fclose(out) != 0 && rc == 0) rc = -1;
    if (rc == 0 && !did_change) {
        kl_file_remove(tmp, NULL, 0);
        return 0;
    }
    if (rc == 0) {
        (void)kl_file_chmod(tmp, 0600);
        if (kl_file_rename(tmp, path) != 0) rc = -1;
    }
    if (rc != 0) {
        kl_file_remove(tmp, NULL, 0);
        if (err && cap && !err[0]) snprintf(err, cap, "%s: rename failed", path);
        return -1;
    }
    if (changed) *changed = did_change;
    return 0;
}

static int convert_store_file(const char *path, size_t max, int encrypt,
                              int *changed, char *err, size_t cap) {
    int c = 0;
    char e[256] = "";
    if (kl_atrest_convert_file(path, encrypt, max, &c, e, sizeof e) != 0) {
        if (err && cap)
            snprintf(err, cap, "%s: %s", path, e[0] ? e : "conversion failed");
        return -1;
    }
    if (changed) *changed = c;
    return 0;
}

static int convert_named_file(const char *dir, const char *name, int encrypt,
                              int *changed, char *err, size_t cap) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", dir, name) >= (int)sizeof path) {
        if (err && cap) snprintf(err, cap, "session path too long");
        return -1;
    }
    int c = 0;
    int rc;
    if (name_has_suffix(name, ".jsonl"))
        rc = convert_journal_file(path, encrypt, &c, err, cap);
    else if (name_has_suffix(name, ".kv"))
        rc = convert_store_file(path, 512u << 20, encrypt, &c, err, cap);
    else
        rc = convert_store_file(path, 64u << 20, encrypt, &c, err, cap);
    if (rc != 0) return -1;
    if (c && changed) (*changed)++;
    return 0;
}

int slog_convert_atrest(int encrypt, int *changed, char *err, size_t cap) {
    if (changed) *changed = 0;
    if (err && cap) err[0] = 0;
    char dir[PATH_MAX];
    if (slog_default_dir(dir, sizeof dir) == 0 && kl_file_exists(dir)) {
        KlDirList list;
        char lerr[128] = "";
        if (kl_dir_list(dir, NULL, 1, &list, lerr, sizeof lerr) != 0) {
            if (err && cap)
                snprintf(err, cap, "%s: %s", dir,
                         lerr[0] ? lerr : "cannot list directory");
            return -1;
        }
        for (size_t i = 0; i < list.count; i++) {
            const char *name = list.names[i];
            int relevant = name_has_suffix(name, ".jsonl") ||
                           name_has_suffix(name, ".summary") ||
                           name_has_suffix(name, ".meta") ||
                           name_has_suffix(name, ".queue") ||
                           name_has_suffix(name, ".park") ||
                           name_has_suffix(name, ".allow") ||
                           name_has_suffix(name, ".deny") ||
                           name_has_suffix(name, ".kv") ||
                           !strcmp(name, "tabs.state");
            if (!relevant) continue;
            if (convert_named_file(dir, name, encrypt, changed, err, cap) != 0) {
                kl_dir_list_free(&list);
                return -1;
            }
        }
        kl_dir_list_free(&list);
    }
    char mainp[PATH_MAX];
    if (slog_main_path(mainp, sizeof mainp) == 0 && kl_file_exists(mainp)) {
        int c = 0;
        if (convert_journal_file(mainp, encrypt, &c, err, cap) != 0)
            return -1;
        if (c && changed) (*changed)++;
        static const char *const side[] = {
            ".summary", ".meta", ".queue", ".park", ".allow", ".deny", ".kv",
        };
        for (size_t i = 0; i < sizeof side / sizeof side[0]; i++) {
            char sp[PATH_MAX];
            if (snprintf(sp, sizeof sp, "%s%s", mainp, side[i]) >=
                (int)sizeof sp)
                continue;
            if (!kl_file_exists(sp)) continue;
            int sc = 0;
            size_t max = !strcmp(side[i], ".kv") ? (512u << 20) : (64u << 20);
            if (convert_store_file(sp, max, encrypt, &sc, err, cap) != 0)
                return -1;
            if (sc && changed) (*changed)++;
        }
    }
    return 0;
}
