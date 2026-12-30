// session_tabs.c — persisted session tabs, queues, parked approvals and the
// background session runtime launcher. See include/session_tabs.h.
#define _GNU_SOURCE
#include "kl_platform.h"
#include "session_tabs.h"
#include "session_log.h"
#include "kl_crypto.h"
#include "kl_util.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- small helpers ---------------------------------------------------------

static int suffix_path(const char *journal, const char *suffix,
                       char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    out[0] = 0;
    if (!journal || !*journal || !suffix) return -1;
    int n = snprintf(out, cap, "%s%s", journal, suffix);
    return n < 0 || (size_t)n >= cap ? -1 : 0;
}

// Same escaping as the chat worker's queue writer: one escaped line per item.
static int esc_add(KlBuf *b, const char *s) {
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        if (*p == '\\') {
            if (kl_buf_s(b, "\\\\") != 0) return -1;
        } else if (*p == '\n') {
            if (kl_buf_s(b, "\\n") != 0) return -1;
        } else if (*p == '\r') {
            if (kl_buf_s(b, "\\r") != 0) return -1;
        } else if (kl_buf_c(b, (char)*p) != 0) {
            return -1;
        }
    }
    return kl_buf_c(b, '\n');
}

// Split the next line out of an in-memory sidecar (without CR/LF).
static int mem_next_line(char **pp, char *end, char **line_out) {
    if (line_out) *line_out = NULL;
    if (!pp || !*pp || *pp >= end) return 0;
    char *s = *pp;
    char *nl = memchr(s, '\n', (size_t)(end - s));
    char *e = nl ? nl : end;
    *pp = nl ? nl + 1 : end;
    while (e > s && e[-1] == '\r') e--;
    size_t n = (size_t)(e - s);
    char *line = malloc(n + 1);
    if (!line) return -1;
    if (n) memcpy(line, s, n);
    line[n] = 0;
    if (line_out) *line_out = line;
    else free(line);
    return 1;
}

static char *esc_get(const char *line) {
    size_t n = line ? strlen(line) : 0;
    char *out = malloc(n + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (line[i] == '\\' && i + 1 < n) {
            char e = line[++i];
            if (e == 'n') out[o++] = '\n';
            else if (e == 'r') out[o++] = '\r';
            else out[o++] = e;
        } else out[o++] = line[i];
    }
    out[o] = 0;
    return out;
}

static void lines_free(char **v, int n) {
    if (!v) return;
    for (int i = 0; i < n; i++) free(v[i]);
    free(v);
}

static int lines_write(const char *path, char *const *v, int n) {
    if (!path || !*path) return -1;
    if (n <= 0) {
        if (kl_file_remove(path, NULL, 0) != 0) return -1;
        return 0;
    }
    KlBuf b = {0};
    int bad = 0;
    for (int i = 0; i < n && !bad; i++)
        if (esc_add(&b, v[i]) != 0) bad = 1;
    int rc = -1;
    if (!bad)
        rc = kl_atrest_write_file(path, b.p ? b.p : "", b.n, 0600, 0, NULL, 0);
    kl_buf_free(&b);
    return rc;
}

// ---- tab registry ----------------------------------------------------------

int session_tabs_dir(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    const char *d = getenv("KEPLER_TABS_DIR");
    if (d && *d) {
        if (snprintf(out, cap, "%s", d) >= (int)cap) return -1;
        return 0;
    }
    return slog_default_dir(out, cap);
}

int session_tabs_file(char *out, size_t cap) {
    char dir[PATH_MAX];
    if (session_tabs_dir(dir, sizeof dir) != 0) return -1;
    if (snprintf(out, cap, "%s/tabs.state", dir) >= (int)cap) return -1;
    return 0;
}

int session_tabs_find(const SessionTabSet *s, const char *path) {
    if (!s || !path || !*path) return -1;
    for (int i = 0; i < s->n; i++)
        if (!strcmp(s->tab[i].path, path)) return i;
    return -1;
}

void session_tabs_set_active(SessionTabSet *s, int idx) {
    if (!s) return;
    if (idx < 0 || idx >= s->n) return;
    s->active = idx;
}

int session_tabs_open(SessionTabSet *s, const char *path) {
    if (!s || !path || !*path) return -1;
    int i = session_tabs_find(s, path);
    if (i >= 0) { s->active = i; return 0; }
    if (s->n >= SESSION_TABS_MAX) return -1;
    if (snprintf(s->tab[s->n].path, sizeof s->tab[s->n].path, "%s", path) >=
        (int)sizeof s->tab[s->n].path) return -1;
    s->active = s->n;
    s->n++;
    return 0;
}

int session_tabs_close(SessionTabSet *s, int idx) {
    if (!s || idx < 0 || idx >= s->n) return -1;
    if (idx + 1 < s->n)
        memmove(&s->tab[idx], &s->tab[idx + 1],
                sizeof s->tab[0] * (size_t)(s->n - idx - 1));
    s->n--;
    if (s->n == 0) s->active = -1;
    else if (s->active == idx) s->active = idx < s->n ? idx : s->n - 1;
    else if (s->active > idx) s->active--;
    return 0;
}

int session_tabs_save(const SessionTabSet *s) {
    if (!s) return -1;
    char file[PATH_MAX], dir[PATH_MAX];
    if (session_tabs_file(file, sizeof file) != 0 ||
        session_tabs_dir(dir, sizeof dir) != 0) return -1;
    if (s->n > 0) kl_mkdir_p(dir);
    int active = s->active;
    if (s->n <= 0) active = -1;
    else if (active < 0 || active >= s->n) active = 0;
    KlBuf b = {0};
    int bad = kl_buf_addf(&b, "version=1\nactive=%d\n", active + 1) != 0;
    for (int i = 0; i < s->n && !bad; i++) {
        if (kl_buf_s(&b, "tab=") != 0 || esc_add(&b, s->tab[i].path) != 0)
            bad = 1;
    }
    int rc = -1;
    if (!bad)
        rc = kl_atrest_write_file(file, b.p ? b.p : "", b.n, 0600, 0,
                                  NULL, 0);
    kl_buf_free(&b);
    return rc;
}

int session_tabs_load(SessionTabSet *s) {
    if (!s) return -1;
    memset(s, 0, sizeof *s);
    s->active = -1;
    char file[PATH_MAX];
    if (session_tabs_file(file, sizeof file) != 0) return -1;
    char *raw = NULL;
    size_t rlen = 0;
    int rrc = kl_atrest_read_file(file, 4u << 20, 0, &raw, &rlen, NULL, 0);
    if (rrc == -2) return 0;
    if (rrc != 0) return 0;
    char *cur = raw;
    char *end = raw + rlen;
    char *line = NULL;
    int active = 0;
    while (mem_next_line(&cur, end, &line) > 0) {
        if (!line[0] || line[0] == '#') { free(line); continue; }
        if (!strncmp(line, "active=", 7)) {
            active = atoi(line + 7);
        } else if (!strncmp(line, "tab=", 4)) {
            char *p = esc_get(line + 4);
            if (p) {
                if (s->n < SESSION_TABS_MAX &&
                    strlen(p) < sizeof s->tab[0].path)
                    snprintf(s->tab[s->n++].path, sizeof s->tab[0].path,
                             "%s", p);
                free(p);
            }
        }
        free(line);
        line = NULL;
    }
    free(line);
    free(raw);
    if (s->n > 0)
        s->active = active >= 1 && active <= s->n ? active - 1 : 0;
    else
        s->active = -1;
    return 0;
}

// Fallback label when a journal has no user text yet: a readable timestamp
// for normal chat-YYYYMMDD-HHMMSS-* names, or the old suffix for test/legacy
// filenames.
static void tab_label(const char *path, char *out, size_t cap) {
    const char *b = path ? strrchr(path, '/') : NULL;
    b = b ? b + 1 : (path ? path : "");
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, sc = 0;
    if (sscanf(b, "chat-%4d%2d%2d-%2d%2d%2d-", &y, &mo, &d, &h, &mi, &sc) == 6 &&
        y >= 2000 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31 &&
        h >= 0 && h <= 23 && mi >= 0 && mi <= 59) {
        snprintf(out, cap, "%02d.%02d %02d:%02d", d, mo, h, mi);
        return;
    }
    if (!strncmp(b, "chat-", 5)) b += 5;
    size_t n = strlen(b);
    if (n > 6 && !strcmp(b + n - 6, ".jsonl")) n -= 6;
    if (n > 8) { b += n - 8; n = 8; }
    snprintf(out, cap, "%.*s", (int)n, b);
}

// Read the first visible record of a journal and turn a user message into a
// short one-line tab label. Only the leading records are read (skipping bare
// compact/reset boundaries), never the whole journal.
static int tab_first_user(const char *path, char *out, size_t cap) {
    if (!path || !*path || cap == 0) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    char *line = NULL;
    size_t lc = 0;
    char *sel = NULL;
    for (int i = 0; i < 8; i++) {
        long got = kl_file_getline(&line, &lc, f);
        if (got < 0) break;
        if (got == 0) continue;
        char *plain = NULL;
        size_t plen = 0;
        if (kl_atrest_line_decode(path, line, (size_t)got, &plain, &plen,
                                  NULL, NULL, 0) != 0) {
            free(plain);
            break;
        }
        if (strstr(plain, "\"role\":\"compact\"") ||
            strstr(plain, "\"role\":\"reset\"")) {
            free(plain);
            continue;
        }
        if (strstr(plain, "\"role\":\"user\""))
            sel = plain;
        else
            free(plain);
        break;
    }
    free(line);
    fclose(f);
    if (!sel) return -1;
    const char *p = strstr(sel, "\"content\":\"");
    if (!p) { free(sel); return -1; }
    p += strlen("\"content\":\"");
    // Copy up to the closing JSON quote, decoding the common escapes.
    char raw[512];
    size_t rn = 0;
    while (*p && *p != '"' && rn + 1 < sizeof raw) {
        unsigned char c = (unsigned char)*p++;
        if (c != '\\' || !*p) { raw[rn++] = (char)c; continue; }
        char e = *p++;
        if (e == 'n' || e == 'r' || e == 't') raw[rn++] = ' ';
        else if (e == 'u') {
            unsigned cp = 0;
            int k = 0;
            for (; k < 4 && *p; k++) {
                unsigned char d = (unsigned char)*p;
                if (d >= '0' && d <= '9') cp = cp * 16 + (unsigned)(d - '0');
                else if (d >= 'a' && d <= 'f') cp = cp * 16 + (unsigned)(d - 'a' + 10);
                else if (d >= 'A' && d <= 'F') cp = cp * 16 + (unsigned)(d - 'A' + 10);
                else break;
                p++;
            }
            if (k < 4) continue;
            if (cp < 0x80 && rn + 1 < sizeof raw) raw[rn++] = (char)cp;
            else if (cp < 0x800 && rn + 2 < sizeof raw) {
                raw[rn++] = (char)(0xC0 | (cp >> 6));
                raw[rn++] = (char)(0x80 | (cp & 0x3F));
            } else if (rn + 3 < sizeof raw) {
                raw[rn++] = (char)(0xE0 | (cp >> 12));
                raw[rn++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                raw[rn++] = (char)(0x80 | (cp & 0x3F));
            }
        } else {
            raw[rn++] = e;
        }
    }
    free(sel);
    raw[rn] = 0;
    // Collapse whitespace and cap at 16 display characters with an ellipsis.
    size_t o = 0;
    int chars = 0, pending_space = 0;
    for (const unsigned char *q = (const unsigned char *)raw; *q; ) {
        unsigned char c = *q;
        if (c <= ' ' || c == 0xC2) {   // ASCII whitespace or NBSP lead byte
            if (c == 0xC2 && q[1] == 0xA0) q++;
            pending_space = o > 0;
            q++;
            continue;
        }
        size_t n = (c & 0x80) == 0 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : 4;
        size_t avail = 1;
        while (avail < n && q[avail]) avail++;
        if (chars >= 16) {
            if (o + 3 < cap) { memcpy(out + o, "\xe2\x80\xa6", 3); o += 3; }
            break;
        }
        if (pending_space) {
            if (o + 1 < cap) out[o++] = ' ';
            pending_space = 0;
        }
        if (o + avail >= cap) break;
        memcpy(out + o, q, avail);
        o += avail;
        q += avail;
        chars++;
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = 0;
    return o > 0 ? 0 : -1;
}

void session_tabs_refresh_labels(SessionTabSet *s) {
    if (!s) return;
    for (int i = 0; i < s->n; i++) {
        if (s->tab[i].label[0]) continue;
        char label[sizeof s->tab[i].label];
        if (tab_first_user(s->tab[i].path, label, sizeof label) == 0)
            snprintf(s->tab[i].label, sizeof s->tab[i].label, "%s", label);
    }
}

void session_tabs_bar(const SessionTabSet *s, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!s || s->n <= 0) return;
    size_t used = 0;
    for (int i = 0; i < s->n && used + 24 < cap; i++) {
        char fallback[24], flags[8] = "";
        tab_label(s->tab[i].path, fallback, sizeof fallback);
        const char *label = s->tab[i].label[0] ? s->tab[i].label : fallback;
        const char *p = s->tab[i].path;
        int f = 0;
        if (i == s->active) flags[f++] = '*';
        if (session_park_pending(p)) flags[f++] = '!';
        else if (session_queue_count(p) > 0) flags[f++] = '+';
        flags[f] = 0;
        used += (size_t)snprintf(out + used, cap - used, "%s%d:%s%s",
                                 i ? " " : "", i + 1, label, flags);
    }
}

// ---- per-session queue -----------------------------------------------------

int session_queue_path(const char *journal, char *out, size_t cap) {
    return suffix_path(journal, ".queue", out, cap);
}

// Load every escaped line of `path`. Missing file is an empty queue.
static int load_vec(const char *path, char ***out, int *count) {
    if (out) *out = NULL;
    if (count) *count = 0;
    if (!path || !*path) return 0;
    char *raw = NULL;
    size_t rlen = 0;
    int rrc = kl_atrest_read_file(path, 16u << 20, 0, &raw, &rlen, NULL, 0);
    if (rrc == -2) return 0;
    if (rrc != 0) return -1;
    char **v = NULL;
    int n = 0, cap = 0;
    int bad = 0;
    char *cur = raw;
    char *end = raw + rlen;
    char *line = NULL;
    while (mem_next_line(&cur, end, &line) > 0) {
        if (!line[0]) { free(line); line = NULL; continue; }
        char *s = esc_get(line);
        free(line);
        line = NULL;
        if (!s) { bad = 1; break; }
        if (n == cap) {
            int nc = cap ? cap * 2 : 8;
            char **nv = realloc(v, sizeof *nv * (size_t)nc);
            if (!nv) { free(s); bad = 1; break; }
            v = nv;
            cap = nc;
        }
        v[n++] = s;
    }
    free(line);
    free(raw);
    if (bad) {
        for (int i = 0; i < n; i++) free(v[i]);
        free(v);
        return -1;
    }
    if (out) *out = v;
    else lines_free(v, n);
    if (count) *count = n;
    return 0;
}

int session_queue_count(const char *journal) {
    char path[PATH_MAX];
    if (session_queue_path(journal, path, sizeof path) != 0) return -1;
    int n = 0;
    if (load_vec(path, NULL, &n) != 0) return -1;
    return n;
}

int session_queue_peek(const char *journal, char **msg) {
    if (!msg) return -1;
    *msg = NULL;
    char path[PATH_MAX];
    if (session_queue_path(journal, path, sizeof path) != 0) return -1;
    char **v = NULL;
    int n = 0;
    if (load_vec(path, &v, &n) != 0) return -1;
    if (n <= 0) { lines_free(v, n); return 0; }
    *msg = strdup(v[0]);
    lines_free(v, n);
    return *msg ? 1 : -1;
}

int session_queue_pop(const char *journal, char **msg) {
    if (!msg) return -1;
    *msg = NULL;
    char path[PATH_MAX];
    if (session_queue_path(journal, path, sizeof path) != 0) return -1;
    char **v = NULL;
    int n = 0;
    if (load_vec(path, &v, &n) != 0) return -1;
    if (n <= 0) { lines_free(v, n); return 0; }
    *msg = strdup(v[0]);
    if (!*msg) { lines_free(v, n); return -1; }
    if (lines_write(path, v + 1, n - 1) != 0) {
        free(*msg);
        *msg = NULL;
        lines_free(v, n);
        return -1;
    }
    lines_free(v, n);
    return 1;
}

static int queue_push(const char *journal, const char *msg, int front) {
    if (!msg) return -1;
    char path[PATH_MAX];
    if (session_queue_path(journal, path, sizeof path) != 0) return -1;
    char **v = NULL;
    int n = 0;
    if (load_vec(path, &v, &n) != 0) return -1;
    char **nv = malloc(sizeof *nv * (size_t)(n + 1));
    if (!nv) { lines_free(v, n); return -1; }
    char *copy = strdup(msg);
    if (!copy) { free(nv); lines_free(v, n); return -1; }
    if (front) {
        nv[0] = copy;
        for (int i = 0; i < n; i++) nv[i + 1] = v[i];
    } else {
        for (int i = 0; i < n; i++) nv[i] = v[i];
        nv[n] = copy;
    }
    int rc = lines_write(path, nv, n + 1);
    for (int i = 0; i < n + 1; i++) free(nv[i]);
    free(nv);
    free(v);
    return rc;
}

int session_queue_push_front(const char *journal, const char *msg) {
    return queue_push(journal, msg, 1);
}

int session_queue_push_back(const char *journal, const char *msg) {
    return queue_push(journal, msg, 0);
}

int session_queue_drop_front(const char *journal, const char *match) {
    char path[PATH_MAX];
    if (session_queue_path(journal, path, sizeof path) != 0) return 0;
    char **v = NULL;
    int n = 0;
    if (load_vec(path, &v, &n) != 0) return 0;
    if (n <= 0) { lines_free(v, n); return 0; }
    int idx = -1;
    if (!match || !*match) idx = 0;
    else {
        for (int i = 0; i < n; i++)
            if (!strcmp(v[i], match)) { idx = i; break; }
    }
    if (idx < 0) { lines_free(v, n); return 0; }
    free(v[idx]);
    for (int i = idx + 1; i < n; i++) v[i - 1] = v[i];
    int nn = n - 1;
    int rc = lines_write(path, v, nn);
    lines_free(v, nn);
    return rc == 0 ? 1 : 0;
}

// ---- parked approval -------------------------------------------------------

int session_park_path(const char *journal, char *out, size_t cap) {
    return suffix_path(journal, ".park", out, cap);
}

static int allow_path(const char *journal, char *out, size_t cap) {
    return suffix_path(journal, ".allow", out, cap);
}

int session_park_pending(const char *journal) {
    char path[PATH_MAX];
    if (session_park_path(journal, path, sizeof path) != 0) return 0;
    KlFileInfo fi;
    return kl_file_info(path, &fi) == 0 && fi.regular && fi.size > 0;
}

int session_park_save(const char *journal, const SessionPark *p) {
    if (!p || !p->tool[0]) return -1;
    char path[PATH_MAX];
    if (session_park_path(journal, path, sizeof path) != 0) return -1;
    KlBuf b = {0};
    int bad = kl_buf_s(&b, "tool=") || esc_add(&b, p->tool) ||
              kl_buf_s(&b, "args=") || esc_add(&b, p->args) ||
              kl_buf_s(&b, "message=") || esc_add(&b, p->message) ||
              kl_buf_s(&b, "call_id=") || esc_add(&b, p->call_id) ||
              kl_buf_s(&b, "hash=") || esc_add(&b, p->hash) ||
              kl_buf_addf(&b, "since=%lld\n", p->since);
    int rc = -1;
    if (!bad)
        rc = kl_atrest_write_file(path, b.p ? b.p : "", b.n, 0600, 0,
                                  NULL, 0);
    kl_buf_free(&b);
    return rc;
}

int session_park_load(const char *journal, SessionPark *p) {
    if (!p) return -1;
    memset(p, 0, sizeof *p);
    char path[PATH_MAX];
    if (session_park_path(journal, path, sizeof path) != 0) return -1;
    char *raw = NULL;
    size_t rlen = 0;
    if (kl_atrest_read_file(path, 4u << 20, 0, &raw, &rlen, NULL, 0) != 0)
        return 0;
    char *cur = raw;
    char *end = raw + rlen;
    char *line = NULL;
    while (mem_next_line(&cur, end, &line) > 0) {
        const char *v = NULL;
        int field = 0;
        if (!strncmp(line, "tool=", 5)) { v = line + 5; field = 1; }
        else if (!strncmp(line, "args=", 5)) { v = line + 5; field = 2; }
        else if (!strncmp(line, "message=", 8)) { v = line + 8; field = 3; }
        else if (!strncmp(line, "call_id=", 8)) { v = line + 8; field = 4; }
        else if (!strncmp(line, "hash=", 5)) { v = line + 5; field = 5; }
        else if (!strncmp(line, "since=", 6)) {
            p->since = atoll(line + 6);
            free(line);
            line = NULL;
            continue;
        } else {
            free(line);
            line = NULL;
            continue;
        }
        char *s = esc_get(v);
        if (s) {
            if (field == 1) snprintf(p->tool, sizeof p->tool, "%s", s);
            else if (field == 2) snprintf(p->args, sizeof p->args, "%s", s);
            else if (field == 3) snprintf(p->message, sizeof p->message, "%s", s);
            else if (field == 4) snprintf(p->call_id, sizeof p->call_id, "%s", s);
            else snprintf(p->hash, sizeof p->hash, "%s", s);
            free(s);
        }
        free(line);
        line = NULL;
    }
    free(line);
    free(raw);
    return p->tool[0] ? 1 : 0;
}

int session_park_clear(const char *journal) {
    char path[PATH_MAX];
    if (session_park_path(journal, path, sizeof path) != 0) return -1;
    if (kl_file_remove(path, NULL, 0) != 0) return -1;
    return 0;
}

int session_allow_pending(const char *journal) {
    char path[PATH_MAX];
    if (allow_path(journal, path, sizeof path) != 0) return 0;
    KlFileInfo fi;
    return kl_file_info(path, &fi) == 0 && fi.regular && fi.size > 0;
}

int session_allow_clear(const char *journal) {
    char path[PATH_MAX];
    if (allow_path(journal, path, sizeof path) != 0) return -1;
    if (kl_file_remove(path, NULL, 0) != 0) return -1;
    return 0;
}

int session_park_approve(const char *journal) {
    SessionPark p;
    if (session_park_load(journal, &p) != 1) return 0;
    char path[PATH_MAX];
    if (allow_path(journal, path, sizeof path) != 0) return -1;
    KlBuf b = {0};
    int bad = kl_buf_s(&b, "tool=") || esc_add(&b, p.tool);
    if (!bad && p.hash[0])
        bad = kl_buf_s(&b, "hash=") || esc_add(&b, p.hash);
    if (!bad && p.call_id[0])
        bad = kl_buf_s(&b, "call_id=") || esc_add(&b, p.call_id);
    int rc = -1;
    if (!bad)
        rc = kl_atrest_write_file(path, b.p ? b.p : "", b.n, 0600, 0,
                                  NULL, 0);
    kl_buf_free(&b);
    if (rc != 0) return -1;
    session_park_clear(journal);
    return 1;
}

int session_park_deny(const char *journal) {
    SessionPark p;
    int had = session_park_load(journal, &p) == 1;
    int removed = 0;
    if (had) {
        removed = session_queue_drop_front(journal,
                                           p.message[0] ? p.message : NULL);
        if (p.hash[0]) session_deny_add(journal, p.hash);
    }
    session_park_clear(journal);
    session_allow_clear(journal);
    return had || removed;
}

int session_allow_take(const char *journal, char *tool, size_t cap) {
    if (tool && cap) tool[0] = 0;
    char path[PATH_MAX];
    if (allow_path(journal, path, sizeof path) != 0) return 0;
    char *raw = NULL;
    size_t rlen = 0;
    if (kl_atrest_read_file(path, 4u << 20, 0, &raw, &rlen, NULL, 0) != 0)
        return 0;
    char *cur = raw;
    char *end = raw + rlen;
    char *line = NULL;
    int got = 0;
    while (mem_next_line(&cur, end, &line) > 0) {
        if (!strncmp(line, "tool=", 5)) {
            char *s = esc_get(line + 5);
            if (s && *s) {
                if (tool && cap) snprintf(tool, cap, "%s", s);
                got = 1;
            }
            free(s);
            free(line);
            line = NULL;
            break;
        }
        free(line);
        line = NULL;
    }
    free(line);
    free(raw);
    session_allow_clear(journal);
    return got;
}

static int allow_fields(const char *journal, char *tool, size_t tcap,
                        char *hash, size_t hcap) {
    if (tool && tcap) tool[0] = 0;
    if (hash && hcap) hash[0] = 0;
    char path[PATH_MAX];
    if (allow_path(journal, path, sizeof path) != 0) return 0;
    char *raw = NULL;
    size_t rlen = 0;
    if (kl_atrest_read_file(path, 4u << 20, 0, &raw, &rlen, NULL, 0) != 0)
        return 0;
    char *cur = raw;
    char *end = raw + rlen;
    char *line = NULL;
    while (mem_next_line(&cur, end, &line) > 0) {
        if (!strncmp(line, "tool=", 5)) {
            char *s = esc_get(line + 5);
            if (s && tool && tcap) snprintf(tool, tcap, "%s", s);
            free(s);
        } else if (!strncmp(line, "hash=", 5)) {
            char *s = esc_get(line + 5);
            if (s && hash && hcap) snprintf(hash, hcap, "%s", s);
            free(s);
        }
        free(line);
        line = NULL;
    }
    free(line);
    free(raw);
    return 1;
}

int session_allow_check_call(const char *journal, const char *tool,
                             const char *hash) {
    if (!tool) return 0;
    char have[SESSION_PARK_TOOL] = "", have_hash[SESSION_PARK_HASH] = "";
    if (!allow_fields(journal, have, sizeof have, have_hash, sizeof have_hash))
        return 0;
    if (strcmp(have, tool) != 0) return 0;
    int want_hash = hash && *hash;
    int stored_hash = have_hash[0] != 0;
    // A legacy approval file without a hash keeps name-only behaviour; every
    // approval written by this version includes the exact-arguments hash.
    if (stored_hash && (!want_hash || strcmp(have_hash, hash) != 0)) {
        // The user approved different arguments. Drop that stale one-shot so
        // the tab parks again instead of waking the worker in a loop.
        session_allow_clear(journal);
        return 0;
    }
    session_allow_clear(journal);
    return 1;
}

int session_allow_check(const char *journal, const char *tool) {
    return session_allow_check_call(journal, tool, NULL);
}

static int deny_path(const char *journal, char *out, size_t cap) {
    return suffix_path(journal, ".deny", out, cap);
}

int session_deny_add(const char *journal, const char *digest) {
    if (!digest || !*digest) return -1;
    char path[PATH_MAX];
    if (deny_path(journal, path, sizeof path) != 0) return -1;
    char **v = NULL;
    int n = 0;
    if (load_vec(path, &v, &n) != 0) return -1;
    for (int i = 0; i < n; i++) {
        if (!strcmp(v[i], digest)) {
            lines_free(v, n);
            return 0;
        }
    }
    if (n >= 256) {
        free(v[0]);
        memmove(v, v + 1, sizeof *v * (size_t)(n - 1));
        n--;
    }
    char **nv = realloc(v, sizeof *nv * (size_t)(n + 1));
    if (!nv) { lines_free(v, n); return -1; }
    v = nv;
    v[n] = strdup(digest);
    if (!v[n]) { lines_free(v, n); return -1; }
    n++;
    int rc = lines_write(path, v, n);
    lines_free(v, n);
    return rc;
}

int session_deny_check(const char *journal, const char *digest) {
    if (!digest || !*digest) return 0;
    char path[PATH_MAX];
    if (deny_path(journal, path, sizeof path) != 0) return 0;
    char **v = NULL;
    int n = 0;
    if (load_vec(path, &v, &n) != 0) return 0;
    int found = 0;
    for (int i = 0; i < n; i++)
        if (!strcmp(v[i], digest)) { found = 1; break; }
    lines_free(v, n);
    return found;
}

// ---- per-journal lock ------------------------------------------------------

void *session_lock_try(const char *journal) {
    char path[PATH_MAX];
    if (suffix_path(journal, ".run.lock", path, sizeof path) != 0) return NULL;
    char err[128] = "";
    return kl_file_lock(path, 1, 1, err, sizeof err);
}

void session_lock_release(void *lock) {
    kl_file_unlock(lock);
}

// ---- background session runtime --------------------------------------------

static char *chat_bin(void) {
    const char *env = getenv("KEPLER_CHAT_BIN");
    if (env && *env) return strdup(env);
    char cand[PATH_MAX];
    if (kl_platform_sibling_path("chat", cand, sizeof cand) == 0 &&
        kl_path_find_exe(cand, NULL, 0) == 0)
        return strdup(cand);
    return strdup("chat");
}

// Spawn the detached worker and hand it `lock_fd` (the per-journal lock the
// caller acquired): the descriptor survives exec, so no window exists where
// another process can steal the tab between the parent releasing it and the
// worker starting. Returns 0 when the worker was started.
static int spawn_detached(const char *journal, void *lock) {
    char *bin = chat_bin();
    if (!bin) return -1;
    const char *argv[5];
    int n = 0;
    argv[n++] = bin;
    argv[n++] = "--session-worker";
    argv[n++] = journal;
    argv[n] = NULL;
    int lock_fd = kl_file_lock_fd(lock);
    const char *env_set[2] = { NULL, NULL };
    char fbv[32] = "";
    if (lock_fd >= 0) {
        snprintf(fbv, sizeof fbv, "KEPLER_SESSION_LOCK_FD=%d", lock_fd);
        env_set[0] = fbv;
    }
    KlSpawnSpec spec = { 0 };
    spec.argv = argv;
    spec.env_set = lock_fd >= 0 ? env_set : NULL;
    spec.inherit_fd = lock_fd;
    long dpid = 0;
    char derr[128] = "";
    int rc = kl_process_spawn_detached(&spec, &dpid, derr, sizeof derr);
    if (rc != 0)
        fprintf(stderr, "session worker: %s\n",
                derr[0] ? derr : "cannot start");
    free(bin);
    return rc;
}

int session_runtime_spawn(const char *journal) {
    if (!journal || !*journal) return -1;
    if (session_park_pending(journal) && !session_allow_pending(journal)) return 0;
    if (session_queue_count(journal) <= 0) return 0;
    void *lock = session_lock_try(journal);
    if (!lock) return 0;         // another worker already owns this tab
    int rc = spawn_detached(journal, lock);
    session_lock_release(lock);
    return rc;
}

int session_runtime_tick(void) {
    SessionTabSet set;
    if (session_tabs_load(&set) != 0 || set.n <= 0) return 0;
    int ran = 0;
    for (int i = 0; i < set.n; i++) {
        const char *p = set.tab[i].path;
        if (session_queue_count(p) <= 0) continue;
        // Waiting for approval: only the .allow file releases the worker.
        if (session_park_pending(p) && !session_allow_pending(p)) continue;
        void *lock = session_lock_try(p);
        if (!lock) continue;
        int rc = spawn_detached(p, lock);
        session_lock_release(lock);
        if (rc == 0) ran++;
    }
    return ran;
}
