// mcp.c — a small MCP client for the interactive chat.
// Frontend code: links into tools/chat and its test, not libkepler.
//
// Two transports: a child process with newline-delimited JSON-RPC on its
// stdin/stdout (stdio), and a Streamable HTTP endpoint (POST + JSON or SSE).
#include "mcp_internal.h"
#include "kl_platform.h"
#include "clocksub.h"
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- tiny JSON reader ------------------------------------------------------

char *mcp_member_str(KlJsonCur obj, const char *key) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return NULL;
    return kl_json_str(&v);
}

static char *member_raw(KlJsonCur obj, const char *key) {
    KlJsonCur v;
    if (!kl_json_member(obj, key, &v)) return NULL;
    return kl_asprintf("%.*s", (int)(v.e - v.p), v.p);
}

static char *json_escape(const char *s) {
    KlBuf b = {0};
    if (kl_json_escape(&b, s ? s : "")) { kl_buf_free(&b); return NULL; }
    if (!b.p) return strdup("");
    return b.p;
}

// ---- child process ---------------------------------------------------------

static int srv_read_line(Server *s, char **line, int timeout_ms) {
    long deadline = kllm_mono_ms() + timeout_ms;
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
        long left = deadline - kllm_mono_ms();
        if (left <= 0) return -1;
        int pr = kl_pipe_poll(s->out_fd, left > 500 ? 500 : (int)left);
        if (pr < 0) return -1;
        if (pr == 0) continue;
        char tmp[8192];
        long r = kl_pipe_read(s->out_fd, tmp, sizeof tmp);
        if (r < 0) return -1;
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
    if (s->in_fd != KL_PIPE_INVALID) kl_pipe_close(s->in_fd);
    if (s->out_fd != KL_PIPE_INVALID) kl_pipe_close(s->out_fd);
    s->in_fd = s->out_fd = KL_PIPE_INVALID;
    if (s->pid > 0) {
        kl_process_terminate_group(s->pid, 0);
        kl_sleep_ms(50);
        kl_process_terminate_group(s->pid, 1);
        kl_process_wait_pid(s->pid, NULL);
        s->pid = 0;
    }
}

static int srv_spawn(Server *s) {
    int debug = getenv("KLLM_MCP_DEBUG") != NULL;
#if defined(_WIN32)
    const char *av[] = { "cmd.exe", "/c", s->cmd, NULL };
#else
    const char *av[] = { "/bin/sh", "-c", s->cmd, NULL };
#endif
    KlPipeSpec spec = { 0 };
    spec.argv = av;
    spec.process_group = 1;
    spec.pipe_stdin = 1;
    spec.pipe_stdout = 1;
    spec.discard_stderr = !debug;
    KlPipeChild child;
    char perr[128] = "";
    if (kl_process_spawn_pipes(&spec, &child, perr, sizeof perr) != 0)
        return -1;
    // The seam marks the parent pipe ends CLOEXEC, so if the chat execs
    // itself (a model/ctx reload) the pipes close and the server does not
    // outlive this process.
    s->pid = child.pid;
    s->in_fd = child.in;
    s->out_fd = child.out;
    return 0;
}

// ---- JSON-RPC --------------------------------------------------------------

// Match one JSON-RPC message against `id`. Returns 0 when it is a different
// message (a notification or an unrelated id), 1 on a result, -1 on an error
// (with *result set to the error text).
int mcp_rpc_reply(const char *line, long long id, char **result) {
    KlJsonCur top = { line, line + strlen(line) };
    KlJsonCur idv;
    if (!kl_json_member(top, "id", &idv)) return 0;
    if (kl_json_ll(idv) != id) return 0;
    KlJsonCur errv;
    if (kl_json_member(top, "error", &errv)) {
        char *msg = mcp_member_str(errv, "message");
        if (result) *result = msg ? msg : kl_asprintf("server error");
        return -1;
    }
    KlJsonCur resv;
    if (!kl_json_member(top, "result", &resv)) return 0;
    if (result) *result = kl_asprintf("%.*s", (int)(resv.e - resv.p), resv.p);
    return 1;
}

static int srv_rpc(Server *s, const char *method, const char *params,
                   int timeout_ms, char **result) {
    if (result) *result = NULL;
    if (s->in_fd == KL_PIPE_INVALID || s->out_fd == KL_PIPE_INVALID) return -1;
    long long id = ++s->next_id;
    char *req = kl_asprintf(
        "{\"jsonrpc\":\"2.0\",\"id\":%lld,\"method\":\"%s\",\"params\":%s}\n",
        id, method, params ? params : "{}");
    if (!req) return -1;
    int wr = kl_pipe_write(s->in_fd, req, strlen(req)) < 0;
    free(req);
    if (wr) return -1;

    for (;;) {
        char *line = NULL;
        if (srv_read_line(s, &line, timeout_ms)) return -1;
        int rc = mcp_rpc_reply(line, id, result);
        free(line);
        if (rc) return rc > 0 ? 0 : -1;
    }
}

int mcp_parse_tool_list(Server *s, const char *res, const char *end,
                           char **next_cursor) {
    KlJsonCur r = { res, end };
    KlJsonCur tools;
    if (!kl_json_member(r, "tools", &tools)) return 0;
    KlJsonCur arr = tools, el;
    int got;
    while ((got = kl_json_arr_next(&arr, &el)) == 1) {
        char *name = mcp_member_str(el, "name");
        if (!name || !name[0]) { free(name); continue; }
        if (s->ntools >= MCP_MAX_TOOLS) { free(name); break; }
        char *desc = mcp_member_str(el, "description");
        char *schema = member_raw(el, "inputSchema");
        char *orig = strdup(name);
        size_t sl = strlen(s->name);
        char *exposed = (!strncmp(name, s->name, sl) && name[sl] == '_')
                      ? strdup(name)
                      : kl_asprintf("%s_%s", s->name, name);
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
            char *nw = kl_asprintf("%s_%d", exposed, attempt + 2);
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
    *next_cursor = mcp_member_str(r, "nextCursor");
    return 0;
}

static int srv_start(Server *s) {
    if (s->http) return mcp_http_start(s);
    if (srv_spawn(s)) {
        s->err = strdup("could not start the server");
        return -1;
    }
    char *res = NULL;
    const char *init =
        "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"kepler-chat\",\"version\":\"0.1\"}}";
    if (srv_rpc(s, "initialize", init, mcp_env_ms("KLLM_MCP_INIT_MS", MCP_INIT_MS), &res)) {
        s->err = res ? res : strdup("initialize failed");
        return -1;
    }
    free(res);
    // The server is ready to hear requests only after this notification.
    static const char note[] =
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n";
    if (kl_pipe_write(s->in_fd, note, sizeof note - 1) < 0) {
        s->err = strdup("server closed after initialize");
        return -1;
    }

    char *cursor = NULL;
    for (int page = 0; page < 64; page++) {
        char *params = NULL;
        if (cursor && *cursor) {
            char *ec = json_escape(cursor);
            params = ec ? kl_asprintf("{\"cursor\":\"%s\"}", ec) : NULL;
            free(ec);
        } else {
            params = strdup("{}");
        }
        free(cursor);
        cursor = NULL;
        if (!params) { s->err = strdup("out of memory"); return -1; }
        res = NULL;
        int rc = srv_rpc(s, "tools/list", params,
                         mcp_env_ms("KLLM_MCP_LIST_MS", MCP_LIST_MS), &res);
        free(params);
        if (rc) {
            s->err = res ? res : strdup("tools/list failed");
            return -1;
        }
        mcp_parse_tool_list(s, res, res + strlen(res), &cursor);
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
    char dir[PATH_MAX];
    if (kl_platform_app_dir(KLLM_APPDIR_CONFIG, "kepler", dir,
                            sizeof dir) != 0)
        return -1;
    int n = snprintf(out, cap, "%s/mcp.conf", dir);
    return n > 0 && (size_t)n < cap - 1 ? 0 : -1;
}

McpSet *mcp_open(const char *conf_path, char **err) {
    if (err) *err = NULL;
    // A server may die between our write and its read; never let that kill
    // the chat with SIGPIPE.
    kl_signal_ignore_pipe();
    FILE *f = conf_path && *conf_path ? fopen(conf_path, "rb") : NULL;
    if (!f) {
        if (err && conf_path && *conf_path)
            *err = kl_asprintf("cannot read %s: %s", conf_path, strerror(errno));
        return NULL;
    }
    McpSet *set = calloc(1, sizeof *set);
    if (!set) { fclose(f); return NULL; }

    char line[4096];
    while (fgets(line, sizeof line, f)) {
        char *s = kl_trim(line);
        if (!*s || *s == '#') continue;
        if (set->n >= MCP_MAX_SERVERS) break;
        char *sp = s;
        while (*sp && *sp != ' ' && *sp != '\t') sp++;
        if (!*sp) continue;
        *sp++ = 0;
        sp = kl_trim(sp);
        if (!*sp) continue;
        Server *srv = &set->v[set->n];
        srv->name = strdup(s);
        srv->cmd = strdup(sp);
        srv->in_fd = srv->out_fd = KL_PIPE_INVALID;
        if (!strncasecmp(sp, "http://", 7) ||
            !strncasecmp(sp, "https://", 8)) {
            srv->http = 1;
            mcp_parse_http_url(srv, sp);   // keeps srv->err when the URL is bad
        }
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
        mcp_http_delete(s);
        srv_close(s);
        free(s->name);
        free(s->cmd);
        free(s->host);
        free(s->port);
        free(s->path);
        free(s->session);
        free(s->proto);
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
        *out = kl_asprintf("ERROR: no MCP tool named \"%s\".", name ? name : "");
        return -1;
    }
    if (!s->ok) {
        *out = kl_asprintf("ERROR: MCP server \"%s\" is not running: %s",
                         s->name, s->err ? s->err : "unknown error");
        return -1;
    }
    char *en = json_escape(tool->orig);
    if (!en) { *out = strdup("ERROR: out of memory"); return -1; }
    const char *a = args && *args ? args : "{}";
    char *params = kl_asprintf("{\"name\":\"%s\",\"arguments\":%s}", en, a);
    free(en);
    if (!params) { *out = strdup("ERROR: out of memory"); return -1; }

    char *res = NULL;
    int rc = s->http
        ? mcp_http_rpc(s, "tools/call", params,
                   mcp_env_ms("KLLM_MCP_CALL_MS", MCP_CALL_MS), 1, &res)
        : srv_rpc(s, "tools/call", params,
                  mcp_env_ms("KLLM_MCP_CALL_MS", MCP_CALL_MS), &res);
    free(params);
    if (getenv("KLLM_MCP_DEBUG") && res)
        fprintf(stderr, "mcp <- %s\n", res);
    if (rc) {
        *out = res ? res : strdup("ERROR: MCP call failed");
        return -1;
    }

    KlJsonCur r = { res, res + strlen(res) };
    int is_err = 0;
    KlJsonCur ev;
    if (kl_json_member(r, "isError", &ev)) {
        long long b = kl_json_ll(ev);
        is_err = b == 1 || (ev.p < ev.e && *ev.p == 't');
    }
    size_t cap = 256, n = 0;
    char *text = malloc(cap);
    if (!text) { free(res); *out = strdup("ERROR: out of memory"); return -1; }
    text[0] = 0;
    KlJsonCur content;
    if (kl_json_member(r, "content", &content)) {
        KlJsonCur arr = content, el;
        int got;
        while ((got = kl_json_arr_next(&arr, &el)) == 1) {
            char *piece = NULL;
            char *type = mcp_member_str(el, "type");
            if (type && !strcmp(type, "text")) piece = mcp_member_str(el, "text");
            free(type);
            if (!piece) piece = kl_asprintf("%.*s", (int)(el.e - el.p), el.p);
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

// ---- automatic engram recall ----------------------------------------------

int mcp_engram_project(char *out, size_t cap) {
    if (!out || !cap) return -1;
    const char *p = getenv("KEPLER_ENGRAM_PROJECT");
    if (!p || !*p) p = getenv("KEPLER_PROJECT");
    if (p && *p) {
        snprintf(out, cap, "%s", p);
        return 0;
    }
    char cwd[2048];
    if (kl_platform_cwd(cwd, sizeof cwd) == 0) {
        char *base = strrchr(cwd, '/');
#if defined(_WIN32)
        char *bs = strrchr(cwd, '\\');
        if (!base || (bs && bs > base)) base = bs;
#endif
        const char *name = base ? base + 1 : cwd;
        if (*name) {
            snprintf(out, cap, "%s", name);
            return 0;
        }
    }
    snprintf(out, cap, "general");
    return 0;
}

int mcp_engram_recall(McpSet *set, const char *query, int limit, char **out) {
    if (out) *out = NULL;
    if (!out || !set || !query) return -1;
    const char *auto_env = getenv("KEPLER_ENGRAM_AUTO");
    if (auto_env && !strcmp(auto_env, "0")) return -1;
    if (limit <= 0) limit = 5;
    if (limit > 20) limit = 20;
    const char *tool = NULL;
    if (mcp_owns(set, "engram_context")) tool = "engram_context";
    else if (mcp_owns(set, "engram_search")) tool = "engram_search";
    else return -1;
    char project[256];
    mcp_engram_project(project, sizeof project);
    size_t qn = strlen(query);
    if (qn > 500) qn = 500;
    char *q = malloc(qn + 1);
    if (!q) return -1;
    memcpy(q, query, qn);
    q[qn] = 0;
    KlBuf args = {0};
    int bad = kl_buf_s(&args, "{\"project\":") != 0;
    bad |= kl_json_quote(&args, project) != 0;
    bad |= kl_buf_s(&args, ",\"query\":") != 0;
    bad |= kl_json_quote(&args, q) != 0;
    bad |= kl_buf_addf(&args, ",\"limit\":%d}", limit) != 0;
    free(q);
    if (bad) { kl_buf_free(&args); return -1; }
    char *res = NULL;
    int rc = mcp_call(set, tool, args.p ? args.p : "{}", &res);
    kl_buf_free(&args);
    if (rc != 0 || !res) {
        free(res);
        return -1;
    }
    // Trim surrounding whitespace; skip empty/negative answers.
    char *p = res;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    size_t n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' ||
                     p[n - 1] == '\r' || p[n - 1] == '\n'))
        p[--n] = 0;
    if (!*p || !strncmp(p, "(no ", 4) || !strncmp(p, "(engram", 7)) {
        free(res);
        return -1;
    }
    *out = strdup(p);
    free(res);
    return *out ? 0 : -1;
}

// ---- detection -------------------------------------------------------------

int mcp_have_program(const char *prog) {
    return kl_path_find_exe(prog, NULL, 0) == 0;
}

static int dirname_parents(char *path) {
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        kl_dir_create_p(path, 0755, NULL, 0);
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
        char *s = kl_trim(line);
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
