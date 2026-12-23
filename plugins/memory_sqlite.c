// memory_sqlite.c — optional SQLite storage plugin for long-term memory.
//
// Built without any SQLite headers or link dependency: libsqlite3.so.0 is
// resolved at runtime with dlopen() only when this plugin is selected via
// KEPLER_MEMORY_BACKEND. Records are stored as the same canonical JSONL lines
// as the built-in backend, one row per entry, replaced inside one transaction.
#include "memory_backend.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;
typedef void (*sql_destructor)(void *);

#define SQLITE_OK    0
#define SQLITE_ROW   100
#define SQLITE_DONE  101
#define SQLITE_TRANSIENT ((sql_destructor)-1)
#define SQLITE_OPEN_READWRITE 0x00000002
#define SQLITE_OPEN_CREATE    0x00000004

typedef struct {
    sqlite3 *db;
    char path[PATH_MAX];
} SqlPriv;

typedef struct {
    sqlite3 *(*open_v2)(const char *, sqlite3 **, int, const char *);
    int (*close)(sqlite3 *);
    int (*exec)(sqlite3 *, const char *, int (*)(void *, int, char **, char **),
                void *, char **);
    void (*free)(void *);
    int (*busy_timeout)(sqlite3 *, int);
    const char *(*errmsg)(sqlite3 *);
    int (*prepare_v2)(sqlite3 *, const char *, int, sqlite3_stmt **,
                      const char **);
    int (*finalize)(sqlite3_stmt *);
    int (*step)(sqlite3_stmt *);
    int (*reset)(sqlite3_stmt *);
    int (*clear_bindings)(sqlite3_stmt *);
    int (*bind_text)(sqlite3_stmt *, int, const char *, int, sql_destructor);
    const unsigned char *(*column_text)(sqlite3_stmt *, int);
    int (*column_bytes)(sqlite3_stmt *, int);
} SqlApi;

static SqlApi sq;
static void *sq_dl;

static int sql_load(char **err) {
    if (sq_dl) return 0;
    static const char *const names[] = {
        "libsqlite3.so.0", "libsqlite3.so", "sqlite3"
    };
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !sq_dl; i++)
        sq_dl = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!sq_dl) return -1;
    memset(&sq, 0, sizeof sq);
    *(void **)&sq.open_v2 = dlsym(sq_dl, "sqlite3_open_v2");
    *(void **)&sq.close = dlsym(sq_dl, "sqlite3_close");
    *(void **)&sq.exec = dlsym(sq_dl, "sqlite3_exec");
    *(void **)&sq.free = dlsym(sq_dl, "sqlite3_free");
    *(void **)&sq.busy_timeout = dlsym(sq_dl, "sqlite3_busy_timeout");
    *(void **)&sq.errmsg = dlsym(sq_dl, "sqlite3_errmsg");
    *(void **)&sq.prepare_v2 = dlsym(sq_dl, "sqlite3_prepare_v2");
    *(void **)&sq.finalize = dlsym(sq_dl, "sqlite3_finalize");
    *(void **)&sq.step = dlsym(sq_dl, "sqlite3_step");
    *(void **)&sq.reset = dlsym(sq_dl, "sqlite3_reset");
    *(void **)&sq.clear_bindings = dlsym(sq_dl, "sqlite3_clear_bindings");
    *(void **)&sq.bind_text = dlsym(sq_dl, "sqlite3_bind_text");
    *(void **)&sq.column_text = dlsym(sq_dl, "sqlite3_column_text");
    *(void **)&sq.column_bytes = dlsym(sq_dl, "sqlite3_column_bytes");
    if (!sq.open_v2 || !sq.close || !sq.exec || !sq.free ||
        !sq.busy_timeout || !sq.errmsg || !sq.prepare_v2 || !sq.finalize ||
        !sq.step || !sq.reset || !sq.clear_bindings || !sq.bind_text ||
        !sq.column_text || !sq.column_bytes) {
        dlclose(sq_dl);
        sq_dl = NULL;
        (void)err;
        return -1;
    }
    return 0;
}

static int perr(char **err, const char *fmt, ...) {
    if (!err) return -1;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return -1; }
    char *s = malloc((size_t)n + 1);
    if (s) vsnprintf(s, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    if (!s) return -1;
    *err = s;
    return -1;
}

static int mkdir_p(const char *dir, char **err) {
    if (!dir || !*dir || strlen(dir) >= PATH_MAX)
        return perr(err, "ERROR: memory_sqlite backend needs a valid memory "
                         "directory.");
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
            return perr(err, "ERROR: cannot create memory directory: %s.",
                        strerror(errno));
        *p = '/';
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
        return perr(err, "ERROR: cannot create memory directory: %s.",
                    strerror(errno));
    struct stat st;
    if (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode))
        return perr(err, "ERROR: memory directory is not a directory.");
    return 0;
}

static int sq_exec(SqlPriv *p, const char *sql, char **err) {
    char *msg = NULL;
    if (sq.exec(p->db, sql, NULL, NULL, &msg) != SQLITE_OK) {
        int rc = perr(err, "ERROR: memory_sqlite: %s",
                      msg ? msg : sq.errmsg(p->db));
        if (msg) sq.free(msg);
        return rc;
    }
    if (msg) sq.free(msg);
    return 0;
}

static int sql_load_cb(KeplerMemoryBackend *self, char **data, size_t *len,
                       char **err) {
    SqlPriv *p = self->priv;
    *data = NULL;
    *len = 0;
    if (!p || !p->db) return perr(err, "ERROR: memory_sqlite is not open.");
    sqlite3_stmt *st = NULL;
    int rc = sq.prepare_v2(p->db, "SELECT line FROM memory_lines ORDER BY seq",
                           -1, &st, NULL);
    if (rc != SQLITE_OK)
        return perr(err, "ERROR: memory_sqlite: %s", sq.errmsg(p->db));
    char *buf = NULL;
    size_t n = 0, cap = 0;
    for (;;) {
        rc = sq.step(st);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            int e = perr(err, "ERROR: memory_sqlite: %s", sq.errmsg(p->db));
            sq.finalize(st);
            free(buf);
            return e;
        }
        const unsigned char *txt = sq.column_text(st, 0);
        int bl = sq.column_bytes(st, 0);
        if (bl < 0) bl = 0;
        size_t need = n + (size_t)bl + 2;
        if (need > cap) {
            size_t nc = cap ? cap : 4096;
            while (nc < need) nc *= 2;
            char *nb = realloc(buf, nc);
            if (!nb) {
                sq.finalize(st);
                free(buf);
                return perr(err, "ERROR: out of memory.");
            }
            buf = nb;
            cap = nc;
        }
        if (bl > 0 && txt) memcpy(buf + n, txt, (size_t)bl);
        n += (size_t)bl;
        buf[n++] = '\n';
    }
    sq.finalize(st);
    if (n == 0) {
        free(buf);
        *data = NULL;
        *len = 0;
        return 0;
    }
    *data = buf;
    *len = n;
    return 0;
}

static int sql_save_cb(KeplerMemoryBackend *self, const char *data, size_t len,
                       char **err) {
    SqlPriv *p = self->priv;
    if (!p || !p->db) return perr(err, "ERROR: memory_sqlite is not open.");
    if (sq_exec(p, "BEGIN IMMEDIATE", err) != 0) return -1;
    if (sq_exec(p, "DELETE FROM memory_lines", err) != 0) {
        sq_exec(p, "ROLLBACK", NULL);
        return -1;
    }
    sqlite3_stmt *st = NULL;
    if (sq.prepare_v2(p->db, "INSERT INTO memory_lines(line) VALUES(?)", -1,
                      &st, NULL) != SQLITE_OK) {
        int e = perr(err, "ERROR: memory_sqlite: %s", sq.errmsg(p->db));
        sq_exec(p, "ROLLBACK", NULL);
        return e;
    }
    size_t pos = 0;
    int failed = 0;
    while (pos < len) {
        size_t start = pos;
        while (pos < len && data[pos] != '\n') pos++;
        size_t l = pos - start;
        if (pos < len) pos++;
        if (l && data[start + l - 1] == '\r') l--;
        if (l == 0) continue;
        if (sq.bind_text(st, 1, data + start, (int)l, SQLITE_TRANSIENT) !=
                SQLITE_OK ||
            sq.step(st) != SQLITE_DONE) {
            perr(err, "ERROR: memory_sqlite: %s", sq.errmsg(p->db));
            failed = 1;
            break;
        }
        sq.reset(st);
        sq.clear_bindings(st);
    }
    sq.finalize(st);
    if (failed) {
        sq_exec(p, "ROLLBACK", NULL);
        return -1;
    }
    if (sq_exec(p, "COMMIT", err) != 0) {
        sq_exec(p, "ROLLBACK", NULL);
        return -1;
    }
    return 0;
}

static const char *sql_location_cb(KeplerMemoryBackend *self) {
    SqlPriv *p = self->priv;
    return p && p->path[0] ? p->path : NULL;
}

static void sql_close_cb(KeplerMemoryBackend *self) {
    SqlPriv *p = self->priv;
    if (p) {
        if (p->db && sq.close) sq.close(p->db);
        free(p);
    }
    self->priv = NULL;
}

int kepler_memory_backend_init(const char *dir, KeplerMemoryBackend *out,
                               char **err) {
    if (!out) return perr(err, "ERROR: memory_sqlite init with NULL output.");
    memset(out, 0, sizeof *out);
    if (sql_load(err) != 0)
        return perr(err, "ERROR: memory_sqlite plugin needs libsqlite3.so.0 "
                         "(install SQLite runtime and retry).");
    if (mkdir_p(dir, err) != 0) return -1;
    SqlPriv *p = calloc(1, sizeof *p);
    if (!p) return perr(err, "ERROR: out of memory.");
    if (snprintf(p->path, sizeof p->path, "%s/memory.sqlite3", dir) >=
        (int)sizeof p->path) {
        free(p);
        return perr(err, "ERROR: memory_sqlite path is too long.");
    }
    if (sq.open_v2(p->path, &p->db,
                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) !=
        SQLITE_OK) {
        int e = perr(err, "ERROR: memory_sqlite: cannot open %s: %s", p->path,
                     p->db ? sq.errmsg(p->db) : "open failed");
        if (p->db && sq.close) sq.close(p->db);
        free(p);
        return e;
    }
    (void)chmod(p->path, 0600);
    sq.busy_timeout(p->db, 3000);
    if (sq_exec(p, "CREATE TABLE IF NOT EXISTS memory_lines("
                   "seq INTEGER PRIMARY KEY AUTOINCREMENT,"
                   "line TEXT NOT NULL)", err) != 0) {
        sq.close(p->db);
        free(p);
        return -1;
    }
    out->abi_version = KEPLER_MEMORY_BACKEND_ABI;
    out->name = "sqlite";
    out->priv = p;
    out->load = sql_load_cb;
    out->save = sql_save_cb;
    out->location = sql_location_cb;
    out->close = sql_close_cb;
    return 0;
}
