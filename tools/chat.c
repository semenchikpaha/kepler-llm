// chat.c — interactive chat (Ollama-style) over the runtime.
//
// No -p and a TTY on stdin => REPL with slash commands. With -p (or piped
// stdin, unless --repl) it runs a single turn and exits.
#include "clocksub.h"
#include "runtime.h"
#include "think.h"
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>

static double now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static volatile sig_atomic_t g_intr;

static void on_sigint(int s) { (void)s; g_intr = 1; }

typedef struct {
    Runtime *rt;
    SampleParams sp;
    int greedy, raw_greedy, think, raw, stats_on, show_all, npred, ctx;
    char *sys, *model;
    int started;                 // KV already holds the base + at least one turn

    // conversation history (for /save)
    char **h_role, **h_text;
    int n_hist, cap_hist;

    // session totals
    long tot_read, tot_gen;
    double tot_ms, tot_dec_ms;
    int turns;
} Chat;

static void usage(const char *a0) {
    fprintf(stderr,
        "usage: %s [options]        (no -p on a TTY -> interactive chat)\n"
        "  -m, --model PATH     GGUF file (or set KLLM_MODEL)\n"
        "  -p, --prompt TEXT    one-shot prompt\n"
        "      --sys TEXT       system message\n"
        "      --think          enable thinking prefix\n"
        "      --greedy         greedy decoding with sampling penalties (see --raw-greedy)\n"
        "      --raw-greedy     bare argmax on the logits, no repetition penalty\n"
        "      --show-all       print everything to stdout, thinking included\n"
        "      --temp F         temperature (default 0.7, <=0 => greedy)\n"
        "      --top-k N        default 20\n"
        "      --top-p F        default 0.8\n"
        "      --min-p F        default 0.0\n"
        "      --repeat-penalty F  default 1.05, Qwen generation_config\n"
        "      --repeat-last N  default 64\n"
        "      --seed N\n"
        "  -n, --n-predict N    max new tokens per turn (default 1024; <=0 = until EOS/ctx)\n"
        "      --ctx N          context size (default 8192, `auto` = fit VRAM)\n"
        "      --n-gpu-layers N, -ngl N  last N layers on GPU (0=CPU, default auto)\n"
        "      --raw            no chat template\n"
        "      --repl           force the interactive loop even without a TTY\n"
        "      --no-stats       hide the per-turn stats line\n", a0);
}

static void help(void) {
    printf(
      "commands (prefix with /):\n"
      "  /help            this help\n"
      "  /exit /quit      leave\n"
      "  /n <int>         max new tokens (default 1024; 0 = until eos/ctx)\n"
      "  /temp <f>        temperature (0 = greedy)\n"
      "  /topk <int>      top-k\n"
      "  /topp <f>        top-p\n"
      "  /minp <f>        min-p\n"
      "  /repeat <f>      repetition penalty\n"
      "  /repeat-n <int>  penalty window\n"
      "  /seed <int>      RNG seed\n"
      "  /think on|off    thinking prefix for the next turn\n"
      "  /greedy on|off   greedy decoding with sampling penalties\n"
      "  /raw on|off      send the line without the chat template\n"
      "  /sys <text>      set system prompt (resets context)\n"
      "  /model <path>    reload another GGUF\n"
      "  /ctx <int>       reload with a different context size\n"
      "  /save [path]     write the conversation as JSON\n"
      "  /session         show cumulative session stats\n"
      "  /reset /clear    drop the conversation (keeps settings)\n"
      "  /stats on|off    toggle the per-turn stats line\n"
      "  (a line ending with \\ continues on the next line)\n");
}

static void hist_clear(Chat *c) {
    for (int i = 0; i < c->n_hist; i++) { free(c->h_role[i]); free(c->h_text[i]); }
    c->n_hist = 0;
}

static void hist_push(Chat *c, const char *role, const char *text) {
    if (c->n_hist == c->cap_hist) {
        c->cap_hist = c->cap_hist ? c->cap_hist * 2 : 16;
        c->h_role = realloc(c->h_role, sizeof(char *) * (size_t)c->cap_hist);
        c->h_text = realloc(c->h_text, sizeof(char *) * (size_t)c->cap_hist);
    }
    c->h_role[c->n_hist] = strdup(role ? role : "");
    c->h_text[c->n_hist] = strdup(text ? text : "");
    if (c->h_role[c->n_hist] && c->h_text[c->n_hist]) c->n_hist++;
}

static void print_stats(Chat *c, int ptok, double pms, int gtok, double gms, double ttfb) {
    if (!c->stats_on) return;
    size_t per = rt_kv_bytes_per_token(c->rt);
    int pos = rt_pos(c->rt), ctx = rt_n_ctx(c->rt);
    fprintf(stderr,
        "[stats] read: %d tok / %.0f ms (%.1f tok/s) | decode: %d tok / %.0f ms (%.1f tok/s)"
        " | cache: %d/%d tok (%.1f%%, %.1f MB) | total %.2f s\n",
        ptok, pms, pms > 0 ? 1000.0 * ptok / pms : 0.0,
        gtok, gms, gms > 0 ? 1000.0 * gtok / gms : 0.0,
        pos, ctx, ctx ? 100.0 * pos / ctx : 0.0, per * (size_t)pos / 1048576.0,
        (pms + gms) / 1000.0);
    if (ttfb >= 0) {
        fflush(stdout);   // do not let the stats line overtake pending text
        fprintf(stderr, "        first token: %.0f ms; backend: %s\n",
                ttfb, rt_gpu_active(c->rt) ? "gpu" : "cpu");
    }

    c->tot_read += ptok;
    c->tot_gen += gtok;
    c->tot_ms += pms + gms;
    c->tot_dec_ms += gms;
    c->turns++;
}

static int feed_text(Runtime *rt, const char *text, int *ntok, double *ms) {
    int nctx = rt_n_ctx(rt);
    int *ids = malloc(sizeof(int) * (size_t)nctx);
    if (!ids) return -1;
    int n = rt_encode(rt, text, ids, nctx);
    if (n < 0) { free(ids); return -1; }
    double t0 = now_ms();
    if (rt_prefill(rt, ids, n)) { free(ids); return -1; }
    *ms = kllm_dt_ms(t0);
    *ntok = n;
    free(ids);
    return 0;
}

// Feed `pre` then decode. close_msg=1 feeds the EOS token afterwards so the
// next turn can continue the same sequence with a fresh user message.
// `asst` returns the generated text (caller frees).
static int generate(Chat *c, const char *pre, int close_msg, char **asst,
                    int *ptok, double *pms, int *gtok, double *gms, double *ttfb) {
    if (feed_text(c->rt, pre, ptok, pms)) return -1;

    char *as = NULL; size_t an = 0, ac = 0;
    int gen = 0;
    double t0 = now_ms(), first = -1;
    int tok;
    int in_think = c->think;  // при think=true открывающий тег уже в промпте
    while (c->npred <= 0 || gen < c->npred) {   // <=0: until EOS/context
        if (g_intr) break;
        // --greedy only lowers the temperature to 0, so the repetition penalty
        // (the model's 1.05) still applies. A raw argmax on the logits and a
        // --repeat-penalty 1.0 remain available for pure-greedy experiments.
        tok = c->raw_greedy ? rt_greedy(c->rt) : rt_sample(c->rt, &c->sp);
        if (tok < 0) break;
        char piece[512];
        if (rt_is_eog(c->rt, tok)) break;
        int pn = rt_piece(c->rt, tok, piece, (int)sizeof piece);
        if (first < 0) first = kllm_dt_ms(t0);
        if (pn > 0) {
            if (think_is_open(piece, pn)) {
                in_think = 1;
            } else if (think_is_close(piece, pn)) {
                in_think = 0;
            } else if (in_think && !c->show_all) {
                if (c->think) { fwrite(piece, 1, (size_t)pn, stderr); fflush(stderr); }
            } else {
                fwrite(piece, 1, (size_t)pn, stdout); fflush(stdout);
                if (an + (size_t)pn + 1 > ac) {
                    ac = (an + (size_t)pn + 1) * 2;
                    as = realloc(as, ac);
                }
                if (as) { memcpy(as + an, piece, (size_t)pn); an += (size_t)pn; as[an] = 0; }
            }
        }
        gen++;
        if (rt_feed(c->rt, tok)) break;
    }
    *gms = kllm_dt_ms(t0);
    *gtok = gen;
    *ttfb = first;
    if (g_intr) fprintf(stderr, "\n[interrupted]\n");
    if (!as) { as = malloc(1); if (as) as[0] = 0; }
    *asst = as;

    if (close_msg) {
        int e = rt_eos(c->rt);
        if (e >= 0 && rt_pos(c->rt) < rt_n_ctx(c->rt)) rt_feed(c->rt, e);
    }
    return 0;
}

static char *make_turn_prompt(Chat *c, const char *user, int first) {
    size_t cap = strlen(user) + (c->sys ? strlen(c->sys) : 0) + 1024;
    char *out = malloc(cap);
    if (!out) return NULL;
    if (c->raw) {
        snprintf(out, cap, "%s", user);
        return out;
    }
    if (first) {
        ChatMsg msgs[2]; int nm = 0;
        if (c->sys) msgs[nm++] = (ChatMsg){ "system", c->sys };
        msgs[nm++] = (ChatMsg){ "user", user };
        if (rt_chat_prompt(c->rt, msgs, nm, out, cap, c->think) < 0) { free(out); return NULL; }
    } else {
        ChatMsg m = { "user", user };
        if (rt_chat_prompt(c->rt, &m, 1, out, cap, c->think) < 0) { free(out); return NULL; }
        size_t n = strlen(out);
        if (n + 2 > cap) { free(out); return NULL; }
        memmove(out + 1, out, n + 1);
        out[0] = '\n';
    }
    return out;
}

static void install_sigint(void) {
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint; sigemptyset(&sa.sa_mask); sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
}

static const char *g_exe;

// Replace the process with a fresh one carrying the current settings. A second
// in-process CUDA init corrupts the GPU path, so /model and /ctx re-exec.
static void reexec_self(Chat *c, const char *model, int ctx) {
    static char nb[16], cb[16], tb[32], kb[16], pb[16], mb[16], rb[16], lb[16], sb[24];
    const char *av[64]; int n = 0;
    av[n++] = g_exe;
    av[n++] = "--model"; av[n++] = model;
    av[n++] = "--ctx"; snprintf(cb, sizeof cb, "%d", ctx); av[n++] = cb;
    av[n++] = "--repl";
    if (c->sys) { av[n++] = "--sys"; av[n++] = c->sys; }
    if (c->think) av[n++] = "--think";
    if (c->greedy) av[n++] = "--greedy";
    if (c->raw) av[n++] = "--raw";
    if (c->show_all) av[n++] = "--show-all";
    if (c->raw_greedy) av[n++] = "--raw-greedy";
    if (!c->stats_on) av[n++] = "--no-stats";
    snprintf(nb, sizeof nb, "%d", c->npred);        av[n++] = "--n-predict"; av[n++] = nb;
    snprintf(tb, sizeof tb, "%.4f", c->sp.temp);    av[n++] = "--temp"; av[n++] = tb;
    snprintf(kb, sizeof kb, "%d", c->sp.top_k);     av[n++] = "--top-k"; av[n++] = kb;
    snprintf(pb, sizeof pb, "%.4f", c->sp.top_p);   av[n++] = "--top-p"; av[n++] = pb;
    snprintf(mb, sizeof mb, "%.4f", c->sp.min_p);   av[n++] = "--min-p"; av[n++] = mb;
    snprintf(rb, sizeof rb, "%.4f", c->sp.repeat_penalty); av[n++] = "--repeat-penalty"; av[n++] = rb;
    snprintf(lb, sizeof lb, "%d", c->sp.repeat_last); av[n++] = "--repeat-last"; av[n++] = lb;
    snprintf(sb, sizeof sb, "%llu", (unsigned long long)c->sp.seed); av[n++] = "--seed"; av[n++] = sb;
    av[n] = NULL;
    fflush(stdout); fflush(stderr);
    execv(g_exe, (char *const *)av);
    perror(g_exe);
    printf("[reload failed]\n");
}

static void jesc(FILE *f, const char *s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"':  fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default:
            if (*p < 0x20) fprintf(f, "\\u%04x", *p);
            else fputc(*p, f);
        }
    }
}

static void save_chat(Chat *c, const char *path) {
    char def[64];
    if (!*path) {
        time_t t = time(NULL);
        struct tm *g = localtime(&t);
        strftime(def, sizeof def, "chat-%Y%m%d-%H%M%S.json", g);
        path = def;
    }
    FILE *f = fopen(path, "w");
    if (!f) { perror(path); return; }
    fputs("{\"model\":\"", f); jesc(f, c->model ? c->model : ""); fputs("\",\"messages\":[", f);
    int first = 1;
    if (c->sys) { fputs("{\"role\":\"system\",\"content\":\"", f); jesc(f, c->sys); fputs("\"}", f); first = 0; }
    for (int i = 0; i < c->n_hist; i++) {
        if (!first) fputc(',', f);
        first = 0;
        fputs("{\"role\":\"", f); jesc(f, c->h_role[i]);
        fputs("\",\"content\":\"", f); jesc(f, c->h_text[i]); fputs("\"}", f);
    }
    fputs("]}\n", f);
    fclose(f);
    printf("[saved %s (%d messages)]\n", path, c->n_hist);
}

static void session_stats(Chat *c) {
    printf("[session] turns=%d read=%ld tok decode=%ld tok wall=%.1f s",
           c->turns, c->tot_read, c->tot_gen, c->tot_ms / 1000.0);
    if (c->tot_dec_ms > 0) printf(" avg decode=%.1f tok/s", 1000.0 * c->tot_gen / c->tot_dec_ms);
    printf("\n");
}

static int handle_cmd(Chat *c, char *line) {
    char *cmd = line + 1;
    char *arg = strchr(cmd, ' ');
    if (arg) { *arg++ = 0; while (*arg == ' ') arg++; } else arg = "";
    if (!strcmp(cmd, "exit") || !strcmp(cmd, "quit")) return 1;
    else if (!strcmp(cmd, "help")) help();
    else if (!strcmp(cmd, "reset") || !strcmp(cmd, "clear")) {
        rt_reset(c->rt); c->started = 0; hist_clear(c); printf("[context reset]\n");
    } else if (!strcmp(cmd, "sys")) {
        free(c->sys); c->sys = *arg ? strdup(arg) : NULL;
        rt_reset(c->rt); c->started = 0; hist_clear(c);
        printf("[system %s; context reset]\n", c->sys ? "set" : "cleared");
    } else if (!strcmp(cmd, "model")) {
        if (!*arg) { printf("[model: %s]\n", c->model ? c->model : ""); }
        else { printf("[reloading with %s ...]\n", arg); reexec_self(c, arg, c->ctx); }
    } else if (!strcmp(cmd, "ctx")) {
        int v = atoi(arg);
        if (v > 1) { printf("[reloading with ctx %d ...]\n", v); reexec_self(c, c->model, v); }
        else printf("[usage: /ctx <tokens>]\n");
    } else if (!strcmp(cmd, "save")) {
        save_chat(c, arg);
    } else if (!strcmp(cmd, "session")) {
        session_stats(c);
    } else if (!strcmp(cmd, "n")) {
        c->npred = atoi(arg); printf("[num_predict=%d]\n", c->npred);
    } else if (!strcmp(cmd, "temp")) {
        c->sp.temp = (float)atof(arg); c->greedy = 0;
        printf("[temperature=%.2f]\n", c->sp.temp);
    } else if (!strcmp(cmd, "topk")) {
        c->sp.top_k = atoi(arg); printf("[top_k=%d]\n", c->sp.top_k);
    } else if (!strcmp(cmd, "topp")) {
        c->sp.top_p = (float)atof(arg); printf("[top_p=%.2f]\n", c->sp.top_p);
    } else if (!strcmp(cmd, "minp")) {
        c->sp.min_p = (float)atof(arg); printf("[min_p=%.2f]\n", c->sp.min_p);
    } else if (!strcmp(cmd, "repeat")) {
        c->sp.repeat_penalty = (float)atof(arg); printf("[repeat_penalty=%.2f]\n", c->sp.repeat_penalty);
    } else if (!strcmp(cmd, "repeat-n")) {
        c->sp.repeat_last = atoi(arg); printf("[repeat_last=%d]\n", c->sp.repeat_last);
    } else if (!strcmp(cmd, "seed")) {
        c->sp.seed = strtoull(arg, NULL, 10);
        rt_seed(c->rt, c->sp.seed);
        printf("[seed=%llu]\n", (unsigned long long)c->sp.seed);
    } else if (!strcmp(cmd, "think")) {
        c->think = !strcmp(arg, "on") || !strcmp(arg, "1");
        if (c->think && c->raw) {
            c->think = 0;
            printf("[think unavailable in raw mode]\n");
        } else {
            printf("[think=%s]\n", c->think ? "on" : "off");
        }
    } else if (!strcmp(cmd, "greedy")) {
        c->greedy = !strcmp(arg, "on") || !strcmp(arg, "1");
        if (c->greedy) c->sp.temp = 0.0f;
        printf("[greedy=%s]\n", c->greedy ? "on" : "off");
    } else if (!strcmp(cmd, "raw")) {
        c->raw = !strcmp(arg, "on") || !strcmp(arg, "1");
        if (c->raw && c->think) { c->think = 0; printf("[think off: raw mode]\n"); }
        printf("[raw=%s]\n", c->raw ? "on" : "off");
    } else if (!strcmp(cmd, "stats")) {
        c->stats_on = !strcmp(arg, "on") || !strcmp(arg, "1");
        printf("[stats=%s]\n", c->stats_on ? "on" : "off");
    } else {
        printf("unknown command /%s (try /help)\n", cmd);
    }
    return 0;
}

// Read one message; a trailing backslash continues on the next line.
static char *read_message(void) {
    char *line = NULL; size_t lcap = 0;
    char *buf = NULL; size_t n = 0, cap = 0;
    for (;;) {
        ssize_t r = getline(&line, &lcap, stdin);
        if (r < 0) {
            if (errno == EINTR && !g_intr) continue;   // spurious wakeup
            break;
        }
        while (r > 0 && (line[r - 1] == '\n' || line[r - 1] == '\r')) line[--r] = 0;
        int cont = (r > 0 && line[r - 1] == '\\');
        if (cont) line[--r] = 0;
        size_t add = (size_t)r + (cont ? 1 : 0);
        if (n + add + 1 > cap) { cap = (n + add + 1) * 2; buf = realloc(buf, cap); }
        if (!buf) break;
        memcpy(buf + n, line, (size_t)r); n += (size_t)r;
        if (cont) buf[n++] = '\n';
        if (!cont) break;
    }
    free(line);
    if (!buf) return NULL;                     // real EOF
    buf[n] = 0;
    return buf;                                // empty line is a valid message
}

static void repl(Chat *c) {
    printf("kepler-llm chat (%s, ctx %d). /help for commands, /exit to quit.\n",
           rt_gpu_active(c->rt) ? "gpu" : "cpu", rt_n_ctx(c->rt));
    for (;;) {
        printf("\n> "); fflush(stdout);
        char *line = read_message();
        if (!line) {
            if (g_intr) { g_intr = 0; printf("\n"); continue; }
            break;
        }
        if (!line[0]) { free(line); continue; }
        if (line[0] == '/') { int ex = handle_cmd(c, line); free(line); if (ex) break; continue; }

        g_intr = 0;
        char *pre = make_turn_prompt(c, line, !c->started);
        if (!pre) { printf("[prompt too long]\n"); free(line); continue; }
        int pt = 0, gt = 0; double pms = 0, gms = 0, ttfb = -1;
        char *asst = NULL;
        if (generate(c, pre, !c->raw, &asst, &pt, &pms, &gt, &gms, &ttfb)) {
            printf("\n[error: context full? use /reset]\n");
        } else {
            c->started = 1;
            hist_push(c, "user", line);
            hist_push(c, "assistant", asst ? asst : "");
            printf("\n");
            print_stats(c, pt, pms, gt, gms, ttfb);
        }
        g_intr = 0;
        free(asst); free(pre); free(line);
    }
}

static char *read_all_stdin(void) {
    char *buf = NULL; size_t n = 0, cap = 0;
    char tmp[4096]; size_t r;
    while ((r = fread(tmp, 1, sizeof tmp, stdin)) > 0) {
        if (n + r + 1 > cap) { cap = (n + r + 1) * 2; buf = realloc(buf, cap); }
        if (!buf) return NULL;
        memcpy(buf + n, tmp, r); n += r;
    }
    if (!buf) { buf = malloc(1); n = 0; }
    if (buf) buf[n] = 0;
    return buf;
}

int main(int argc, char **argv) {
    static char exe[4096];
    ssize_t el = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (el > 0) { exe[el] = 0; g_exe = exe; } else { g_exe = argv[0]; }
    KeplerConfig kc;
    kc_defaults(&kc);
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--config") && i + 1 < argc) { setenv("KEPLER_CONFIG", argv[++i], 1); }
    kc_load_default(&kc);
    kc_export_kv(&kc);
    if (!getenv("KLLM_CPU") && kc_backend_cpu(&kc)) setenv("KLLM_CPU", "1", 1);
    if (kc.threads > 0 && !getenv("KLLM_THREADS")) {
        char tb[16];
        snprintf(tb, sizeof tb, "%d", kc.threads);
        setenv("KLLM_THREADS", tb, 1);
    }

    const char *model = getenv("KLLM_MODEL");
    if (!model && kc.model[0]) model = kc.model;
    const char *prompt = NULL, *sys = NULL;
    int repl_forced = 0, ctx = kc.ctx;

    Chat c; memset(&c, 0, sizeof c);
    setvbuf(stdin, NULL, _IONBF, 0);   // exec must not lose buffered input
    sp_defaults(&c.sp);
    c.sp.temp = kc.temp;
    c.sp.top_k = kc.top_k;
    c.sp.top_p = kc.top_p;
    c.sp.min_p = kc.min_p;
    c.sp.repeat_penalty = kc.repeat_penalty;
    c.sp.repeat_last = kc.repeat_last;
    c.sp.seed = kc.seed;
    c.npred = kc.n_predict;
    c.stats_on = 1;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "-m") || !strcmp(a, "--model"))          { model = v; i++; }
        else if (!strcmp(a, "-p") || !strcmp(a, "--prompt"))    { prompt = v; i++; }
        else if (!strcmp(a, "--sys"))                           { sys = v; i++; }
        else if (!strcmp(a, "--raw"))                           { c.raw = 1; }
        else if (!strcmp(a, "--think"))                         { c.think = 1; }
        else if (!strcmp(a, "--greedy"))                        { c.greedy = 1; c.sp.temp = 0.0f; }
        else if (!strcmp(a, "--raw-greedy"))                    { c.raw_greedy = 1; }
        else if (!strcmp(a, "--show-all"))                      { c.show_all = 1; }
        else if (!strcmp(a, "--temp"))                          { c.sp.temp = (float)atof(v); i++; }
        else if (!strcmp(a, "--top-k"))                         { c.sp.top_k = atoi(v); i++; }
        else if (!strcmp(a, "--top-p"))                         { c.sp.top_p = (float)atof(v); i++; }
        else if (!strcmp(a, "--min-p"))                         { c.sp.min_p = (float)atof(v); i++; }
        else if (!strcmp(a, "--repeat-penalty"))                { c.sp.repeat_penalty = (float)atof(v); i++; }
        else if (!strcmp(a, "--repeat-last"))                   { c.sp.repeat_last = atoi(v); i++; }
        else if (!strcmp(a, "--seed"))                          { c.sp.seed = strtoull(v, NULL, 10); i++; }
        else if (!strcmp(a, "-n") || !strcmp(a, "--n-predict")) { c.npred = atoi(v); i++; }
        else if (!strcmp(a, "--ctx"))                           { ctx = atoi(v); i++; }
        else if (!strcmp(a, "--n-gpu-layers") || !strcmp(a, "-ngl")) { setenv("KLLM_GPU_LAYERS", v, 1); i++; }
        else if (!strcmp(a, "--repl"))                          { repl_forced = 1; }
        else if (!strcmp(a, "--no-stats"))                      { c.stats_on = 0; }
        else if (!strcmp(a, "--config") && i + 1 < argc)        { i++; }
        else if (!strcmp(a, "-h") || !strcmp(a, "--help"))      { usage(argv[0]); return 0; }
        else { fprintf(stderr, "unknown argument: %s\n", a); usage(argv[0]); return 1; }
    }

    if (!model) {
        fprintf(stderr, "chat: no model selected\n"
                        "      use -m PATH, set KLLM_MODEL, or run `kepler chat <model>`\n");
        return 1;
    }
    if (ctx <= 0) {
        const char *gl = getenv("KLLM_GPU_LAYERS");
        if (gl && *gl) kc.n_gpu_layers = atoi(gl);
        kc.ctx = 0;
        kc_ctx_auto(model, &kc);
        ctx = kc.ctx;
    }

    c.rt = rt_new(model, ctx);
    if (!c.rt) { fprintf(stderr, "failed to load model\n"); return 1; }
    install_sigint();          // after driver init, which may reset handlers
    c.model = strdup(model);
    c.ctx = ctx;
    c.sys = sys ? strdup(sys) : NULL;
    rt_seed(c.rt, c.sp.seed);

    if (c.raw && c.think) {
        fprintf(stderr, "chat: --think is ignored with --raw (no template to open it)\n");
        c.think = 0;
    }

    int interactive = repl_forced || (!prompt && isatty(fileno(stdin)));
    int exit_code = 0;

    if (!interactive) {
        char *text = prompt ? strdup(prompt) : read_all_stdin();
        if (!text) return 1;
        char *pre = make_turn_prompt(&c, text, 1);
        if (!pre) { fprintf(stderr, "prompt too long\n"); return 1; }
        int pt = 0, gt = 0; double pms = 0, gms = 0, ttfb = -1;
        char *asst = NULL;
        if (generate(&c, pre, 1, &asst, &pt, &pms, &gt, &gms, &ttfb)) {
            fprintf(stderr, "generation failed (context full?)\n");
            exit_code = 1;
        } else {
            printf("\n");
            print_stats(&c, pt, pms, gt, gms, ttfb);
        }
        free(asst); free(pre); free(text);
    } else {
        repl(&c);
    }

    hist_clear(&c);
    free(c.h_role); free(c.h_text);
    free(c.sys); free(c.model);
    rt_free(c.rt);
    return exit_code;
}
