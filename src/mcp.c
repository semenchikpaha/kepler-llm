// mcp.c — a small MCP client over stdio for the interactive chat.
// Frontend code: links into tools/chat and its test, not libkepler.
#include "mcp.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MCP_LINE_MAX     (8u * 1024 * 1024)
#define MCP_INIT_MS      15000
#define MCP_LIST_MS      15000
#define MCP_CALL_MS      120000
#define MCP_MAX_SERVERS  16
#define MCP_MAX_TOOLS    256
#define MCP_NAME_MAX     63

typedef struct {
    char *name, *cmd;
    pid_t pid;
    int in_fd, out_fd;
    long long next_id;
    int ok;
    char *err;
    McpTool *tools;
    int ntools;
    char *rb;                 // read buffer with an unfinished line
    size_t rn, rcap;
} Server;

struct McpSet { Server v[MCP_MAX_SERVERS]; int n; };

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// Tests shorten the waits; the defaults are generous because a server may
// start a Python interpreter before answering.
static int env_ms(const char *name, int def) {
    const char *e = getenv(name);
    if (e && *e) {
        int v = atoi(e);
        if (v > 0) return v;
    }
    return def;
}

static char *fmt_alloc(const char *fmt, ...) {
    va_list ap, aq;
    va_start(ap, fmt);
    va_copy(aq, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(aq); return NULL; }
    char *s = malloc((size_t)n + 1);
    if (s) vsnprintf(s, (size_t)n + 1, fmt, aq);
    va_end(aq);
    return s;
}

// ---- tiny JSON reader ------------------------------------------------------
// Span-based: a Cur is always a subrange of the original message. Copying is
// only done for short strings (keys, names, text) and for the final values we
// hand back.

typedef struct { const char *p, *e; } Cur;

static void c_ws(Cur *c) {
    while (c->p < c->e && (*c->p == ' ' || *c->p == '\t' ||
                          *c->p == '\n' || *c->p == '\r')) c->p++;
}

static int c_skip(const char *p, const char *e, const char **out, int depth) {
    if (depth > 64) return -1;
    Cur c = { p, e };
    c_ws(&c);
    if (c.p >= c.e) return -1;
    if (*c.p == '"') {
        c.p++;
        while (c.p < c.e && *c.p != '"') {
            if (*c.p == '\\') { c.p++; if (c.p >= c.e) return -1; }
            c.p++;
        }
        if (c.p >= c.e) return -1;
        c.p++;
        *out = c.p;
        return 0;
    }
    if (*c.p == '{' || *c.p == '[') {
        char open = *c.p, close = open == '{' ? '}' : ']';
        c.p++;
        c_ws(&c);
        if (c.p < c.e && *c.p == close) { c.p++; *out = c.p; return 0; }
        for (;;) {
            if (open == '{') {
                c_ws(&c);
                if (c.p >= c.e || *c.p != '"') return -1;
                const char *kp = NULL;
                if (c_skip(c.p, c.e, &kp, depth + 1)) return -1;
                c.p = kp;
                c_ws(&c);
                if (c.p >= c.e || *c.p != ':') return -1;
                c.p++;
            }
            const char *vp = NULL;
            if (c_skip(c.p, c.e, &vp, depth + 1)) return -1;
            c.p = vp;
            c_ws(&c);
            if (c.p >= c.e) return -1;
            if (*c.p == ',') { c.p++; continue; }
            if (*c.p == close) { c.p++; *out = c.p; return 0; }
            return -1;
        }
    }
    // number / true / false / null
    const char *s = c.p;
    while (c.p < c.e && *c.p != ',' && *c.p != ']' && *c.p != '}' &&
           *c.p != ' ' && *c.p != '\t' && *c.p != '\n' && *c.p != '\r') c.p++;
    if (c.p == s) return -1;
    *out = c.p;
    return 0;
}

static char *c_str(Cur *c) {
    c_ws(c);
    if (c->p >= c->e || *c->p != '"') return NULL;
    const char *p = c->p + 1;
    size_t cap = 64, n = 0;
    char *s = malloc(cap);
    if (!s) return NULL;
    while (p < c->e && *p != '"') {
        unsigned char ch = (unsigned char)*p++;
        char tmp[8];
        size_t tn = 1;
        tmp[0] = (char)ch;
        if (ch == '\\' && p < c->e) {
            char esc = *p++;
            switch (esc) {
            case 'n': tmp[0] = '\n'; break;
            case 'r': tmp[0] = '\r'; break;
            case 't': tmp[0] = '\t'; break;
            case 'b': tmp[0] = '\b'; break;
            case 'f': tmp[0] = '\f'; break;
            case '"': tmp[0] = '"'; break;
            case '\\': tmp[0] = '\\'; break;
            case '/': tmp[0] = '/'; break;
            case 'u': {
                unsigned cp = 0; int okhex = 1;
                for (int i = 0; i < 4; i++) {
                    if (p + i >= c->e) { okhex = 0; break; }
                    char h = p[i];
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                    else { okhex = 0; break; }
                }
                if (okhex) {
                    p += 4;
                    if (cp >= 0xD800 && cp <= 0xDFFF) cp = 0xFFFD;
                    if (cp <= 0x7F) { tmp[0] = (char)cp; tn = 1; }
                    else if (cp <= 0x7FF) {
                        tmp[0] = (char)(0xC0 | (cp >> 6));
                        tmp[1] = (char)(0x80 | (cp & 0x3F)); tn = 2;
                    } else {
                        tmp[0] = (char)(0xE0 | (cp >> 12));
                        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        tmp[2] = (char)(0x80 | (cp & 0x3F)); tn = 3;
                    }
                } else {
                    tmp[0] = '?';
                }
                break;
            }
            default: tmp[0] = esc; break;
            }
        }
        if (n + tn + 1 > cap) {
            cap = (n + tn + 1) * 2;
            char *np = realloc(s, cap);
            if (!np) { free(s); return NULL; }
            s = np;
        }
        memcpy(s + n, tmp, tn);
        n += tn;
    }
    if (p >= c->e || *p != '"') { free(s); return NULL; }
    c->p = p + 1;
    s[n] = 0;
    return s;
}

static int c_member(Cur obj, const char *key, Cur *val) {
    Cur c = obj;
    c_ws(&c);
    if (c.p >= c.e || *c.p != '{') return 0;
    c.p++;
    for (;;) {
        c_ws(&c);
        if (c.p >= c.e || *c.p == '}') return 0;
        Cur kc = c;
        char *k = c_str(&kc);
        if (!k) return 0;
        int match = !strcmp(k, key);
        free(k);
        c = kc;
        c_ws(&c);
        if (c.p >= c.e || *c.p != ':') return 0;
        c.p++;
        Cur v = c;
        const char *end = NULL;
        if (c_skip(v.p, v.e, &end, 0)) return 0;
        v.e = end;
        c_ws(&v);               // drop the whitespace before the value
        if (match) { *val = v; return 1; }
        c.p = end;
        c_ws(&c);
        if (c.p < c.e && *c.p == ',') { c.p++; continue; }
        return 0;
    }
}

static char *member_str(Cur obj, const char *key) {
    Cur v;
    if (!c_member(obj, key, &v)) return NULL;
    return c_str(&v);
}

static char *member_raw(Cur obj, const char *key) {
    Cur v;
    if (!c_member(obj, key, &v)) return NULL;
    return fmt_alloc("%.*s", (int)(v.e - v.p), v.p);
}

// 1 = element, 0 = end, -1 = malformed.
static int c_arr_next(Cur *arr, Cur *elem) {
    c_ws(arr);
    if (arr->p >= arr->e) return -1;
    if (*arr->p == '[') arr->p++;
    else if (*arr->p == ',') arr->p++;
    else return -1;
    c_ws(arr);
    if (arr->p >= arr->e) return -1;
    if (*arr->p == ']') { arr->p++; return 0; }
    const char *end = NULL;
    if (c_skip(arr->p, arr->e, &end, 0)) return -1;
    elem->p = arr->p;
    elem->e = end;
    arr->p = end;
    return 1;
}

static long long cur_ll(Cur v) {
    char b[32];
    size_t n = (size_t)(v.e - v.p);
    if (n >= sizeof b) return -1;
    memcpy(b, v.p, n);
    b[n] = 0;
    errno = 0;
    char *end = NULL;
    long long x = strtoll(b, &end, 10);
    if (errno || end == b) return -1;
    return x;
}

static char *json_escape(const char *s) {
    size_t cap = strlen(s) * 2 + 8, n = 0;
    char *out = malloc(cap);
    if (!out) return NULL;
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        const char *rep = NULL;
        char tmp[8];
        if (c == '"') rep = "\\\"";
        else if (c == '\\') rep = "\\\\";
        else if (c == '\n') rep = "\\n";
        else if (c == '\r') rep = "\\r";
        else if (c == '\t') rep = "\\t";
        else if (c < 0x20 || c == 0x7F) {
            snprintf(tmp, sizeof tmp, "\\u%04x", c);
            rep = tmp;
        }
        size_t rl = rep ? strlen(rep) : 1;
        if (n + rl + 1 > cap) {
            cap = (n + rl + 1) * 2;
            char *np = realloc(out, cap);
            if (!np) { free(out); return NULL; }
            out = np;
        }
        if (rep) memcpy(out + n, rep, rl);
        else out[n] = (char)c;
        n += rl;
    }
    out[n] = 0;
    return out;
}

// ---- child process ---------------------------------------------------------

static int write_all(int fd, const char *s, size_t n) {
    while (n) {
        ssize_t w = write(fd, s, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        s += w;
        n -= (size_t)w;
    }
    return 0;
}

static int srv_read_line(Server *s, char **line, int timeout_ms) {
    long deadline = now_ms() + timeout_ms;
    for (;;) {
        for (size_t i = 0; i < s->rn; i++) {
            if (s->rb[i] != '\n') continue;
            size_t len = i;
            if (len && s->rb[len - 1] == '\r') len--;
            char *out = malloc(len + 1);
            if (!out) return -1;
            memcpy(out, s->rb, len);
            out[len] = 0;
            memmove(s->rb, s->rb + i + 1, s->rn - i - 1);
            s->rn -= i + 1;
            *line = out;
            return 0;
        }
        if (s->rn > MCP_LINE_MAX) return -1;
        long left = deadline - now_ms();
        if (left <= 0) return -1;
        struct pollfd p = { s->out_fd, POLLIN, 0 };
        int pr = poll(&p, 1, left > 500 ? 500 : (int)left);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;
        char tmp[8192];
        ssize_t r = read(s->out_fd, tmp, sizeof tmp);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN) continue;
            return -1;
        }
        if (r == 0) return -1;
        if (s->rn + (size_t)r + 1 > s->rcap) {
            size_t c = (s->rn + (size_t)r + 1) * 2;
            char *np = realloc(s->rb, c);
            if (!np) return -1;
            s->rb = np;
            s->rcap = c;
        }
        memcpy(s->rb + s->rn, tmp, (size_t)r);
        s->rn += (size_t)r;
    }
}

static void srv_close(Server *s) {
    if (s->in_fd > 0) close(s->in_fd);
    if (s->out_fd > 0) close(s->out_fd);
    s->in_fd = s->out_fd = -1;
    if (s->pid > 0) {
        kill(-s->pid, SIGTERM);
        usleep(50 * 1000);
        kill(-s->pid, SIGKILL);
        int status = 0;
        waitpid(s->pid, &status, 0);
        s->pid = 0;
    }
}

static int srv_spawn(Server *s) {
    int pin[2], pout[2];
    if (pipe(pin) || pipe(pout)) {
        if (pin[0] > 0) { close(pin[0]); close(pin[1]); }
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(pin[0]); close(pin[1]);
        close(pout[0]); close(pout[1]);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(pin[0], STDIN_FILENO);
        dup2(pout[1], STDOUT_FILENO);
        if (!getenv("KLLM_MCP_DEBUG")) {
            int nul = open("/dev/null", O_WRONLY);
            if (nul >= 0) { dup2(nul, STDERR_FILENO); close(nul); }
        }
        close(pin[0]); close(pin[1]);
        close(pout[0]); close(pout[1]);
        execl("/bin/sh", "sh", "-c", s->cmd, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    close(pin[0]);
    close(pout[1]);
    s->pid = pid;
    s->in_fd = pin[1];
    s->out_fd = pout[0];
    // If the chat execs itself (a model/ctx reload), the pipes must close so
    // the server does not outlive this process.
    fcntl(s->in_fd, F_SETFD, FD_CLOEXEC);
    fcntl(s->out_fd, F_SETFD, FD_CLOEXEC);
    return 0;
}

// ---- JSON-RPC --------------------------------------------------------------

static int srv_rpc(Server *s, const char *method, const char *params,
                   int timeout_ms, char **result) {
    if (result) *result = NULL;
    if (s->in_fd < 0 || s->out_fd < 0) return -1;
    long long id = ++s->next_id;
    char *req = fmt_alloc(
        "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"method\":\"%s\",\"params\":%s}\n",
        id, method, params ? params : "{}");
    if (!req) return -1;
    int wr = write_all(s->in_fd, req, strlen(req));
    free(req);
    if (wr) return -1;

    for (;;) {
        char *line = NULL;
        if (srv_read_line(s, &line, timeout_ms)) return -1;
        Cur top = { line, line + strlen(line) };
        Cur idv;
        long long rid = -1;
        if (c_member(top, "id", &idv)) rid = cur_ll(idv);
        if (rid != id) { free(line); continue; }
        Cur errv;
        if (c_member(top, "error", &errv)) {
            char *msg = member_str(errv, "message");
            if (result) *result = msg ? msg : fmt_alloc("server error");
            free(line);
            return -1;
        }
        Cur resv;
        if (!c_member(top, "result", &resv)) { free(line); continue; }
        if (result) *result = fmt_alloc("%.*s", (int)(resv.e - resv.p), resv.p);
        free(line);
        return result && !*result ? -1 : 0;
    }
}

static int parse_tool_list(Server *s, const char *res, const char *end,
                           char **next_cursor) {
    Cur r = { res, end };
    Cur tools;
    if (!c_member(r, "tools", &tools)) return 0;
    Cur arr = tools, el;
    int got;
    while ((got = c_arr_next(&arr, &el)) == 1) {
        char *name = member_str(el, "name");
        if (!name || !name[0]) { free(name); continue; }
        if (s->ntools >= MCP_MAX_TOOLS) { free(name); break; }
        char *desc = member_str(el, "description");
        char *schema = member_raw(el, "inputSchema");
        char *orig = strdup(name);
        size_t sl = strlen(s->name);
        char *exposed = (!strncmp(name, s->name, sl) && name[sl] == '_')
                      ? strdup(name)
                      : fmt_alloc("%s_%s", s->name, name);
        if (!orig || !exposed) { free(name); free(desc); free(schema); free(orig); free(exposed); break; }
        // Tool names go into the model's markup: keep them simple.
        for (char *p = exposed; *p; p++)
            if (!isalnum((unsigned char)*p) && *p != '_') *p = '_';
        if (strlen(exposed) > MCP_NAME_MAX) exposed[MCP_NAME_MAX] = 0;
        // A collision would make tool_index ambiguous; suffix it.
        for (int attempt = 0; attempt < 100; attempt++) {
            int clash = 0;
            for (int i = 0; i < s->ntools; i++)
                if (!strcmp(s->tools[i].name, exposed)) { clash = 1; break; }
            if (!clash) break;
            char *nw = fmt_alloc("%s_%d", exposed, attempt + 2);
            if (!nw) break;
            free(exposed);
            exposed = nw;
        }
        s->tools[s->ntools].name = exposed;
        s->tools[s->ntools].orig = orig;
        s->tools[s->ntools].description = desc ? desc : strdup("");
        s->tools[s->ntools].schema = schema ? schema : strdup("{}");
        s->ntools++;
        free(name);
    }
    *next_cursor = member_str(r, "nextCursor");
    return 0;
}

static int srv_start(Server *s) {
    if (srv_spawn(s)) {
        s->err = strdup("could not start the server");
        return -1;
    }
    char *res = NULL;
    const char *init =
        "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"kepler-chat\",\"version\":\"0.1\"}}";
    if (srv_rpc(s, "initialize", init, env_ms("KLLM_MCP_INIT_MS", MCP_INIT_MS), &res)) {
        s->err = res ? res : strdup("initialize failed");
        return -1;
    }
    free(res);
    // The server is ready to hear requests only after this notification.
    static const char note[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n";
    if (write_all(s->in_fd, note, sizeof note - 1)) {
        s->err = strdup("server closed after initialize");
        return -1;
    }

    char *cursor = NULL;
    for (int page = 0; page < 64; page++) {
        char *params = cursor && *cursor
            ? fmt_alloc("{\"cursor\":\"%s\"}", cursor) : strdup("{}");
        free(cursor);
        cursor = NULL;
        if (!params) { s->err = strdup("out of memory"); return -1; }
        res = NULL;
        int rc = srv_rpc(s, "tools/list", params,
                         env_ms("KLLM_MCP_LIST_MS", MCP_LIST_MS), &res);
        free(params);
        if (rc) {
            s->err = res ? res : strdup("tools/list failed");
            return -1;
        }
        parse_tool_list(s, res, res + strlen(res), &cursor);
        free(res);
        if (!cursor || !*cursor) break;
    }
    free(cursor);
    s->ok = 1;
    return 0;
}

// ---- config ----------------------------------------------------------------

int mcp_config_path(char *out, size_t cap) {
    const char *e = getenv("KLLM_MCP_CONFIG");
    if (e && *e) return snprintf(out, cap, "%s", e) < (int)cap - 1 ? 0 : -1;
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    int n;
    if (xdg && *xdg) n = snprintf(out, cap, "%s/kepler/mcp.conf", xdg);
    else n = snprintf(out, cap, "%s/.config/kepler/mcp.conf", home && *home ? home : "");
    return n > 0 && (size_t)n < cap - 1 ? 0 : -1;
}

static char *trim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' ||
                 s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    return s;
}

McpSet *mcp_open(const char *conf_path, char **err) {
    if (err) *err = NULL;
    // A server may die between our write and its read; never let that kill
    // the chat with SIGPIPE.
    signal(SIGPIPE, SIG_IGN);
    FILE *f = conf_path && *conf_path ? fopen(conf_path, "rb") : NULL;
    if (!f) {
        if (err && conf_path && *conf_path)
            *err = fmt_alloc("cannot read %s: %s", conf_path, strerror(errno));
        return NULL;
    }
    McpSet *set = calloc(1, sizeof *set);
    if (!set) { fclose(f); return NULL; }

    char line[4096];
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line);
        if (!*s || *s == '#') continue;
        if (set->n >= MCP_MAX_SERVERS) break;
        char *sp = s;
        while (*sp && *sp != ' ' && *sp != '\t') sp++;
        if (!*sp) continue;
        *sp++ = 0;
        sp = trim(sp);
        if (!*sp) continue;
        Server *srv = &set->v[set->n];
        srv->name = strdup(s);
        srv->cmd = strdup(sp);
        srv->in_fd = srv->out_fd = -1;
        if (!srv->name || !srv->cmd) {
            free(srv->name); free(srv->cmd);
            continue;
        }
        srv->tools = calloc(MCP_MAX_TOOLS, sizeof *srv->tools);
        if (!srv->tools) {
            free(srv->name); free(srv->cmd);
            continue;
        }
        set->n++;
    }
    fclose(f);

    for (int i = 0; i < set->n; i++)
        if (srv_start(&set->v[i]) != 0)
            srv_close(&set->v[i]);   // keep the entry so /mcp can explain

    // A file with only comments/no valid lines is the same as no servers.
    if (set->n == 0) { mcp_close(set); return NULL; }
    return set;
}

void mcp_close(McpSet *set) {
    if (!set) return;
    for (int i = 0; i < set->n; i++) {
        Server *s = &set->v[i];
        srv_close(s);
        free(s->name);
        free(s->cmd);
        free(s->err);
        free(s->rb);
        for (int t = 0; t < s->ntools; t++) {
            free(s->tools[t].name);
            free(s->tools[t].orig);
            free(s->tools[t].description);
            free(s->tools[t].schema);
        }
        free(s->tools);
    }
    free(set);
}

int mcp_server_count(const McpSet *set) { return set ? set->n : 0; }

const char *mcp_server_name(const McpSet *set, int i) {
    return set && i >= 0 && i < set->n ? set->v[i].name : "";
}

const char *mcp_server_cmd(const McpSet *set, int i) {
    return set && i >= 0 && i < set->n ? set->v[i].cmd : "";
}

int mcp_server_ok(const McpSet *set, int i) {
    return set && i >= 0 && i < set->n ? set->v[i].ok : 0;
}

const char *mcp_server_error(const McpSet *set, int i) {
    return set && i >= 0 && i < set->n && set->v[i].err ? set->v[i].err : "";
}

int mcp_server_ntools(const McpSet *set, int i) {
    return set && i >= 0 && i < set->n ? set->v[i].ntools : 0;
}

int mcp_tool_count(const McpSet *set) {
    int n = 0;
    if (!set) return 0;
    for (int i = 0; i < set->n; i++) n += set->v[i].ntools;
    return n;
}

const McpTool *mcp_tool_at(const McpSet *set, int idx) {
    if (!set || idx < 0) return NULL;
    for (int i = 0; i < set->n; i++) {
        if (idx < set->v[i].ntools) return &set->v[i].tools[idx];
        idx -= set->v[i].ntools;
    }
    return NULL;
}

static Server *server_for_tool(McpSet *set, const char *name, McpTool **tool) {
    if (!set || !name) return NULL;
    for (int i = 0; i < set->n; i++)
        for (int t = 0; t < set->v[i].ntools; t++)
            if (!strcmp(set->v[i].tools[t].name, name)) {
                if (tool) *tool = &set->v[i].tools[t];
                return &set->v[i];
            }
    return NULL;
}

int mcp_owns(const McpSet *set, const char *exposed_name) {
    return server_for_tool((McpSet *)set, exposed_name, NULL) != NULL;
}

int mcp_call(McpSet *set, const char *name, const char *args, char **out) {
    if (out) *out = NULL;
    if (!out) return -1;
    McpTool *tool = NULL;
    Server *s = server_for_tool(set, name, &tool);
    if (!s || !tool) {
        *out = fmt_alloc("ERROR: no MCP tool named \"%s\".", name ? name : "");
        return -1;
    }
    if (!s->ok) {
        *out = fmt_alloc("ERROR: MCP server \"%s\" is not running: %s",
                         s->name, s->err ? s->err : "unknown error");
        return -1;
    }
    char *en = json_escape(tool->orig);
    if (!en) { *out = strdup("ERROR: out of memory"); return -1; }
    const char *a = args && *args ? args : "{}";
    char *params = fmt_alloc("{\"name\":\"%s\",\"arguments\":%s}", en, a);
    free(en);
    if (!params) { *out = strdup("ERROR: out of memory"); return -1; }

    char *res = NULL;
    int rc = srv_rpc(s, "tools/call", params,
                     env_ms("KLLM_MCP_CALL_MS", MCP_CALL_MS), &res);
    free(params);
    if (getenv("KLLM_MCP_DEBUG") && res)
        fprintf(stderr, "mcp <- %s\n", res);
    if (rc) {
        *out = res ? res : strdup("ERROR: MCP call failed");
        return -1;
    }

    Cur r = { res, res + strlen(res) };
    int is_err = 0;
    Cur ev;
    if (c_member(r, "isError", &ev)) {
        long long b = cur_ll(ev);
        is_err = b == 1 || (ev.p < ev.e && *ev.p == 't');
    }
    size_t cap = 256, n = 0;
    char *text = malloc(cap);
    if (!text) { free(res); *out = strdup("ERROR: out of memory"); return -1; }
    text[0] = 0;
    Cur content;
    if (c_member(r, "content", &content)) {
        Cur arr = content, el;
        int got;
        while ((got = c_arr_next(&arr, &el)) == 1) {
            char *piece = NULL;
            char *type = member_str(el, "type");
            if (type && !strcmp(type, "text")) piece = member_str(el, "text");
            free(type);
            if (!piece) piece = fmt_alloc("%.*s", (int)(el.e - el.p), el.p);
            if (!piece) continue;
            size_t pn = strlen(piece);
            if (n + pn + 2 > cap) {
                cap = (n + pn + 2) * 2;
                char *np = realloc(text, cap);
                if (!np) { free(piece); break; }
                text = np;
            }
            if (n) text[n++] = '\n';
            memcpy(text + n, piece, pn);
            n += pn;
            text[n] = 0;
            free(piece);
        }
    }
    if (n == 0) {
        char *raw = member_raw(r, "structuredContent");
        free(text);
        text = raw ? raw : strdup("");
        if (!text) { free(res); *out = strdup("ERROR: out of memory"); return -1; }
    }
    free(res);
    if (n == 0 && !text[0]) {
        free(text);
        *out = strdup("(no output)");
        return 0;
    }
    *out = text;
    return is_err ? -1 : 0;
}

// ---- detection -------------------------------------------------------------

int mcp_have_program(const char *prog) {
    if (!prog || !*prog) return 0;
    if (strchr(prog, '/')) return access(prog, X_OK) == 0;
    const char *path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    char buf[4096];
    const char *p = path;
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        if (len < sizeof buf - 1) {
            memcpy(buf, p, len);
            buf[len] = 0;
            char full[4224];
            snprintf(full, sizeof full, "%s/%s", len ? buf : ".", prog);
            if (access(full, X_OK) == 0) return 1;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return 0;
}

static int dirname_parents(char *path) {
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(path, 0755);
        *p = '/';
    }
    return 0;
}

int mcp_conf_has(const char *conf_path, const char *name) {
    FILE *f = conf_path && *conf_path ? fopen(conf_path, "rb") : NULL;
    if (!f) return 0;
    char line[4096];
    int found = 0;
    while (!found && fgets(line, sizeof line, f)) {
        char *s = trim(line);
        if (!*s || *s == '#') continue;
        char *sp = s;
        while (*sp && *sp != ' ' && *sp != '\t') sp++;
        if (*sp) *sp = 0;
        if (!strcmp(s, name)) found = 1;
    }
    fclose(f);
    return found;
}

int mcp_add_engram(const char *conf_path) {
    if (!conf_path || !*conf_path) return -1;
    if (mcp_conf_has(conf_path, "engram")) return 0;
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", conf_path);
    dirname_parents(tmp);
    // Preserve a missing final newline instead of gluing the new line to it.
    int need_nl = 0;
    FILE *r = fopen(conf_path, "rb");
    if (r) {
        if (fseek(r, 0, SEEK_END) == 0) {
            long sz = ftell(r);
            if (sz > 0) {
                fseek(r, -1, SEEK_END);
                need_nl = fgetc(r) != '\n';
            }
        }
        fclose(r);
    }
    FILE *f = fopen(conf_path, "ab");
    if (!f) return -1;
    if (need_nl) fputc('\n', f);
    fputs("engram engram serve\n", f);
    int bad = fclose(f) != 0;
    return bad ? -1 : 0;
}
