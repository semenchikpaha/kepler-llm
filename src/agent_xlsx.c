// agent_xlsx.c — native read-only .xlsx worksheet reader for table_query.
//
// Reads the ZIP container directly in memory (central directory + local
// headers), decodes stored and Deflate-compressed entries with the shared
// zlib/Deflate reader, resolves the first/named worksheet through
// workbook.xml + rels, reads sharedStrings.xml, and emits CSV rows for the
// existing table pipeline. No external converters or libraries are used.
#include "agent_tools_internal.h"
#include "kl_util.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define XLSX_MAX_FILE      (64u * 1024u * 1024u)
#define XLSX_MAX_ENTRY     (64u * 1024u * 1024u)
#define XLSX_MAX_ROWS      200000
#define XLSX_MAX_COLS      256
#define XLSX_MAX_CELL      8192
#define XLSX_MAX_SHEETS    64

static uint16_t x_le16(const unsigned char *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t x_le32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int x_err(char **err, const char *fmt, ...) {
    if (!err || *err) return -1;
    va_list ap;
    va_start(ap, fmt);
    *err = kl_vasprintf(fmt, ap);
    va_end(ap);
    return -1;
}

static unsigned char *x_read_file(const char *path, size_t *outn, char **err) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        x_err(err, "ERROR: cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        x_err(err, "ERROR: cannot seek %s.", path);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0 || (unsigned long)sz > (unsigned long)XLSX_MAX_FILE) {
        fclose(f);
        x_err(err, "ERROR: xlsx is too large (limit %u MiB).",
              XLSX_MAX_FILE / (1024u * 1024u));
        return NULL;
    }
    rewind(f);
    unsigned char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        x_err(err, "ERROR: out of memory reading xlsx.");
        return NULL;
    }
    size_t got = sz ? fread(buf, 1, (size_t)sz, f) : 0;
    fclose(f);
    if (got != (size_t)sz) {
        free(buf);
        x_err(err, "ERROR: cannot read %s.", path);
        return NULL;
    }
    buf[sz] = 0;
    *outn = (size_t)sz;
    return buf;
}

static uint32_t x_crc32(const unsigned char *p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1u)));
    }
    return ~crc;
}

// 0 found, 1 not found, -1 error.
static int zip_entry(const unsigned char *zip, size_t zlen, const char *want,
                     unsigned char **out, size_t *outn, char **err) {
    *out = NULL;
    *outn = 0;
    if (!zip || zlen < 22) return x_err(err, "ERROR: not a ZIP/xlsx archive.");
    size_t lo = zlen > 65557u ? zlen - 65557u : 0;
    size_t eocd = (size_t)-1;
    for (size_t i = zlen - 22;; i--) {
        if (x_le32(zip + i) == 0x06054b50u) {
            uint16_t clen = x_le16(zip + i + 20);
            if (i + 22u + clen <= zlen) { eocd = i; break; }
        }
        if (i == lo) break;
    }
    if (eocd == (size_t)-1) return x_err(err, "ERROR: xlsx ZIP end record not found.");
    uint16_t entries = x_le16(zip + eocd + 10);
    uint32_t cdsize = x_le32(zip + eocd + 12);
    uint32_t cdoff = x_le32(zip + eocd + 16);
    if (entries == 0xFFFFu || cdoff == 0xFFFFFFFFu || cdsize == 0xFFFFFFFFu)
        return x_err(err, "ERROR: ZIP64 xlsx archives are unsupported.");
    if ((uint64_t)cdoff + cdsize > zlen)
        return x_err(err, "ERROR: malformed xlsx ZIP directory.");
    size_t wlen = strlen(want);
    size_t pos = cdoff;
    for (uint16_t k = 0; k < entries; k++) {
        if (pos + 46 > zlen || x_le32(zip + pos) != 0x02014b50u)
            return x_err(err, "ERROR: malformed xlsx ZIP directory entry.");
        uint16_t flags = x_le16(zip + pos + 8);
        uint16_t method = x_le16(zip + pos + 10);
        uint32_t crc = x_le32(zip + pos + 16);
        uint32_t csize = x_le32(zip + pos + 20);
        uint32_t usize = x_le32(zip + pos + 24);
        uint16_t nlen = x_le16(zip + pos + 28);
        uint16_t elen = x_le16(zip + pos + 30);
        uint16_t clen = x_le16(zip + pos + 32);
        uint32_t loff = x_le32(zip + pos + 42);
        if (pos + 46 + nlen + elen + clen > zlen)
            return x_err(err, "ERROR: malformed xlsx ZIP entry.");
        const char *nm = (const char *)(zip + pos + 46);
        int match = nlen == wlen && !memcmp(nm, want, wlen);
        pos += 46 + nlen + elen + clen;
        if (!match) continue;
        if (flags & 1) return x_err(err, "ERROR: encrypted xlsx entries are unsupported.");
        if (method != 0 && method != 8)
            return x_err(err, "ERROR: unsupported xlsx ZIP compression method %u.", method);
        if (usize > XLSX_MAX_ENTRY || csize > XLSX_MAX_ENTRY)
            return x_err(err, "ERROR: xlsx entry %s exceeds the %u MiB limit.",
                         want, XLSX_MAX_ENTRY / (1024u * 1024u));
        if ((uint64_t)loff + 30 > zlen || x_le32(zip + loff) != 0x04034b50u)
            return x_err(err, "ERROR: malformed xlsx local ZIP header.");
        uint16_t lnlen = x_le16(zip + loff + 26);
        uint16_t lelen = x_le16(zip + loff + 28);
        uint64_t doff = (uint64_t)loff + 30 + lnlen + lelen;
        if (doff + csize > zlen)
            return x_err(err, "ERROR: truncated xlsx entry %s.", want);
        unsigned char *data = NULL;
        size_t dlen = 0;
        if (method == 0) {
            if (csize != usize)
                return x_err(err, "ERROR: malformed stored xlsx entry %s.", want);
            data = malloc((size_t)usize + 1);
            if (!data) return x_err(err, "ERROR: out of memory reading xlsx.");
            if (usize) memcpy(data, zip + doff, usize);
            data[usize] = 0;
            dlen = usize;
        } else {
            char *zerr = NULL;
            if (agent_zlib_inflate(zip + doff, csize, &data, &dlen, &zerr) != 0) {
                if (err) *err = zerr ? zerr : kl_asprintf("ERROR: malformed xlsx Deflate entry.");
                else free(zerr);
                return -1;
            }
            if (usize != 0 && dlen != usize) {
                free(data);
                return x_err(err, "ERROR: xlsx entry %s size mismatch.", want);
            }
            if (dlen > XLSX_MAX_ENTRY) {
                free(data);
                return x_err(err, "ERROR: xlsx entry %s exceeds the %u MiB limit.",
                             want, XLSX_MAX_ENTRY / (1024u * 1024u));
            }
            if (!data) {
                data = malloc(1);
                if (!data) return x_err(err, "ERROR: out of memory reading xlsx.");
                data[0] = 0;
            }
        }
        if (crc != 0 && x_crc32(data, dlen) != crc) {
            free(data);
            return x_err(err, "ERROR: xlsx entry %s CRC mismatch.", want);
        }
        *out = data;
        *outn = dlen;
        return 0;
    }
    return 1;
}

// ---- small XML helpers -----------------------------------------------------

static int x_local_is(const char *name, size_t n, const char *want) {
    const char *colon = memchr(name, ':', n);
    if (colon) {
        size_t skip = (size_t)(colon - name) + 1;
        name += skip;
        n -= skip;
    }
    return n == strlen(want) && !memcmp(name, want, n);
}

// Find the closing '>' of a tag, ignoring '>' inside quoted attributes.
static const char *x_tag_end(const char *p, const char *end) {
    char q = 0;
    while (p < end) {
        char c = *p;
        if (q) {
            if (c == q) q = 0;
        } else if (c == '"' || c == '\'') {
            q = c;
        } else if (c == '>') {
            return p;
        }
        p++;
    }
    return NULL;
}

// Parse an attribute from the part of a tag after its element name.
static int x_attr(const char *p, const char *end, const char *want,
                  char *out, size_t cap) {
    size_t wl = strlen(want);
    while (p < end) {
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end || *p == '/' || *p == '>') break;
        const char *ns = p;
        while (p < end && *p != '=' && !isspace((unsigned char)*p) &&
               *p != '/' && *p != '>')
            p++;
        size_t nl = (size_t)(p - ns);
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end || *p != '=') continue;
        p++;
        while (p < end && isspace((unsigned char)*p)) p++;
        if (p >= end || (*p != '"' && *p != '\'')) continue;
        char q = *p++;
        const char *vs = p;
        while (p < end && *p != q) p++;
        size_t vl = (size_t)(p - vs);
        if (p < end) p++;
        if (nl == wl && !memcmp(ns, want, wl)) {
            if (vl + 1 > cap) vl = cap - 1;
            memcpy(out, vs, vl);
            out[vl] = 0;
            return 1;
        }
    }
    return 0;
}

static void x_put_utf8(KlBuf *b, unsigned long cp) {
    if (cp < 0x80) {
        kl_buf_c(b, (char)cp);
    } else if (cp < 0x800) {
        kl_buf_c(b, (char)(0xC0 | (cp >> 6)));
        kl_buf_c(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        kl_buf_c(b, (char)(0xE0 | (cp >> 12)));
        kl_buf_c(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        kl_buf_c(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        kl_buf_c(b, (char)(0xF0 | (cp >> 18)));
        kl_buf_c(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        kl_buf_c(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        kl_buf_c(b, (char)(0x80 | (cp & 0x3F)));
    }
}

static int x_append_text(KlBuf *b, const char *s, size_t n) {
    const char *p = s, *end = s + n;
    while (p < end) {
        const char *amp = memchr(p, '&', (size_t)(end - p));
        if (!amp) return kl_buf_add(b, p, (size_t)(end - p));
        if (kl_buf_add(b, p, (size_t)(amp - p)) != 0) return -1;
        const char *semi = memchr(amp + 1, ';', (size_t)(end - (amp + 1)));
        if (!semi || semi - amp > 12) {
            if (kl_buf_c(b, '&') != 0) return -1;
            p = amp + 1;
            continue;
        }
        size_t elen = (size_t)(semi - amp - 1);
        const char *e = amp + 1;
        if (elen == 3 && !memcmp(e, "amp", 3)) {
            if (kl_buf_c(b, '&') != 0) return -1;
        } else if (elen == 2 && !memcmp(e, "lt", 2)) {
            if (kl_buf_c(b, '<') != 0) return -1;
        } else if (elen == 2 && !memcmp(e, "gt", 2)) {
            if (kl_buf_c(b, '>') != 0) return -1;
        } else if (elen == 4 && !memcmp(e, "quot", 4)) {
            if (kl_buf_c(b, '"') != 0) return -1;
        } else if (elen == 4 && !memcmp(e, "apos", 4)) {
            if (kl_buf_c(b, '\'') != 0) return -1;
        } else if (elen >= 2 && e[0] == '#') {
            char *ep = NULL;
            unsigned long cp;
            errno = 0;
            if ((e[1] == 'x' || e[1] == 'X') && elen > 2)
                cp = strtoul(e + 2, &ep, 16);
            else
                cp = strtoul(e + 1, &ep, 10);
            if (errno || !ep || *ep || cp == 0 || cp > 0x10FFFF) {
                if (kl_buf_add(b, amp, (size_t)(semi - amp + 1)) != 0) return -1;
            } else {
                x_put_utf8(b, cp);
            }
        } else {
            if (kl_buf_add(b, amp, (size_t)(semi - amp + 1)) != 0) return -1;
        }
        p = semi + 1;
    }
    return 0;
}

// Find a tag <name ...> (local name match, not closing) starting at p.
static const char *x_find_tag(const char *p, const char *end, const char *want,
                              const char **tag_end, int *self_close) {
    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) return NULL;
        const char *q = lt + 1;
        if (q >= end) return NULL;
        if (*q == '/' || *q == '!' || *q == '?') { p = lt + 1; continue; }
        const char *ns = q;
        while (q < end && *q && !isspace((unsigned char)*q) && *q != '>' && *q != '/')
            q++;
        size_t nl = (size_t)(q - ns);
        const char *te = x_tag_end(q, end);
        if (!te) return NULL;
        if (x_local_is(ns, nl, want)) {
            *tag_end = te;
            *self_close = te > q && te[-1] == '/';
            return lt;
        }
        p = te + 1;
    }
    return NULL;
}

// Collect all <t> text inside an <si>/<is> node body [p,end).
static int x_collect_t(KlBuf *b, const char *p, const char *end) {
    const char *cur = p;
    while (cur < end) {
        const char *te = NULL;
        int self = 0;
        const char *lt = x_find_tag(cur, end, "t", &te, &self);
        if (!lt) break;
        if (self) { cur = te + 1; continue; }
        const char *close = cur;
        const char *cl = NULL;
        // Find </t> directly; text may contain escaped '&lt;', raw </t> is safe.
        while (close + 1 < end) {
            const char *hit = memchr(close, '<', (size_t)(end - close));
            if (!hit) break;
            if (hit + 2 < end && hit[1] == '/' && hit[2] == 't' &&
                (hit + 3 == end || hit[3] == '>' ||
                 isspace((unsigned char)hit[3]))) {
                cl = hit;
                break;
            }
            close = hit + 1;
        }
        if (!cl) break;
        if (x_append_text(b, te + 1, (size_t)(cl - (te + 1))) != 0) return -1;
        const char *gt = memchr(cl, '>', (size_t)(end - cl));
        cur = gt ? gt + 1 : end;
    }
    return 0;
}

// ---- workbook / shared strings / worksheet --------------------------------

typedef struct {
    char **v;
    int n, cap;
} XStrings;

static void xstrings_free(XStrings *s) {
    for (int i = 0; i < s->n; i++) free(s->v[i]);
    free(s->v);
    s->v = NULL;
    s->n = s->cap = 0;
}

static int xstrings_push(XStrings *s, char *text) {
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 64;
        char **nv = realloc(s->v, sizeof(char *) * (size_t)nc);
        if (!nv) return -1;
        s->v = nv;
        s->cap = nc;
    }
    s->v[s->n++] = text;
    return 0;
}

static int x_parse_shared(const char *xml, size_t len, XStrings *ss) {
    const char *p = xml, *end = xml + len;
    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) break;
        const char *q = lt + 1;
        if (q >= end) break;
        if (*q == '/') { p = lt + 1; continue; }
        const char *ns = q;
        while (q < end && *q && !isspace((unsigned char)*q) && *q != '>' && *q != '/')
            q++;
        size_t nl = (size_t)(q - ns);
        const char *te = x_tag_end(q, end);
        if (!te) break;
        if (x_local_is(ns, nl, "si")) {
            int self = te > q && te[-1] == '/';
            const char *body_end = te;
            const char *next = te + 1;
            if (!self) {
                const char *close = NULL;
                const char *scan = te + 1;
                while (scan < end) {
                    const char *hit = memchr(scan, '<', (size_t)(end - scan));
                    if (!hit) break;
                    if (hit + 4 <= end && hit[1] == '/' && hit[2] == 's' &&
                        hit[3] == 'i') {
                        const char *gt = memchr(hit, '>', (size_t)(end - hit));
                        if (gt) { close = hit; body_end = hit; next = gt + 1; break; }
                    }
                    scan = hit + 1;
                }
                if (!close) break;
            }
            KlBuf b = {0};
            if (!self && x_collect_t(&b, te + 1, body_end) != 0) {
                kl_buf_free(&b);
                return -1;
            }
            char *text = b.p ? b.p : strdup("");
            if (!text || xstrings_push(ss, text) != 0) {
                free(text);
                kl_buf_free(&b);
                return -1;
            }
            p = next;
            continue;
        }
        p = te + 1;
    }
    return 0;
}

typedef struct {
    char **v;
    int n, cap;
} XRow;

static void xrow_free(XRow *r) {
    for (int i = 0; i < r->n; i++) free(r->v[i]);
    free(r->v);
    r->v = NULL;
    r->n = r->cap = 0;
}

static int xrow_set(XRow *r, int col, char *text) {
    if (col < 0) { free(text); return 0; }
    if (col >= XLSX_MAX_COLS) { free(text); return -1; }
    if (col >= r->n) {
        int nc = r->cap ? r->cap : 8;
        while (nc <= col) nc *= 2;
        if (nc > XLSX_MAX_COLS) nc = XLSX_MAX_COLS;
        if (nc > r->cap) {
            char **nv = realloc(r->v, sizeof(char *) * (size_t)nc);
            if (!nv) { free(text); return -1; }
            for (int i = r->cap; i < nc; i++) nv[i] = NULL;
            r->v = nv;
            r->cap = nc;
        }
        for (int i = r->n; i <= col; i++) {
            r->v[i] = strdup("");
            if (!r->v[i]) { free(text); return -1; }
        }
        r->n = col + 1;
    }
    free(r->v[col]);
    r->v[col] = text;
    return 0;
}

static int x_col_from_ref(const char *ref, int *col) {
    if (!ref || !isalpha((unsigned char)ref[0])) return 0;
    int c = 0;
    const char *p = ref;
    while (isalpha((unsigned char)*p)) {
        char ch = *p++;
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
        c = c * 26 + (ch - 'A' + 1);
        if (c > 100000) return 0;
    }
    if (c < 1) return 0;
    *col = c - 1;
    return 1;
}

typedef struct {
    int rows;
    int max_cols;
    XRow *row;
} XSheet;

static int x_parse_sheet(const char *xml, size_t len, const XStrings *ss,
                         XSheet *out, char **err) {
    const char *p = xml, *end = xml + len;
    XRow cur = {0};
    XRow *rows = NULL;
    int nrows = 0, caprows = 0, maxcols = 0;
    int row_open = 0, in_cell = 0, in_v = 0, in_is = 0, in_t = 0;
    int col = -1;
    char ctype[32] = "";
    KlBuf cb = {0};
    int rc = 0;

    while (p < end && rc == 0) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) {
            if (in_cell && (in_v || (in_is && in_t))) {
                if (x_append_text(&cb, p, (size_t)(end - p)) != 0) rc = -1;
            }
            break;
        }
        if (lt > p && in_cell && (in_v || (in_is && in_t))) {
            if (x_append_text(&cb, p, (size_t)(lt - p)) != 0) { rc = -1; break; }
        }
        if (lt + 1 >= end) break;
        if (lt[1] == '?') {
            const char *hit = strstr(lt + 2, "?>");
            p = hit ? hit + 2 : end;
            continue;
        }
        if (lt[1] == '!') {
            if (!strncmp(lt, "<!--", 4)) {
                const char *hit = strstr(lt + 4, "-->");
                p = hit ? hit + 3 : end;
                continue;
            }
            if (!strncmp(lt, "<![CDATA[", 9)) {
                const char *hit = strstr(lt + 9, "]]>");
                const char *ce = hit ? hit : end;
                if (in_cell && (in_v || (in_is && in_t))) {
                    if (kl_buf_add(&cb, lt + 9, (size_t)(ce - (lt + 9))) != 0)
                        rc = -1;
                }
                p = hit ? hit + 3 : end;
                continue;
            }
            const char *te = x_tag_end(lt + 2, end);
            p = te ? te + 1 : end;
            continue;
        }
        int closing = lt[1] == '/';
        const char *ns = lt + (closing ? 2 : 1);
        const char *q = ns;
        while (q < end && *q && !isspace((unsigned char)*q) && *q != '>' && *q != '/')
            q++;
        size_t nl = (size_t)(q - ns);
        const char *te = x_tag_end(q, end);
        if (!te) break;
        int self = te > q && te[-1] == '/';

        if (x_local_is(ns, nl, "row")) {
            if (closing) {
                int any = 0;
                for (int i = 0; i < cur.n; i++)
                    if (cur.v[i] && cur.v[i][0]) { any = 1; break; }
                if (any) {
                    if (nrows >= XLSX_MAX_ROWS) {
                        x_err(err, "ERROR: worksheet has more than %d rows.",
                              XLSX_MAX_ROWS);
                        rc = -1;
                        break;
                    }
                    if (nrows == caprows) {
                        int nc = caprows ? caprows * 2 : 64;
                        if (nc > XLSX_MAX_ROWS) nc = XLSX_MAX_ROWS;
                        XRow *nr = realloc(rows, sizeof(XRow) * (size_t)nc);
                        if (!nr) { rc = -1; break; }
                        rows = nr;
                        caprows = nc;
                    }
                    if (cur.n > maxcols) maxcols = cur.n;
                    rows[nrows++] = cur;
                    memset(&cur, 0, sizeof cur);
                }
                row_open = 0;
            } else if (!self) {
                xrow_free(&cur);
                row_open = 1;
            }
        } else if (x_local_is(ns, nl, "c")) {
            if (closing) {
                if (in_cell) {
                    const char *txt = cb.p ? cb.p : "";
                    char *val = NULL;
                    if (!strcmp(ctype, "s")) {
                        char *ep = NULL;
                        long idx = strtol(txt, &ep, 10);
                        if (ep && ep != txt && *ep == 0 && idx >= 0 && idx < ss->n)
                            val = strdup(ss->v[idx]);
                        else
                            val = strdup("");
                    } else if (!strcmp(ctype, "b")) {
                        val = strdup(!strcmp(txt, "1") ? "TRUE" :
                                     !strcmp(txt, "0") ? "FALSE" : txt);
                    } else {
                        val = strdup(txt);
                    }
                    if (!val) { rc = -1; break; }
                    if (row_open) {
                        if (xrow_set(&cur, col, val) != 0) { rc = -1; break; }
                    } else {
                        free(val);
                    }
                }
                in_cell = 0;
                in_v = in_is = in_t = 0;
                cb.n = 0;
                if (cb.p) cb.p[0] = 0;
                ctype[0] = 0;
                col = -1;
            } else if (row_open) {
                cb.n = 0;
                if (cb.p) cb.p[0] = 0;
                ctype[0] = 0;
                char attr[64] = "";
                if (x_attr(q, te, "t", attr, sizeof attr))
                    snprintf(ctype, sizeof ctype, "%s", attr);
                char ref[32] = "";
                col = cur.n;
                if (x_attr(q, te, "r", ref, sizeof ref))
                    x_col_from_ref(ref, &col);
                in_cell = 1;
                in_v = in_is = in_t = 0;
                if (self) {
                    char *val = strdup("");
                    if (!val || xrow_set(&cur, col, val) != 0) {
                        free(val);
                        rc = -1;
                        break;
                    }
                    in_cell = 0;
                    col = -1;
                }
            }
        } else if (x_local_is(ns, nl, "v")) {
            if (in_cell) in_v = !closing && !self;
        } else if (x_local_is(ns, nl, "is")) {
            if (in_cell) in_is = !closing && !self;
        } else if (x_local_is(ns, nl, "t")) {
            if (in_cell && in_is) in_t = !closing && !self;
        }
        p = te + 1;
    }
    kl_buf_free(&cb);
    xrow_free(&cur);
    if (rc != 0) {
        for (int i = 0; i < nrows; i++) xrow_free(&rows[i]);
        free(rows);
        if (err && !*err) *err = strdup("ERROR: out of memory reading worksheet.");
        return -1;
    }
    out->rows = nrows;
    out->max_cols = maxcols;
    out->row = rows;
    return 0;
}

typedef struct {
    char name[160];
    char rid[64];
    char target[512];
} XSheetRef;

static int x_find_sheet_target(const char *wb, size_t wblen,
                               const char *rels, size_t relslen,
                               const char *want, char *target, size_t cap,
                               char *sheet_name, size_t namecap, char **err) {
    XSheetRef refs[XLSX_MAX_SHEETS];
    int nrefs = 0;
    memset(refs, 0, sizeof refs);
    const char *p = wb, *end = wb + wblen;
    while (p < end && nrefs < XLSX_MAX_SHEETS) {
        const char *te = NULL;
        int self = 0;
        const char *lt = x_find_tag(p, end, "sheet", &te, &self);
        if (!lt) break;
        const char *q = lt + 1;
        while (q < te && *q && !isspace((unsigned char)*q) && *q != '>' && *q != '/')
            q++;
        x_attr(q, te, "name", refs[nrefs].name, sizeof refs[nrefs].name);
        if (!x_attr(q, te, "r:id", refs[nrefs].rid, sizeof refs[nrefs].rid))
            x_attr(q, te, "id", refs[nrefs].rid, sizeof refs[nrefs].rid);
        nrefs++;
        p = te + 1;
    }
    if (nrefs == 0) {
        snprintf(refs[0].name, sizeof refs[0].name, "Sheet1");
        snprintf(refs[0].rid, sizeof refs[0].rid, "rId1");
        nrefs = 1;
    }
    const char *rp = rels, *rend = rels + relslen;
    while (rp < rend) {
        const char *te = NULL;
        int self = 0;
        const char *lt = x_find_tag(rp, rend, "Relationship", &te, &self);
        if (!lt) break;
        const char *q = lt + 1;
        while (q < te && *q && !isspace((unsigned char)*q) && *q != '>' && *q != '/')
            q++;
        char id[64] = "", tgt[512] = "";
        if (x_attr(q, te, "Id", id, sizeof id) &&
            x_attr(q, te, "Target", tgt, sizeof tgt)) {
            for (int i = 0; i < nrefs; i++) {
                if (refs[i].rid[0] && !strcmp(refs[i].rid, id) &&
                    !refs[i].target[0])
                    snprintf(refs[i].target, sizeof refs[i].target, "%s", tgt);
            }
        }
        rp = te + 1;
    }
    int chosen = -1;
    if (want && *want) {
        for (int i = 0; i < nrefs; i++)
            if (!strcmp(refs[i].name, want)) { chosen = i; break; }
        if (chosen < 0) {
            KlBuf avail = {0};
            for (int i = 0; i < nrefs; i++) {
                if (i) kl_buf_s(&avail, ", ");
                kl_buf_s(&avail, refs[i].name);
            }
            x_err(err, "ERROR: worksheet \"%s\" not found (available: %s).",
                  want, avail.p ? avail.p : "");
            kl_buf_free(&avail);
            return -1;
        }
    } else {
        chosen = 0;
    }
    snprintf(sheet_name, namecap, "%s",
             refs[chosen].name[0] ? refs[chosen].name : "Sheet1");
    const char *t = refs[chosen].target;
    if (t[0] == '/') {
        snprintf(target, cap, "%s", t + 1);
    } else if (!strncmp(t, "xl/", 3)) {
        snprintf(target, cap, "%s", t);
    } else if (*t) {
        snprintf(target, cap, "xl/%s", t);
    } else {
        snprintf(target, cap, "xl/worksheets/sheet%d.xml", chosen + 1);
    }
    return 0;
}

static int x_csv_append(KlBuf *out, const char *s) {
    int quote = 0;
    for (const char *p = s; *p; p++)
        if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') { quote = 1; break; }
    if (!quote) return kl_buf_s(out, s);
    if (kl_buf_c(out, '"') != 0) return -1;
    for (const char *p = s; *p; p++) {
        if (*p == '"' && kl_buf_c(out, '"') != 0) return -1;
        if (kl_buf_c(out, *p) != 0) return -1;
    }
    return kl_buf_c(out, '"');
}

int agent_xlsx_sheet_csv(const char *path, const char *want_sheet,
                         char **csv_out, size_t *len_out,
                         char **sheet_out, char **err) {
    if (csv_out) *csv_out = NULL;
    if (len_out) *len_out = 0;
    if (sheet_out) *sheet_out = NULL;
    if (err) *err = NULL;
    size_t zlen = 0;
    unsigned char *zip = x_read_file(path, &zlen, err);
    if (!zip) return -1;

    unsigned char *wb = NULL, *wb_rels = NULL, *shared = NULL, *sheet = NULL;
    size_t wblen = 0, relslen = 0, sharedlen = 0, sheetlen = 0;
    XStrings ss = {0};
    XSheet sh = {0};
    KlBuf csv = {0};
    int rc = -1;

    int r = zip_entry(zip, zlen, "xl/workbook.xml", &wb, &wblen, err);
    if (r < 0) goto done;
    if (r > 0) {
        x_err(err, "ERROR: xlsx has no xl/workbook.xml.");
        goto done;
    }
    r = zip_entry(zip, zlen, "xl/_rels/workbook.xml.rels", &wb_rels,
                  &relslen, err);
    if (r < 0) goto done;
    if (r > 0) { wb_rels = (unsigned char *)strdup(""); relslen = 0; }
    r = zip_entry(zip, zlen, "xl/sharedStrings.xml", &shared, &sharedlen, err);
    if (r < 0) goto done;
    if (r > 0) shared = NULL;

    if (shared && x_parse_shared((const char *)shared, sharedlen, &ss) != 0) {
        x_err(err, "ERROR: out of memory reading shared strings.");
        goto done;
    }

    char target[640] = "", sheet_name[160] = "";
    if (x_find_sheet_target((const char *)wb, wblen,
                            (const char *)wb_rels, relslen,
                            want_sheet, target, sizeof target,
                            sheet_name, sizeof sheet_name, err) != 0)
        goto done;
    r = zip_entry(zip, zlen, target, &sheet, &sheetlen, err);
    if (r < 0) goto done;
    if (r > 0) {
        x_err(err, "ERROR: xlsx worksheet %s is missing.", target);
        goto done;
    }
    if (x_parse_sheet((const char *)sheet, sheetlen, &ss, &sh, err) != 0)
        goto done;

    for (int i = 0; i < sh.rows; i++) {
        XRow *row = &sh.row[i];
        for (int c = 0; c < sh.max_cols; c++) {
            if (c && kl_buf_c(&csv, ',') != 0) goto oom;
            const char *val = c < row->n && row->v[c] ? row->v[c] : "";
            if (x_csv_append(&csv, val) != 0) goto oom;
        }
        if (kl_buf_c(&csv, '\n') != 0) goto oom;
    }
    if (!csv.p) {
        csv.p = strdup("");
        if (!csv.p) goto oom;
    }
    if (len_out) *len_out = csv.n;
    if (csv_out) *csv_out = csv.p;
    else free(csv.p);
    csv.p = NULL;
    if (sheet_out) {
        *sheet_out = strdup(sheet_name[0] ? sheet_name : "Sheet1");
        if (!*sheet_out) {
            if (csv_out) { free(*csv_out); *csv_out = NULL; }
            goto oom;
        }
    }
    rc = 0;
    goto done;

oom:
    if (!err || !*err) x_err(err, "ERROR: out of memory building xlsx CSV.");
done:
    if (rc != 0) {
        if (csv_out) { free(*csv_out); *csv_out = NULL; }
        if (len_out) *len_out = 0;
        if (sheet_out) { free(*sheet_out); *sheet_out = NULL; }
    }
    kl_buf_free(&csv);
    for (int i = 0; i < sh.rows; i++) xrow_free(&sh.row[i]);
    free(sh.row);
    xstrings_free(&ss);
    free(sheet);
    free(shared);
    free(wb_rels);
    free(wb);
    free(zip);
    return rc;
}
