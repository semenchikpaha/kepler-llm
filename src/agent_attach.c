// agent_attach.c — see agent_attach.h.
#include "agent_attach.h"
#include "kl_platform.h"
#include "kl_util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int agent_attach_parse(const char *token, const char *cwd,
                       AgentAttachment *out, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (!token || !*token || !out) return -1;
    memset(out, 0, sizeof *out);
    size_t tl = strlen(token);
    if (tl >= sizeof out->token) tl = sizeof out->token - 1;
    memcpy(out->token, token, tl);
    out->token[tl] = 0;

    // Split a trailing #N or #N-M line range. '#' elsewhere is part of the
    // name so files like note#1.txt still work.
    char pathpart[1024];
    size_t plen = tl;
    const char *hash = strrchr(out->token, '#');
    if (hash && hash[1]) {
        const char *r = hash + 1;
        int a = 0, b = -1, digits = 0;
        while (*r >= '0' && *r <= '9') { a = a * 10 + (*r - '0'); r++; digits++; }
        if (digits) {
            if (*r == '-') {
                r++;
                int d2 = 0;
                b = 0;
                while (*r >= '0' && *r <= '9') { b = b * 10 + (*r - '0'); r++; d2++; }
                if (!d2) b = -1;
            } else if (!*r) {
                b = a;
            }
            if (!*r && b >= 0 && a >= 1 && b >= a) {
                out->has_range = 1;
                out->first = a;
                out->last = b;
                plen = (size_t)(hash - out->token);
            }
        }
    }
    if (plen == 0 || plen >= sizeof pathpart) return -1;
    memcpy(pathpart, out->token, plen);
    pathpart[plen] = 0;
    snprintf(out->display, sizeof out->display, "%s", pathpart);
    if (pathpart[0] == '/') {
        snprintf(out->path, sizeof out->path, "%s", pathpart);
    } else {
        snprintf(out->path, sizeof out->path, "%s/%s",
                 cwd && *cwd ? cwd : ".", pathpart);
    }
    KlFileInfo fi;
    if (kl_file_info(out->path, &fi) != 0 || !fi.regular_nofollow) {
        if (err && errcap)
            snprintf(err, errcap, "attachment not found or not a regular file: %s",
                     pathpart);
        return -1;
    }
    if (fi.size > AGENT_ATTACH_READ_MAX) {
        if (err && errcap)
            snprintf(err, errcap, "attachment too large (> %u KiB): %s",
                     (unsigned)(AGENT_ATTACH_READ_MAX / 1024u), pathpart);
        return -1;
    }
    return 0;
}

static char *slice_lines(const char *data, size_t len, int first, int last,
                         size_t budget, int *out_lines, int *total_lines,
                         int *truncated) {
    if (total_lines) *total_lines = 0;
    if (truncated) *truncated = 0;
    int line = 1;
    size_t i = 0, start = 0, end = 0;
    int got = 0, last_line = 0;
    if (total_lines) {
        int n = len ? 1 : 0;
        for (size_t k = 0; k < len; k++) if (data[k] == '\n' && k + 1 < len) n++;
        *total_lines = n;
    }
    if (first > 0) {
        // Find byte offset of line `first`.
        size_t k = 0;
        int ln = 1;
        while (k < len && ln < first) {
            if (data[k++] == '\n') ln++;
        }
        if (ln < first || k >= len) return NULL;
        i = k;
        start = k;
        end = k;
        line = first;
    }
    while (i < len) {
        if (last > 0 && line > last) break;
        size_t lstart = i;
        while (i < len && data[i] != '\n') i++;
        if (i < len && data[i] == '\n') i++;
        int include = (first == 0) || (line >= first && line <= last);
        if (include) {
            size_t add = i - lstart;
            if ((end - start) + add > budget) {
                if (truncated) *truncated = 1;
                if (!got) {
                    // Always keep something from the first selected line.
                    size_t room = budget > 0 ? budget : 1;
                    if (add > room) add = room;
                    if (start == 0) start = lstart;
                    end = lstart + add;
                    got = 1;
                    last_line = line;
                }
                break;
            }
            if (!got) start = lstart;
            end = i;
            got = 1;
            last_line = line;
        }
        line++;
    }
    if (!got) return NULL;
    if (out_lines) *out_lines = last_line;
    char *s = malloc(end - start + 1);
    if (!s) return NULL;
    memcpy(s, data + start, end - start);
    s[end - start] = 0;
    return s;
}

char *agent_attach_expand(const char *text, const char *cwd, char **note_out,
                          char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (note_out) *note_out = NULL;
    if (!text) return NULL;
    KlBuf out = {0}, att = {0}, nb = {0};
    char *seen[AGENT_ATTACH_MAX_REFS];
    int nseen = 0;
    size_t total = 0;
    if (kl_buf_s(&out, text)) goto oom;
    const char *p = text;
    while (*p) {
        int boundary = (p == text) || isspace((unsigned char)p[-1]);
        if (*p == '@' && boundary) {
            const char *q = p + 1;
            while (*q && !isspace((unsigned char)*q) && *q != '"' &&
                   *q != '`' && *q != ')' && *q != ']')
                q++;
            // Trailing punctuation belongs to the sentence, not the path.
            while (q > p + 1 && strchr(",.;:!?", q[-1])) q--;
            size_t tl = (size_t)(q - (p + 1));
            if (tl > 0 && tl < 1000) {
                char token[1024];
                memcpy(token, p + 1, tl);
                token[tl] = 0;
                AgentAttachment at;
                int dup = 0;
                for (int k = 0; k < nseen; k++)
                    if (!strcmp(seen[k], token)) dup = 1;
                if (!dup && nseen < AGENT_ATTACH_MAX_REFS &&
                    agent_attach_parse(token, cwd, &at, NULL, 0) == 0) {
                    char *data = NULL;
                    size_t len = 0;
                    char rerr[200] = "";
                    if (kl_file_read_all(at.path, AGENT_ATTACH_READ_MAX, 1,
                                         &data, &len, rerr, sizeof rerr) == 0 &&
                        data && !memchr(data, 0, len)) {
                        int total_lines = 0, truncated = 0, out_lines = 0;
                        size_t budget = AGENT_ATTACH_MAX_FILE;
                        if (AGENT_ATTACH_MAX_TOTAL - total < budget)
                            budget = AGENT_ATTACH_MAX_TOTAL - total;
                        char *body = budget ? slice_lines(
                            data, len, at.has_range ? at.first : 0,
                            at.has_range ? at.last : 0, budget,
                            &out_lines, &total_lines, &truncated) : NULL;
                        if (body) {
                            char head[1400];
                            if (at.has_range) {
                                int shown_last = truncated ? out_lines : at.last;
                                if (shown_last > total_lines) shown_last = total_lines;
                                if (shown_last < at.first) shown_last = out_lines;
                                snprintf(head, sizeof head,
                                         "\n\n[attached file: %s (lines %d-%d of %d)%s]\n",
                                         at.token, at.first, shown_last,
                                         total_lines,
                                         truncated ? ", truncated" : "");
                            } else {
                                snprintf(head, sizeof head,
                                         "\n\n[attached file: %s (%d lines)%s]\n",
                                         at.token, total_lines,
                                         truncated ? ", truncated" : "");
                            }
                            size_t bl = strlen(body);
                            if (kl_buf_s(&att, head) ||
                                kl_buf_s(&att, "```\n") ||
                                kl_buf_s(&att, body) ||
                                (bl && body[bl - 1] != '\n' && kl_buf_c(&att, '\n')) ||
                                kl_buf_s(&att, "```\n[/attached file]")) {
                                free(body);
                                free(data);
                                goto oom;
                            }
                            total += bl;
                            seen[nseen++] = strdup(at.token);
                            if (!seen[nseen - 1]) { free(body); free(data); goto oom; }
                            if (nb.n && kl_buf_c(&nb, '\n')) { free(body); free(data); goto oom; }
                            if (at.has_range) {
                                if (at.first == at.last)
                                    snprintf(head, sizeof head,
                                             "%s#%d (%zu bytes%s)", at.display,
                                             at.first, bl, truncated ? ", truncated" : "");
                                else
                                    snprintf(head, sizeof head,
                                             "%s#%d-%d (%zu bytes%s)", at.display,
                                             at.first, at.last, bl,
                                             truncated ? ", truncated" : "");
                            } else {
                                snprintf(head, sizeof head, "%s (%zu bytes%s)",
                                         at.display, bl,
                                         truncated ? ", truncated" : "");
                            }
                            if (kl_buf_s(&nb, head)) { free(body); free(data); goto oom; }
                        }
                        free(body);
                    }
                    free(data);
                }
            }
            // The original text is already in `out`; skip past the token so
            // an inner '@' is not treated as a second reference.
            p = q;
            continue;
        }
        p++;
    }
    if (att.n && kl_buf_s(&out, att.p)) goto oom;
    for (int k = 0; k < nseen; k++) free(seen[k]);
    if (note_out && nb.n) {
        *note_out = nb.p;
        nb.p = NULL;
    }
    kl_buf_free(&nb);
    kl_buf_free(&att);
    if (!out.p) return strdup("");
    return out.p;
oom:
    for (int k = 0; k < nseen; k++) free(seen[k]);
    kl_buf_free(&nb);
    kl_buf_free(&att);
    kl_buf_free(&out);
    if (err && errcap) snprintf(err, errcap, "out of memory");
    return NULL;
}

typedef struct {
    char **v;
    int n, cap;
} FileList;

static int fl_add(FileList *fl, const char *s) {
    if (fl->n == fl->cap) {
        int nc = fl->cap ? fl->cap * 2 : 32;
        char **nv = realloc(fl->v, sizeof *nv * (size_t)nc);
        if (!nv) return -1;
        fl->v = nv;
        fl->cap = nc;
    }
    fl->v[fl->n] = strdup(s);
    if (!fl->v[fl->n]) return -1;
    fl->n++;
    return 0;
}

static int ci_contains(const char *hay, const char *needle) {
    if (!needle || !*needle) return 1;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nl) return 1;
    }
    return 0;
}

static int skip_dir(const char *name) {
    return !strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, ".git") ||
           !strcmp(name, ".hg") || !strcmp(name, ".svn") ||
           !strcmp(name, "node_modules") || !strcmp(name, "__pycache__") ||
           !strcmp(name, "build") || !strcmp(name, ".cache");
}

static void walk_files(const char *base, const char *rel, const char *needle,
                       FileList *fl, int depth, int *seen) {
    if (depth > 8 || *seen >= AGENT_ATTACH_MAX_LIST) return;
    char dir[2048];
    if (*rel) snprintf(dir, sizeof dir, "%s/%s", base, rel);
    else snprintf(dir, sizeof dir, "%s", base);
    KlDirList dl;
    char err[160] = "";
    if (kl_dir_list(dir, NULL, 0, &dl, err, sizeof err) != 0) return;
    for (size_t i = 0; i < dl.count && *seen < AGENT_ATTACH_MAX_LIST; i++) {
        const char *nm = dl.names[i];
        if (skip_dir(nm)) continue;
        char rpath[1024];
        int rn = *rel ? snprintf(rpath, sizeof rpath, "%s/%s", rel, nm)
                      : snprintf(rpath, sizeof rpath, "%s", nm);
        if (rn <= 0 || (size_t)rn >= sizeof rpath) continue;
        char full[2048];
        snprintf(full, sizeof full, "%s/%s", base, rpath);
        KlFileInfo fi;
        if (kl_file_info(full, &fi) != 0) continue;
        if (fi.directory && fi.directory_nofollow) {
            walk_files(base, rpath, needle, fl, depth + 1, seen);
        } else if (fi.regular_nofollow) {
            (*seen)++;
            if (ci_contains(rpath, needle)) {
                if (fl_add(fl, rpath) != 0) break;
            }
        }
    }
    kl_dir_list_free(&dl);
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

int agent_attach_list_files(const char *cwd, const char *needle, char **out,
                            int max) {
    if (out) *out = NULL;
    if (!out || max <= 0) return 0;
    FileList fl = {0};
    int seen = 0;
    walk_files(cwd && *cwd ? cwd : ".", "", needle ? needle : "", &fl, 0, &seen);
    if (fl.n > 1) qsort(fl.v, (size_t)fl.n, sizeof *fl.v, cmp_str);
    int n = fl.n > max ? max : fl.n;
    for (int i = 0; i < n; i++) out[i] = fl.v[i];
    for (int i = n; i < fl.n; i++) free(fl.v[i]);
    free(fl.v);
    return n;
}
