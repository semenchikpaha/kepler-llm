// test_memory_backend_plugin.c — fixture storage plugin for test_memory_cli.
// Stores a header plus the canonical JSONL stream in <dir>/test-plugin.dat and
// exposes env switches to exercise the core's plugin error handling.
#include "memory_backend.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static const char HEADER[] = "KEPLER-PLUGIN1\n";

typedef struct {
    char path[PATH_MAX];
} TpPriv;

static int tp_err(char **err, const char *fmt, ...) {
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

static int tp_env_on(const char *name) {
    const char *v = getenv(name);
    return v && *v && strcmp(v, "0") != 0;
}

static int mkdir_p(const char *dir, char **err) {
    if (!dir || !*dir || strlen(dir) >= PATH_MAX)
        return tp_err(err, "ERROR: test plugin needs a valid directory.");
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof tmp, "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
            return tp_err(err, "ERROR: test plugin mkdir: %s.", strerror(errno));
        *p = '/';
    }
    if (mkdir(tmp, 0700) != 0 && errno != EEXIST)
        return tp_err(err, "ERROR: test plugin mkdir: %s.", strerror(errno));
    return 0;
}

static int tp_load(KeplerMemoryBackend *self, char **data, size_t *len,
                   char **err) {
    *data = NULL;
    *len = 0;
    if (tp_env_on("KEPLER_TEST_PLUGIN_LOAD_FAIL"))
        return tp_err(err, "ERROR: test plugin load failed");
    TpPriv *p = self->priv;
    int fd = open(p->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT) return 0;
        return tp_err(err, "ERROR: test plugin open: %s.", strerror(errno));
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size > 4 * 1024 * 1024) {
        close(fd);
        return tp_err(err, "ERROR: test plugin file is invalid.");
    }
    size_t n = (size_t)st.st_size;
    char *buf = malloc(n + 1);
    if (!buf) { close(fd); return tp_err(err, "ERROR: out of memory."); }
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r > 0) got += (size_t)r;
        else if (r < 0 && errno == EINTR) continue;
        else break;
    }
    close(fd);
    size_t hl = sizeof HEADER - 1;
    if (got != n || n < hl || memcmp(buf, HEADER, hl) != 0) {
        free(buf);
        return tp_err(err, "ERROR: test plugin file has a bad header.");
    }
    char *out = malloc(n - hl + 1);
    if (!out) { free(buf); return tp_err(err, "ERROR: out of memory."); }
    memcpy(out, buf + hl, n - hl);
    out[n - hl] = 0;
    free(buf);
    *data = out;
    *len = n - hl;
    return 0;
}

static int tp_save(KeplerMemoryBackend *self, const char *data, size_t len,
                   char **err) {
    if (tp_env_on("KEPLER_TEST_PLUGIN_SAVE_FAIL"))
        return tp_err(err, "ERROR: test plugin save failed");
    TpPriv *p = self->priv;
    char tmpl[PATH_MAX];
    if (snprintf(tmpl, sizeof tmpl, "%s.tmp-XXXXXX", p->path) >=
        (int)sizeof tmpl)
        return tp_err(err, "ERROR: test plugin path is too long.");
    int fd = mkstemp(tmpl);
    if (fd < 0)
        return tp_err(err, "ERROR: test plugin temp: %s.", strerror(errno));
    int bad = 0;
    if (fchmod(fd, 0600) != 0) bad = 1;
    size_t hl = sizeof HEADER - 1;
    if (!bad) {
        size_t off = 0;
        while (off < hl) {
            ssize_t w = write(fd, HEADER + off, hl - off);
            if (w > 0) off += (size_t)w;
            else if (w < 0 && errno == EINTR) continue;
            else { bad = 1; break; }
        }
    }
    if (!bad) {
        size_t off = 0;
        while (off < len) {
            ssize_t w = write(fd, data + off, len - off);
            if (w > 0) off += (size_t)w;
            else if (w < 0 && errno == EINTR) continue;
            else { bad = 1; break; }
        }
    }
    if (close(fd) != 0) bad = 1;
    if (bad || rename(tmpl, p->path) != 0) {
        unlink(tmpl);
        return tp_err(err, "ERROR: test plugin save failed: %s.",
                      strerror(errno));
    }
    return 0;
}

static const char *tp_location(KeplerMemoryBackend *self) {
    TpPriv *p = self->priv;
    return p ? p->path : NULL;
}

static void tp_close(KeplerMemoryBackend *self) {
    free(self->priv);
    self->priv = NULL;
}

int kepler_memory_backend_init(const char *dir, KeplerMemoryBackend *out,
                               char **err) {
    if (!out) return tp_err(err, "ERROR: test plugin NULL out.");
    memset(out, 0, sizeof *out);
    if (tp_env_on("KEPLER_TEST_PLUGIN_INIT_FAIL"))
        return tp_err(err, "ERROR: test plugin refused to initialise");
    if (mkdir_p(dir, err) != 0) return -1;
    TpPriv *p = calloc(1, sizeof *p);
    if (!p) return tp_err(err, "ERROR: out of memory.");
    if (snprintf(p->path, sizeof p->path, "%s/test-plugin.dat", dir) >=
        (int)sizeof p->path) {
        free(p);
        return tp_err(err, "ERROR: test plugin path is too long.");
    }
    out->abi_version = tp_env_on("KEPLER_TEST_PLUGIN_BAD_ABI")
                           ? KEPLER_MEMORY_BACKEND_ABI + 1
                           : KEPLER_MEMORY_BACKEND_ABI;
    out->name = "test-plugin";
    out->priv = p;
    out->load = tp_load;
    out->save = tp_save;
    out->location = tp_location;
    out->close = tp_close;
    return 0;
}
