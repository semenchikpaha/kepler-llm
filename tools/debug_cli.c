// debug_cli.c — see debug_cli.h.
#include "debug_cli.h"
#include "gpu.h"
#include "format_contracts.h"
#include "op_registry.h"
#include "onnx_exec.h"
#include "manifest_schema.h"
#include "model_dir.h"
#include "kl_platform.h"
#include "device_provider.h"
#include "resolved_plan.h"
#include "kernel_manifest.h"
#include "kl_util.h"
#include "session_log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *home_dir(void) {
    static KL_THREAD_LOCAL char buf[PATH_MAX];
    if (kl_platform_home_dir(buf, sizeof buf) == 0) return buf;
    return ".";
}

static void json_str(FILE *f, const char *s) {
    fputc('"', f);
    kl_json_fput(f, s);
    fputc('"', f);
}

static void app_dir(KllmAppDir which, char *out, size_t cap) {
    if (kl_platform_app_dir(which, "kepler", out, cap) != 0)
        snprintf(out, cap, "%s", ".");
}

static void config_file(const char *env_name, const char *name,
                        const char *config_dir, char *out, size_t cap) {
    const char *e = getenv(env_name);
    if (e && *e) { snprintf(out, cap, "%s", e); return; }
    snprintf(out, cap, "%s/%s", config_dir, name);
}

typedef struct {
    const char *key;
    char value[1024];
    int file;          // 1 = a file whose existence matters
} PathRow;

static int cmd_paths(const KeplerConfig *c, int json) {
    char data[1024], cache[1024], config[1024], state[1024];
    app_dir(KLLM_APPDIR_DATA, data, sizeof data);
    app_dir(KLLM_APPDIR_CACHE, cache, sizeof cache);
    app_dir(KLLM_APPDIR_CONFIG, config, sizeof config);
    app_dir(KLLM_APPDIR_STATE, state, sizeof state);
    char tmp[1024], runs[1200], sessions[1200], chatc[1200], mcpc[1200], exe[1200];
    if (kl_platform_tmp_dir(tmp, sizeof tmp) != 0) snprintf(tmp, sizeof tmp, "%s", ".");
    snprintf(runs, sizeof runs, "%s/runs", data);
    if (slog_default_dir(sessions, sizeof sessions) != 0)
        snprintf(sessions, sizeof sessions, "%s/sessions", data);
    config_file("KLLM_CHAT_CONFIG", "chat.conf", config, chatc, sizeof chatc);
    config_file("KLLM_MCP_CONFIG", "mcp.conf", config, mcpc, sizeof mcpc);
    if (kl_platform_self_exe(exe, sizeof exe) != 0)
        snprintf(exe, sizeof exe, "kepler");

    PathRow rows[] = {
        { "home",         "",        0 },
        { "data",         "",        0 },
        { "cache",        "",        0 },
        { "config",       "",        0 },
        { "state",        "",        0 },
        { "tmp",          "",        0 },
        { "models",       "",        0 },
        { "runs",         "",        0 },
        { "sessions",     "",        0 },
        { "chat_config",  "",        1 },
        { "mcp_config",   "",        1 },
        { "kepler_config","",        1 },
        { "exe",          "",        0 },
    };
    snprintf(rows[0].value, sizeof rows[0].value, "%s", home_dir());
    snprintf(rows[1].value, sizeof rows[1].value, "%s", data);
    snprintf(rows[2].value, sizeof rows[2].value, "%s", cache);
    snprintf(rows[3].value, sizeof rows[3].value, "%s", config);
    snprintf(rows[4].value, sizeof rows[4].value, "%s", state);
    snprintf(rows[5].value, sizeof rows[5].value, "%s", tmp);
    snprintf(rows[6].value, sizeof rows[6].value, "%s", c->model_dir);
    snprintf(rows[7].value, sizeof rows[7].value, "%s", runs);
    snprintf(rows[8].value, sizeof rows[8].value, "%s", sessions);
    snprintf(rows[9].value, sizeof rows[9].value, "%s", chatc);
    snprintf(rows[10].value, sizeof rows[10].value, "%s", mcpc);
    if (kc_path()[0])
        snprintf(rows[11].value, sizeof rows[11].value, "%s", kc_path());
    else
        snprintf(rows[11].value, sizeof rows[11].value, "%s/kepler.conf",
                 config);
    snprintf(rows[12].value, sizeof rows[12].value, "%s", exe);

    if (json) {
        fputc('{', stdout);
        for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
            if (i) fputc(',', stdout);
            json_str(stdout, rows[i].key);
            fputc(':', stdout);
            json_str(stdout, rows[i].value);
        }
        fputs("}\n", stdout);
        return 0;
    }
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
        int missing = rows[i].file && !kl_file_readable(rows[i].value);
        printf("%-14s %s%s\n", rows[i].key, rows[i].value,
               missing ? "  (missing)" : "");
    }
    return 0;
}

static int cmd_config(const KeplerConfig *c, int json) {
    const char *path = kc_path()[0] ? kc_path() : "";
    int exists = path[0] && kl_file_readable(path);
    char *text = NULL;
    size_t tn = 0;
    FILE *mem = tmpfile();
    if (mem) {
        kc_print(mem, c);
        long long sz = kl_file_tell(mem);
        if (sz > 0 && kl_file_seek(mem, 0, SEEK_SET) == 0) {
            text = malloc((size_t)sz + 1);
            if (text) {
                tn = fread(text, 1, (size_t)sz, mem);
                text[tn] = 0;
            }
        }
        fclose(mem);
    }
    if (json) {
        fputs("{\"path\":", stdout);
        json_str(stdout, path);
        fprintf(stdout, ",\"exists\":%s,\"values\":", exists ? "true" : "false");
        json_str(stdout, text ? text : "");
        fputs("}\n", stdout);
        free(text);
        return 0;
    }
    printf("config %s%s\n", path[0] ? path : "(defaults)",
           path[0] && !exists ? "  (missing)" : "");
    if (text) fputs(text, stdout);
    free(text);
    return 0;
}

// chat.conf paths, mirroring src/chat_config.c without linking the config
// module (which would drag the whole tool layer into the manager CLI).
static void chat_conf_paths(char *sys, size_t scap, char *user, size_t ucap) {
    const char *e = getenv("KLLM_CHAT_SYS_CONFIG");
    if (e && *e) {
        snprintf(sys, scap, "%s", e);
    } else {
#if defined(_WIN32)
        const char *pd = getenv("ProgramData");
        if (!pd || !*pd) pd = "C:\\ProgramData";
        snprintf(sys, scap, "%s\\kepler\\chat.conf", pd);
#else
        snprintf(sys, scap, "/etc/kepler/chat.conf");
#endif
    }
    e = getenv("KLLM_CHAT_CONFIG");
    if (e && *e) { snprintf(user, ucap, "%s", e); return; }
    char dir[1024];
    if (kl_platform_app_dir(KLLM_APPDIR_CONFIG, "kepler", dir,
                            sizeof dir) == 0)
        snprintf(user, ucap, "%s/chat.conf", dir);
    else
        snprintf(user, ucap, "%s/.config/kepler/chat.conf", home_dir());
}

#define POLICY_MAX_LINES 64
#define POLICY_LINE_MAX  256

typedef struct { char tool[64], pattern[160], effect[16]; } PolicyRow;

// Collect `policy tool pattern effect` lines from one chat.conf. Later files
// are read after earlier ones, matching chatc_load (system, then user).
static int read_policy(const char *path, PolicyRow *rows, int *n, char *files,
                       size_t fcap) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (files[0]) { strncat(files, ", ", fcap - strlen(files) - 1); }
    strncat(files, path, fcap - strlen(files) - 1);
    char line[1024];
    int added = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (strncmp(s, "policy", 6) || (s[6] != ' ' && s[6] != '\t')) continue;
        s += 6;
        while (*s == ' ' || *s == '\t') s++;
        size_t l = strlen(s);
        while (l && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ' ||
                     s[l - 1] == '\t')) s[--l] = 0;
        if (!*s || *n >= POLICY_MAX_LINES) continue;
        PolicyRow *r = &rows[(*n)++];
        snprintf(r->tool, sizeof r->tool, "%s", s);
        char *sp = strchr(r->tool, ' ');
        if (!sp) sp = strchr(r->tool, '\t');
        if (sp) { *sp = 0; snprintf(r->pattern, sizeof r->pattern, "%s", sp + 1); }
        char *eff = strrchr(r->pattern, ' ');
        if (!eff) eff = strrchr(r->pattern, '\t');
        if (eff) { *eff = 0; snprintf(r->effect, sizeof r->effect, "%s", eff + 1); }
        added++;
    }
    fclose(f);
    return added;
}

static int cmd_agents(int json) {
    static const char *const agent_tools[] = {
        "read_file", "list_dir", "view_image", "view_camera", "write_file", "edit_file",
        "undo_edit", "change_log", "run_command", "screenshot",
        "active_window", "clipboard_read", "clipboard_write", "type_text",
        "press_key", "mouse"
    };
    static const char *const plan_tools[] = {
        "read_file", "list_dir", "view_image", "find_files", "search_text",
        "fetch_url", "web_search", "read_page", "memory_recall",
        "schedule_list", "check_command", "change_log", "system_info",
        "list_processes", "list_windows", "active_window", "clipboard_read"
    };
    static const char plan_names[] =
        "read_file list_dir view_image find_files search_text fetch_url "
        "web_search read_page memory_recall schedule_list check_command "
        "change_log system_info list_processes list_windows active_window "
        "clipboard_read";
    static PolicyRow rows[POLICY_MAX_LINES];
    char sys[1024], user[1024], files[2200] = "";
    chat_conf_paths(sys, sizeof sys, user, sizeof user);
    int nr = 0;
    read_policy(sys, rows, &nr, files, sizeof files);
    read_policy(user, rows, &nr, files, sizeof files);
    if (json) {
        fputs("{\"agents\":[{\"id\":\"chat\",\"read_only\":true,\"tools\":[]},", stdout);
        fputs("{\"id\":\"agent\",\"read_only\":false,\"tools\":[", stdout);
        for (size_t i = 0; i < sizeof agent_tools / sizeof agent_tools[0]; i++) {
            if (i) fputc(',', stdout);
            json_str(stdout, agent_tools[i]);
        }
        fputs("]},{\"id\":\"plan\",\"read_only\":true,\"tools\":[", stdout);
        for (size_t i = 0; i < sizeof plan_tools / sizeof plan_tools[0]; i++) {
            if (i) fputc(',', stdout);
            json_str(stdout, plan_tools[i]);
        }
        fputs("]}],\"policy\":[", stdout);
        for (int i = 0; i < nr; i++) {
            if (i) fputc(',', stdout);
            fputs("{\"tool\":", stdout);
            json_str(stdout, rows[i].tool);
            fputs(",\"pattern\":", stdout);
            json_str(stdout, rows[i].pattern);
            fputs(",\"effect\":", stdout);
            json_str(stdout, rows[i].effect);
            fputc('}', stdout);
        }
        fputs("],\"policy_files\":", stdout);
        json_str(stdout, files);
        fputs("}\n", stdout);
        return 0;
    }
    puts("chat   plain conversation, no tools");
    printf("agent  %s\n", "read_file list_dir view_image view_camera write_file edit_file "
           "undo_edit change_log run_command screenshot active_window "
           "clipboard_read clipboard_write type_text press_key mouse");
    printf("plan   %s (read-only)\n", plan_names);
    if (!nr) puts("policy none (read tools allow, write/exec/MCP ask)");
    else {
        printf("policy from %s (later rules win):\n", files);
        for (int i = 0; i < nr; i++)
            printf("  %-5s %-16s %s\n", rows[i].effect, rows[i].tool, rows[i].pattern);
    }
    return 0;
}

static const char *cache_state_name(int s) {
    return s == GPU_TUNING_CACHE_VALID ? "valid" :
           s == GPU_TUNING_CACHE_REJECTED ? "rejected" : "absent";
}

static int cmd_tuning(int json) {
    GpuTuningReport r;
    if (gpu_tuning_report(&r) != 0) {
        const char *err = gpu_last_error()[0] ? gpu_last_error() : "no CUDA device";
        if (json) {
            fputs("{\"available\":false,\"error\":", stdout);
            json_str(stdout, err);
            fputs("}\n", stdout);
        } else {
            printf("tuning unavailable: %s\n", err);
        }
        return 0;
    }
    if (json) {
        fputs("{\"available\":true,\"schema\":", stdout);
        printf("%d", r.id.schema);
        fputs(",\"platform\":", stdout);
        json_str(stdout, r.id.platform);
        fputs(",\"profile\":", stdout);
        json_str(stdout, r.id.profile);
        fputs(",\"profile_forced\":", stdout);
        fputs(r.profile_forced ? "true" : "false", stdout);
        fputs(",\"gpu\":", stdout);
        json_str(stdout, r.id.gpu);
        fputs(",\"pci\":", stdout);
        json_str(stdout, r.id.pci);
        printf(",\"sm\":%d,\"n_sm\":%d,\"driver\":%d,\"kernel_dir\":",
               r.id.sm, r.id.n_sm, r.id.driver);
        json_str(stdout, r.kernel_dir);
        fputs(",\"kernel_hash\":", stdout);
        json_str(stdout, r.id.kernel_hash);
        fputs(",\"builtin_rows\":", stdout);
        printf("%d,\"overlay_rows\":%d,\"overlay_files\":%d,"
               "\"kernel_candidates\":%d,\"default_kernel\":",
               r.builtin_rows, r.overlay_rows, r.overlay_files,
               r.kernel_candidates);
        json_str(stdout, r.default_kernel);
        fputs(",\"cache_path\":", stdout);
        json_str(stdout, r.cache_path);
        fputs(",\"cache_state\":", stdout);
        json_str(stdout, cache_state_name(r.cache_state));
        printf(",\"cache_rules\":%d}\n", r.cache_rules);
        return 0;
    }
    printf("profile      %s%s (sm_%d, %d SM)\n", r.id.profile,
           r.profile_forced ? " (KLLM_PROFILE)" : "", r.id.sm, r.id.n_sm);
    printf("device       %s, pci %s, driver %d, platform %s\n",
           r.id.gpu, r.id.pci, r.id.driver, r.id.platform);
    printf("kernel pack  %s (hash %s)\n", r.kernel_dir, r.id.kernel_hash);
    printf("plan         %d built-in + %d overlay row(s) from %d file(s) for profile %s\n",
           r.builtin_rows, r.overlay_rows, r.overlay_files, r.id.profile);
    printf("kernels      %d trusted candidate(s), default %s\n",
           r.kernel_candidates,
           r.default_kernel[0] ? r.default_kernel : "(none)");
    printf("autotune     %s (%s", r.cache_path[0] ? r.cache_path : "(no path)",
           cache_state_name(r.cache_state));
    if (r.cache_state == GPU_TUNING_CACHE_VALID)
        printf(", %d rule(s)", r.cache_rules);
    printf(")\n");
    return 0;
}

static void format_flags_json(FILE *f, unsigned flags) {
    static const struct { unsigned bit; const char *name; } names[] = {
        { KLLM_FMT_F_CPU_REF, "cpu_ref" },
        { KLLM_FMT_F_GPU_KERNEL, "gpu_kernel" },
        { KLLM_FMT_F_PACKED, "packed" },
        { KLLM_FMT_F_HAS_MIN, "has_min" },
        { KLLM_FMT_F_BLOCKED, "blocked" },
    };
    fputc('[', f);
    int first = 1;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (!(flags & names[i].bit)) continue;
        if (!first) fputc(',', f);
        json_str(f, names[i].name);
        first = 0;
    }
    fputc(']', f);
}

static void format_flags_text(char *out, size_t cap, unsigned flags) {
    static const struct { unsigned bit; const char *name; } names[] = {
        { KLLM_FMT_F_CPU_REF, "cpu_ref" },
        { KLLM_FMT_F_GPU_KERNEL, "gpu_kernel" },
        { KLLM_FMT_F_PACKED, "packed" },
        { KLLM_FMT_F_HAS_MIN, "has_min" },
        { KLLM_FMT_F_BLOCKED, "blocked" },
    };
    size_t n = 0;
    out[0] = 0;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (!(flags & names[i].bit)) continue;
        int w = snprintf(out + n, n < cap ? cap - n : 0, "%s%s",
                         n ? "," : "", names[i].name);
        if (w > 0) n += (size_t)w;
    }
}

static int cmd_formats(int json) {
    int n = kllm_format_count();
    if (json) {
        fputs("{\"formats\":[", stdout);
        for (int i = 0; i < n; i++) {
            const KllmFormatInfo *f = kllm_format_at(i);
            if (!f) continue;
            if (i) fputc(',', stdout);
            fputs("{\"id\":", stdout);
            json_str(stdout, f->id);
            fputs(",\"kind\":", stdout);
            json_str(stdout, kllm_format_kind_name(f->kind));
            printf(",\"code\":%d,\"ggml_type\":%d,\"block_vals\":%d,"
                   "\"block_bytes\":%d,\"internal_block_vals\":%d,"
                   "\"internal_block_bytes\":%d,\"scale_bytes\":%d,"
                   "\"flags\":",
                   f->code, f->ggml_type, f->block_vals, f->block_bytes,
                   f->internal_block_vals, f->internal_block_bytes,
                   f->scale_bytes);
            format_flags_json(stdout, f->flags);
            fputs(",\"note\":", stdout);
            json_str(stdout, f->note);
            fputc('}', stdout);
        }
        fputs("]}\n", stdout);
        return 0;
    }
    for (int kind = 0; kind < KLLM_FMT_KIND_N; kind++) {
        printf("%s formats:\n", kllm_format_kind_name((KllmFormatKind)kind));
        for (int i = 0; i < n; i++) {
            const KllmFormatInfo *f = kllm_format_at(i);
            if (!f || f->kind != (KllmFormatKind)kind) continue;
            char flags[128];
            format_flags_text(flags, sizeof flags, f->flags);
            printf("  %-8s code=%-2d ggml=%-3d block=%d/%dB internal=%d/%dB "
                   "scale=%dB flags=%s  %s\n",
                   f->id, f->code, f->ggml_type, f->block_vals, f->block_bytes,
                   f->internal_block_vals, f->internal_block_bytes,
                   f->scale_bytes, flags, f->note);
        }
    }
    return 0;
}

static void op_flags_json(FILE *f, unsigned flags) {
    static const struct { unsigned bit; const char *name; } names[] = {
        { KLLM_OP_F_CPU_REF, "cpu_ref" },
        { KLLM_OP_F_CPU_FAST, "cpu_fast" },
        { KLLM_OP_F_GPU_PTX, "gpu_ptx" },
        { KLLM_OP_F_QUANT, "quant" },
        { KLLM_OP_F_FUSED, "fused" },
    };
    fputc('[', f);
    int first = 1;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (!(flags & names[i].bit)) continue;
        if (!first) fputc(',', f);
        json_str(f, names[i].name);
        first = 0;
    }
    fputc(']', f);
}

static void op_flags_text(char *out, size_t cap, unsigned flags) {
    static const struct { unsigned bit; const char *name; } names[] = {
        { KLLM_OP_F_CPU_REF, "cpu_ref" },
        { KLLM_OP_F_CPU_FAST, "cpu_fast" },
        { KLLM_OP_F_GPU_PTX, "gpu_ptx" },
        { KLLM_OP_F_QUANT, "quant" },
        { KLLM_OP_F_FUSED, "fused" },
    };
    size_t n = 0;
    out[0] = 0;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        if (!(flags & names[i].bit)) continue;
        int w = snprintf(out + n, n < cap ? cap - n : 0, "%s%s",
                         n ? "," : "", names[i].name);
        if (w > 0) n += (size_t)w;
    }
}

static void op_formats_json(FILE *f, unsigned mask) {
    fputc('[', f);
    int first = 1;
    for (int q = 0; q < QF_NFMT; q++) {
        if (!(mask & (1u << q))) continue;
        if (!first) fputc(',', f);
        json_str(f, qf_name((qfmt_t)q));
        first = 0;
    }
    fputc(']', f);
}

static void op_formats_text(char *out, size_t cap, unsigned mask) {
    size_t n = 0;
    out[0] = 0;
    for (int q = 0; q < QF_NFMT; q++) {
        if (!(mask & (1u << q))) continue;
        int w = snprintf(out + n, n < cap ? cap - n : 0, "%s%s",
                         n ? "," : "", qf_name((qfmt_t)q));
        if (w > 0) n += (size_t)w;
    }
}

static int cmd_ops(int json) {
    int n = kllm_op_count();
    int onnx_cpu = ox_op_count(0), onnx_gpu = ox_op_count(1);
    if (json) {
        fputs("{\"ops\":[", stdout);
        for (int i = 0; i < n; i++) {
            const KllmOpInfo *o = kllm_op_at(i);
            if (!o) continue;
            if (i) fputc(',', stdout);
            fputs("{\"id\":", stdout);
            json_str(stdout, o->id);
            fputs(",\"family\":", stdout);
            json_str(stdout, kllm_op_family_name(o->family));
            fputs(",\"semantics\":", stdout);
            json_str(stdout, o->semantics);
            fputs(",\"cpu_ref\":", stdout);
            if (o->cpu_ref) json_str(stdout, o->cpu_ref);
            else fputs("null", stdout);
            fputs(",\"gpu_pack\":", stdout);
            if (o->gpu_pack) json_str(stdout, o->gpu_pack);
            else fputs("null", stdout);
            fputs(",\"flags\":", stdout);
            op_flags_json(stdout, o->flags);
            fputs(",\"formats\":", stdout);
            op_formats_json(stdout, o->weight_fmt_mask);
            fputs(",\"note\":", stdout);
            json_str(stdout, o->note);
            fputc('}', stdout);
        }
        fputs("],\"onnx\":{\"cpu\":", stdout);
        printf("%d,\"gpu\":%d,\"gpu_ops\":[", onnx_cpu, onnx_gpu);
        for (int i = 0; i < onnx_gpu; i++) {
            const char *name = ox_op_name(1, i);
            if (i) fputc(',', stdout);
            json_str(stdout, name ? name : "");
        }
        fputs("]}}\n", stdout);
        return 0;
    }
    for (int fam = 0; fam < KLLM_OP_FAMILY_N; fam++) {
        printf("%s ops:\n", kllm_op_family_name((KllmOpFamily)fam));
        for (int i = 0; i < n; i++) {
            const KllmOpInfo *o = kllm_op_at(i);
            if (!o || o->family != (KllmOpFamily)fam) continue;
            char flags[128], fmts[128];
            op_flags_text(flags, sizeof flags, o->flags);
            op_formats_text(fmts, sizeof fmts, o->weight_fmt_mask);
            printf("  %-24s flags=%-34s pack=%-9s %s\n",
                   o->id, flags, o->gpu_pack ? o->gpu_pack : "-",
                   o->semantics);
            if (fmts[0])
                printf("  %-24s formats=%s  cpu_ref=%s\n", "", fmts,
                       o->cpu_ref ? o->cpu_ref : "-");
            else if (o->cpu_ref)
                printf("  %-24s cpu_ref=%s\n", "", o->cpu_ref);
        }
    }
    printf("onnx executor: %d cpu ops, %d gpu ops\n", onnx_cpu, onnx_gpu);
    printf("  gpu:");
    for (int i = 0; i < onnx_gpu; i++)
        printf(" %s", ox_op_name(1, i));
    putchar('\n');
    return 0;
}

typedef struct {
    int n, cap;
    struct {
        char *level, *key, *msg;
    } *v;
} DiagList;

static void diag_collect(void *ctx, const KllmManifestDiag *d) {
    DiagList *l = ctx;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 8;
        void *p = realloc(l->v, (size_t)cap * sizeof *l->v);
        if (!p) return;
        l->v = p;
        l->cap = cap;
    }
    l->v[l->n].level = strdup(d->level ? d->level : "warning");
    l->v[l->n].key = d->key ? strdup(d->key) : NULL;
    l->v[l->n].msg = strdup(d->message ? d->message : "");
    if (l->v[l->n].level && l->v[l->n].msg) l->n++;
}

static void diag_free(DiagList *l) {
    for (int i = 0; i < l->n; i++) {
        free(l->v[i].level);
        free(l->v[i].key);
        free(l->v[i].msg);
    }
    free(l->v);
    memset(l, 0, sizeof *l);
}

static void provider_flags_json(FILE *f, unsigned flags) {
    fputc('[', f);
    int first = 1;
    const struct { unsigned bit; const char *name; } fl[] = {
        { KLLM_PROVIDER_F_CPU_REF, "cpu_ref" },
        { KLLM_PROVIDER_F_GPU_KERNEL, "gpu_kernel" },
        { KLLM_PROVIDER_F_EXTERNAL_PACK, "external_pack" },
    };
    for (size_t i = 0; i < sizeof fl / sizeof fl[0]; i++) {
        if (!(flags & fl[i].bit)) continue;
        if (!first) fputc(',', f);
        json_str(f, fl[i].name);
        first = 0;
    }
    fputc(']', f);
}

static int cmd_providers(int json) {
    int n = kllm_provider_count();
    if (json) {
        fputs("{\"providers\":[", stdout);
        for (int i = 0; i < n; i++) {
            const KllmDeviceProvider *p = kllm_provider_at(i);
            if (!p) continue;
            if (i) fputc(',', stdout);
            fputs("{\"id\":", stdout);
            json_str(stdout, p->id);
            fputs(",\"label\":", stdout);
            json_str(stdout, p->label);
            fputs(",\"status\":", stdout);
            json_str(stdout, p->status);
            fputs(",\"runtime\":", stdout);
            json_str(stdout, p->runtime);
            fputs(",\"pack\":", stdout);
            json_str(stdout, p->pack);
            fputs(",\"arch_field\":", stdout);
            json_str(stdout, p->arch_field);
            fputs(",\"cache_identity\":", stdout);
            json_str(stdout, p->cache_identity);
            fputs(",\"flags\":", stdout);
            provider_flags_json(stdout, p->flags);
            fputs(",\"note\":", stdout);
            json_str(stdout, p->note);
            fputc('}', stdout);
        }
        printf("],\"kernel_candidates\":%d,\"kernel_candidate_n\":%d}\n",
               KLLM_KERNEL_CANDIDATE_N, KLLM_KERNEL_CANDIDATE_N);
        return 0;
    }
    printf("providers:\n");
    for (int i = 0; i < n; i++) {
        const KllmDeviceProvider *p = kllm_provider_at(i);
        if (!p) continue;
        printf("  %-12s %-18s pack=%-5s arch=%-4s runtime=%s\n",
               p->id, p->status, p->pack, p->arch_field, p->runtime);
        printf("  %-12s cache=%s\n  %-12s %s\n", "", p->cache_identity, "",
               p->note);
    }
    printf("kernel candidates: %d\n", KLLM_KERNEL_CANDIDATE_N);
    return 0;
}

static int cmd_resolve(int argc, char **argv, int json) {
    if (argc < 5) {
        fprintf(stderr, "usage: kepler debug resolve OP FMT SM R W [KERNEL] [--json]\n");
        return 1;
    }
    qfmt_t fmt = QF_NFMT;
    for (int i = 0; i < QF_NFMT; i++)
        if (!strcmp(argv[1], qf_name((qfmt_t)i))) { fmt = (qfmt_t)i; break; }
    int sm = atoi(argv[2]), R = atoi(argv[3]), W = atoi(argv[4]);
    KllmKernelBinding b = {
        argv[0], argc > 5 ? argv[5] : NULL, fmt, sm, R, W
    };
    char err[256] = "";
    int ok = kllm_binding_resolve(&b, err, sizeof err) == 0;
    const KernelCandidate *cand = ok ? kllm_kernel_candidate(b.kernel) : NULL;
    if (json) {
        fputs("{\"ok\":", stdout);
        fputs(ok ? "true" : "false", stdout);
        fputs(",\"op\":", stdout);
        json_str(stdout, argv[0]);
        if (!ok) {
            fputs(",\"error\":", stdout);
            json_str(stdout, err);
            fputs("}\n", stdout);
            return 1;
        }
        fputs(",\"fmt\":", stdout);
        json_str(stdout, qf_name(fmt));
        printf(",\"sm\":%d,\"R\":%d,\"W\":%d,\"kernel\":", sm, R, W);
        json_str(stdout, b.kernel);
        fputs(",\"provider\":", stdout);
        json_str(stdout, cand ? cand->provider : "");
        fputs("}\n", stdout);
        return 0;
    }
    if (!ok) {
        printf("resolve: %s\n", err);
        return 1;
    }
    printf("resolve: %s %s sm_%d R=%d W=%d -> %s (provider %s)\n",
           argv[0], qf_name(fmt), sm, R, W, b.kernel,
           cand ? cand->provider : "?");
    return 0;
}

static int cmd_manifest(const char *arg, int json) {
    if (!arg || !*arg) {
        fprintf(stderr, "usage: kepler debug manifest DIR|FILE [--json]\n");
        return 1;
    }
    char path[1024];
    model_manifest_path(arg, NULL, path, sizeof path);
    KeplerManifest m;
    char err[256] = "";
    int rc = manifest_load(&m, path, err, sizeof err);
    if (rc != 0) {
        if (rc > 0) snprintf(err, sizeof err, "no manifest at %s", path);
        if (json) {
            fputs("{\"path\":", stdout);
            json_str(stdout, path);
            printf(",\"loaded\":false,\"missing\":%s,\"error\":",
                   rc > 0 ? "true" : "false");
            json_str(stdout, err);
            fputs("}\n", stdout);
        } else {
            fprintf(stderr, "kepler: %s\n", err);
        }
        return 1;
    }

    const char *kind = manifest_get(&m, "kind");
    const char *fam = manifest_get(&m, "family");
    const char *expected = kind && *kind ? kind : NULL;
    DiagList dl = { 0 };
    int errors = kllm_manifest_check(&m, expected, diag_collect, &dl);
    int warnings = dl.n - errors;

    if (json) {
        fputs("{\"path\":", stdout);
        json_str(stdout, path);
        fputs(",\"loaded\":true,\"kind\":", stdout);
        if (kind) json_str(stdout, kind); else fputs("null", stdout);
        fputs(",\"family\":", stdout);
        if (fam) json_str(stdout, fam); else fputs("null", stdout);
        fputs(",\"entries\":[", stdout);
        unsigned kbit = expected ? kllm_manifest_kind_bit(expected) : 0;
        for (int i = 0; i < m.n; i++) {
            const KllmManifestKeyInfo *ki =
                kllm_manifest_key_find(m.key[i]);
            if (i) fputc(',', stdout);
            fputs("{\"key\":", stdout);
            json_str(stdout, m.key[i]);
            fputs(",\"value\":", stdout);
            json_str(stdout, m.val[i]);
            printf(",\"known\":%s", ki ? "true" : "false");
            fputs(",\"type\":", stdout);
            if (ki) json_str(stdout, kllm_manifest_type_name(ki->type));
            else fputs("null", stdout);
            printf(",\"allowed\":%s",
                   ki && (!kbit || (ki->kind_mask & kbit)) ? "true" : "false");
            fputs(",\"semantics\":", stdout);
            if (ki) json_str(stdout, ki->semantics);
            else fputs("null", stdout);
            fputc('}', stdout);
        }
        fputs("],\"errors\":", stdout);
        printf("%d,\"warnings\":%d,\"diagnostics\":[", errors, warnings);
        for (int i = 0; i < dl.n; i++) {
            if (i) fputc(',', stdout);
            fputs("{\"level\":", stdout);
            json_str(stdout, dl.v[i].level);
            fputs(",\"key\":", stdout);
            if (dl.v[i].key) json_str(stdout, dl.v[i].key);
            else fputs("null", stdout);
            fputs(",\"message\":", stdout);
            json_str(stdout, dl.v[i].msg);
            fputc('}', stdout);
        }
        fputs("]}\n", stdout);
    } else {
        printf("manifest %s\n", path);
        printf("  kind     %s\n", kind && *kind ? kind : "(not set)");
        printf("  family   %s\n", fam && *fam ? fam : "(not set)");
        for (int i = 0; i < m.n; i++) {
            const KllmManifestKeyInfo *ki =
                kllm_manifest_key_find(m.key[i]);
            printf("  %-22s = %-24s %s\n", m.key[i], m.val[i],
                   ki ? ki->semantics : "(unknown key)");
        }
        for (int i = 0; i < dl.n; i++)
            printf("  %-7s %s: %s\n", dl.v[i].level,
                   dl.v[i].key ? dl.v[i].key : "(manifest)", dl.v[i].msg);
        printf("manifest: %s (%d entries, %d errors, %d warnings)\n",
               errors ? "invalid" : "ok", m.n, errors, warnings);
    }
    diag_free(&dl);
    manifest_free(&m);
    return errors ? 1 : 0;
}

int debug_cmd(int argc, char **argv, const KeplerConfig *c, int json) {
    const char *sub = argc > 0 ? argv[0] : "paths";
    if (!strcmp(sub, "paths") || !strcmp(sub, "path")) return cmd_paths(c, json);
    if (!strcmp(sub, "config") || !strcmp(sub, "cfg")) return cmd_config(c, json);
    if (!strcmp(sub, "agents") || !strcmp(sub, "agent")) return cmd_agents(json);
    if (!strcmp(sub, "tuning") || !strcmp(sub, "gpu")) return cmd_tuning(json);
    if (!strcmp(sub, "formats") || !strcmp(sub, "format")) return cmd_formats(json);
    if (!strcmp(sub, "ops") || !strcmp(sub, "op")) return cmd_ops(json);
    if (!strcmp(sub, "providers") || !strcmp(sub, "provider"))
        return cmd_providers(json);
    if (!strcmp(sub, "resolve") || !strcmp(sub, "bind"))
        return cmd_resolve(argc - 1, argv + 1, json);
    if (!strcmp(sub, "manifest") || !strcmp(sub, "mf"))
        return cmd_manifest(argc > 1 ? argv[1] : NULL, json);
    fprintf(stderr, "usage: kepler debug paths|config|agents|tuning|formats|ops|providers|resolve|manifest [--json]\n");
    return 1;
}
