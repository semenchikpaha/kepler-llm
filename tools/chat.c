// chat.c — interactive chat (Ollama-style) over the runtime.
//
// No -p and a TTY on stdin => REPL with slash commands. With -p (or piped
// stdin, unless --repl) it runs a single turn and exits.
#include "clocksub.h"
#include "chat.h"
#include "agent_tools.h"
#include "chat_config.h"
#include "lineedit.h"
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
#include <termios.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <pthread.h>

static double now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static volatile sig_atomic_t g_intr;
static int g_raw_on;   // raw terminal mode is on (defined with the editor)

static void on_sigint(int s) { (void)s; g_intr = 1; }

// ---- terminal UI -----------------------------------------------------------
// The footer lives on the last row (a scroll region keeps it there) and the
// spinner updates it from a small thread during prefill. Anything that can
// race with that thread writes under g_out_mtx.
static int g_ui;
static volatile int g_thinking;
static volatile int g_spin_run;
static int g_spin_started;
static pthread_t g_spin_tid;
static pthread_mutex_t g_out_mtx = PTHREAD_MUTEX_INITIALIZER;
static double g_spin_t0;
static char g_ui_model[128] = "model";
static const char *g_ui_backend = "cpu";
static char g_ui_mode[16] = "chat";
static int g_ui_ctx;
static long g_ui_gen;
static double g_ui_tps;
static char g_ui_hint[512];

static void ui_thinking_start(void);
static void ui_thinking_stop(void);
static void ui_footer_update(long gen, double tps);
static void ui_write_out(const char *s, size_t n);
static void ui_done(void);

typedef struct {
    Runtime *rt;
    SampleParams sp;
    int greedy, raw_greedy, think, raw, stats_on, show_all, npred, ctx;
    char *sys, *model;
    int started;                 // KV already holds the base + at least one turn

    // agent state
    int mode;                    // MODE_CHAT / MODE_AGENT / MODE_PLAN
    ChatMode cmode;              // dialect detected from the model template
    const ChatTool *tools;
    int ntools;
    int allow_tools;             // --allow-tools: no approval prompt
    int max_steps;               // tool rounds per user turn
    unsigned approved;           // tools the user allowed for this session
    ChatConfig cfg;              // settings file values (system + user)

    // conversation history (for /save)
    char **h_role, **h_text;
    int n_hist, cap_hist;

    // session totals
    long tot_read, tot_gen;
    double tot_ms, tot_dec_ms;
    int turns;
} Chat;

enum { MODE_CHAT = 0, MODE_AGENT, MODE_PLAN };

static const char *mode_name(int m) {
    return m == MODE_AGENT ? "agent" : m == MODE_PLAN ? "plan" : "chat";
}

static const char *mode_prompt(int m) {
    return m == MODE_AGENT ? "agent> " : m == MODE_PLAN ? "plan> " : "> ";
}

// Bind the tool list to the mode. Call after loading the model and on /mode.
static void mode_bind(Chat *c) {
    AgentToolSet s = agent_tools(c->mode == MODE_PLAN);
    c->tools = s.v;
    c->ntools = s.n;
    snprintf(g_ui_mode, sizeof g_ui_mode, "%s", mode_name(c->mode));
}

static void hist_clear(Chat *c);
static void mouse_set(int on);

// Mirror the live session into the settings struct, so the panel shows what
// the session actually uses (including command-line overrides).
static void cfg_from_chat(Chat *c) {
    ChatConfig *g = &c->cfg;
    snprintf(g->mode, sizeof g->mode, "%s", mode_name(c->mode));
    if (!c->greedy) g->temp = c->sp.temp;
    g->top_k = c->sp.top_k;
    g->top_p = c->sp.top_p;
    g->min_p = c->sp.min_p;
    g->repeat_penalty = c->sp.repeat_penalty;
    g->repeat_last = c->sp.repeat_last;
    g->n_predict = c->npred;
    g->think = c->think;
    g->stats = c->stats_on;
    g->greedy = c->greedy;
    g->allow_tools = c->allow_tools;
    g->max_steps = c->max_steps;
}

// Apply the settings struct to the live session. A mode change resets the
// context, exactly like /mode.
static void chat_apply_cfg(Chat *c) {
    ChatConfig *g = &c->cfg;
    c->sp.temp = g->greedy ? 0.0f : g->temp;
    c->sp.top_k = g->top_k;
    c->sp.top_p = g->top_p;
    c->sp.min_p = g->min_p;
    c->sp.repeat_penalty = g->repeat_penalty;
    c->sp.repeat_last = g->repeat_last;
    if (g->seed_set) { c->sp.seed = g->seed; rt_seed(c->rt, g->seed); }
    c->npred = g->n_predict;
    c->think = g->think;
    c->stats_on = g->stats;
    c->greedy = g->greedy;
    c->allow_tools = g->allow_tools;
    c->max_steps = g->max_steps;
    int m = !strcmp(g->mode, "agent") ? MODE_AGENT
          : !strcmp(g->mode, "plan") ? MODE_PLAN : MODE_CHAT;
    if (m != c->mode) {
        c->mode = m;
        mode_bind(c);
        rt_reset(c->rt);
        c->started = 0;
        hist_clear(c);
        printf("[mode=%s; context reset]\n", mode_name(m));
    }
    mouse_set(g->mouse);
}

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
        "      --mode M         chat | agent | plan (default chat)\n"
        "      --allow-tools    run tools without asking (agent mode; scripts)\n"
        "      --max-steps N    tool rounds per turn (default 8)\n"
        "      --settings       open the settings panel and exit (no model needed)\n"
        "      --repl           force the interactive loop even without a TTY\n"
        "      --no-stats       hide the per-turn stats line\n", a0);
}

static char *read_message(const char *prompt, int tty);
static void cfg_from_chat(Chat *c);
static void chat_apply_cfg(Chat *c);
static int settings_panel(ChatConfig *c, int *saved);
static void ui_done(void);
static void ui_init(Chat *c);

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
      "  /settings        open the settings panel (s saves)\n"
      "  /set key value   change one setting and save it\n"
      "  /mode chat|agent|plan  switch mode (resets context)\n"
      "  /reset /clear    drop the conversation (keeps settings)\n"
      "  /stats on|off    toggle the per-turn stats line\n"
      "  Enter sends; Ctrl+J, Shift+Enter or Alt+Enter add a line break;\n"
      "  a multi-line paste stays one message. Up/Down recall history.\n");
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
        fprintf(stderr, "        first token: %.0f ms (incl. prefill); backend: %s\n",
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
// Tool-call markup must not reach the terminal: hold back a suffix that could
// be the start of a marker until it either completes or turns out to be text.
static const char *const g_markers[] = { "<tool_call>", "<function=" };

static size_t marker_suffix_len(const char *s, size_t n) {
    size_t best = 0;
    for (size_t i = 0; i < sizeof g_markers / sizeof g_markers[0]; i++) {
        const char *m = g_markers[i];
        size_t ml = strlen(m);
        for (size_t k = n < ml - 1 ? n : ml - 1; k > best; k--)
            if (!memcmp(s + n - k, m, k)) { best = k; break; }
    }
    return best;
}

// Earliest complete marker at or after s, or NULL.
static const char *marker_find(const char *s) {
    const char *best = NULL;
    for (size_t i = 0; i < sizeof g_markers / sizeof g_markers[0]; i++) {
        const char *p = strstr(s, g_markers[i]);
        if (p && (!best || p < best)) best = p;
    }
    return best;
}

static int generate(Chat *c, const char *pre, int close_msg, int stream,
                    int hold_markup, char **asst, size_t *shown,
                    int *ptok, double *pms, int *gtok, double *gms, double *ttfb) {
    double t_all = now_ms();             // Enter -> first token, includes prefill
    size_t out_n = 0;                    // bytes already streamed
    *shown = 0;
    if (feed_text(c->rt, pre, ptok, pms)) { ui_thinking_stop(); return -1; }

    char *as = NULL; size_t an = 0, ac = 0;
    int gen = 0;
    double t0 = now_ms(), first = -1, last_foot = 0;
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
        if (first < 0) {
            first = kllm_dt_ms(t_all);
            if (stream) {
                ui_thinking_stop();      // prefill is over, tokens start now
                if (g_ui) { const char *h = "\x1b[?25l"; ssize_t w = write(STDOUT_FILENO, h, 6); (void)w; }
            }
        }
        if (pn > 0) {
            if (think_is_open(piece, pn)) {
                in_think = 1;
            } else if (think_is_close(piece, pn)) {
                in_think = 0;
            } else if (in_think && !c->show_all) {
                if (c->think) {
                    pthread_mutex_lock(&g_out_mtx);
                    fwrite(piece, 1, (size_t)pn, stderr);
                    fflush(stderr);
                    pthread_mutex_unlock(&g_out_mtx);
                }
            } else {
                if (an + (size_t)pn + 1 > ac) {
                    ac = (an + (size_t)pn + 1) * 2;
                    as = realloc(as, ac);
                }
                if (as) {
                    memcpy(as + an, piece, (size_t)pn); an += (size_t)pn; as[an] = 0;
                    if (stream && hold_markup) {
                        // Stream the text up to a marker; once one appears, keep
                        // the rest for the parser so the call renders as a card.
                        const char *mk = marker_find(as + out_n);
                        if (mk) {
                            if ((size_t)(mk - as) > out_n) {
                                ui_write_out(as + out_n, (size_t)(mk - as) - out_n);
                                out_n = (size_t)(mk - as);
                            }
                            hold_markup = 0;    // latched: stop streaming
                        } else {
                            size_t safe = an - marker_suffix_len(as, an);
                            if (safe > out_n) {
                                ui_write_out(as + out_n, safe - out_n);
                                out_n = safe;
                            }
                        }
                    } else if (stream) {
                        ui_write_out(piece, (size_t)pn);
                    }
                }
            }
        }
        gen++;
        if (g_ui && first >= 0) {
            double now = now_ms();
            if (now - last_foot >= 120) {
                ui_footer_update(gen, gen > 0 ? 1000.0 * gen / (now - t0) : 0.0);
                last_foot = now;
            }
        }
        if (rt_feed(c->rt, tok)) break;
    }
    *gms = kllm_dt_ms(t0);
    *gtok = gen;
    *ttfb = first;
    if (stream && hold_markup && as && an > out_n) {
        // Held-back tail was not a tool marker after all.
        ui_write_out(as + out_n, an - out_n);
        out_n = an;
    }
    *shown = out_n;
    ui_thinking_stop();
    if (g_ui) {
        const char *h = "\x1b[?25h";
        ssize_t w = write(STDOUT_FILENO, h, 6);
        (void)w;
        ui_footer_update(gen, *gms > 0 ? 1000.0 * gen / *gms : 0.0);
    }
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
    size_t cap = strlen(user) + (c->sys ? strlen(c->sys) : 0) + 32768;
    if (first)
        for (int i = 0; i < c->ntools; i++)
            cap += strlen(c->tools[i].name ? c->tools[i].name : "") +
                   strlen(c->tools[i].description ? c->tools[i].description : "") +
                   strlen(c->tools[i].spec ? c->tools[i].spec : "") + 64;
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
        ChatMode m = c->cmode ? c->cmode : CHAT_MODE_QWEN;
        if (chat_prompt_mode(msgs, nm, c->tools, c->ntools, m, c->think, out, cap) < 0) {
            free(out); return NULL;
        }
    } else {
        ChatMsg m = { "user", user };
        if (chat_prompt_mode(&m, 1, NULL, 0, c->cmode ? c->cmode : CHAT_MODE_QWEN,
                             c->think, out, cap) < 0) { free(out); return NULL; }
        size_t n = strlen(out);
        if (n + 2 > cap) { free(out); return NULL; }
        memmove(out + 1, out, n + 1);
        out[0] = '\n';
    }
    return out;
}

// Tool results are the user turn that follows an assistant call in ChatML.
// Rendering them as one message keeps consecutive results in one envelope.
static char *make_tool_prompt(Chat *c, const ChatMsg *msgs, int n) {
    size_t cap = 4096;
    for (int i = 0; i < n; i++) cap += strlen(msgs[i].content ? msgs[i].content : "");
    char *out = malloc(cap);
    if (!out) return NULL;
    if (chat_prompt_mode(msgs, n, NULL, 0, c->cmode ? c->cmode : CHAT_MODE_QWEN,
                         c->think, out, cap) < 0) { free(out); return NULL; }
    size_t len = strlen(out);
    memmove(out + 1, out, len + 1);
    out[0] = '\n';
    return out;
}

static void install_sigint(void) {
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint; sigemptyset(&sa.sa_mask); sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
}

static const char *g_exe;

static void term_restore(void);   // defined with the raw-mode editor below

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
    term_restore();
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
    } else if (!strcmp(cmd, "settings")) {
        char path[1024] = "";
        chatc_user_path(path, sizeof path);
        if (!g_raw_on) {
            chatc_print(stdout, &c->cfg);
            printf("[config: %s]\n", path);
            return 0;
        }
        cfg_from_chat(c);
        int saved = 0, was_ui = g_ui;
        if (was_ui) ui_done();
        int changed = settings_panel(&c->cfg, &saved);
        chat_apply_cfg(c);
        if (changed && !saved) saved = chatc_save(&c->cfg) == 0;
        if (was_ui) ui_init(c);
        printf("[settings %s%s; %s]\n", changed ? "updated" : "unchanged",
               saved ? ", saved" : "", path);
    } else if (!strcmp(cmd, "set")) {
        char key[64] = "", val[512] = "";
        if (*arg) {
            char *sp = strchr(arg, ' ');
            if (sp) {
                *sp = 0;
                snprintf(key, sizeof key, "%s", arg);
                snprintf(val, sizeof val, "%s", sp + 1);
            } else {
                snprintf(key, sizeof key, "%s", arg);
            }
        }
        char path[1024] = "";
        chatc_user_path(path, sizeof path);
        if (!key[0]) {
            printf("[usage: /set key value]  keys: mode temp top_k top_p min_p "
                   "repeat repeat_last n_predict think greedy stats allow_tools "
                   "max_steps mouse model ctx seed\n");
            return 0;
        }
        // Pull live /temp, /mode, ... values into the struct first, so applying
        // the one key just changed does not revert them.
        cfg_from_chat(c);
        if (chatc_set(&c->cfg, key, val) != 0) {
            printf("[unknown key or bad value: %s]\n", key);
        } else {
            if (!strcmp(key, "model") || !strcmp(key, "ctx")) {
                printf("[%s=%s; takes effect on the next start]\n", key, val);
            } else {
                chat_apply_cfg(c);
                printf("[%s=%s]\n", key, val);
            }
            if (chatc_save(&c->cfg) == 0) printf("[saved to %s]\n", path);
            else printf("[could not write %s]\n", path);
        }
    } else if (!strcmp(cmd, "mode")) {
        int m = !strcmp(arg, "agent") ? MODE_AGENT
              : !strcmp(arg, "plan") ? MODE_PLAN
              : !strcmp(arg, "chat") ? MODE_CHAT : -1;
        if (m < 0) {
            printf("[usage: /mode chat|agent|plan]\n");
        } else if (m == c->mode) {
            printf("[mode=%s]\n", mode_name(m));
        } else {
            c->mode = m;
            snprintf(c->cfg.mode, sizeof c->cfg.mode, "%s", mode_name(m));
            mode_bind(c);
            rt_reset(c->rt); c->started = 0; hist_clear(c);
            printf("[mode=%s; context reset]\n", mode_name(m));
            if (c->raw)
                printf("[note: /raw off is required for tool calls]\n");
        }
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

// ---- terminal line editing -------------------------------------------------
// The REPL needs a raw line editor: in canonical mode the kernel echoes arrow
// keys as ESC[.. and turns every newline inside a paste into a submitted line.
// Here we read bytes ourselves, draw the line, and understand arrows, Home/End,
// Delete and bracketed paste. ISIG stays on, so Ctrl-C still interrupts both
// editing and generation through the normal signal handler.

static struct termios g_saved_tio;
static int g_raw_on;

static void mouse_set(int on);   // defined with the key reader below

static void term_restore(void) {
    ui_done();
    if (!g_raw_on) return;
    mouse_set(0);
    static const char off[] = "\x1b[?2004l\x1b[>4m";
    ssize_t w = write(STDOUT_FILENO, off, sizeof off - 1);
    (void)w;
    tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_tio);
    g_raw_on = 0;
}

static int term_raw(void) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return 0;
    if (tcgetattr(STDIN_FILENO, &g_saved_tio) < 0) return 0;
    struct termios t = g_saved_tio;
    t.c_lflag &= ~(ICANON | ECHO | IEXTEN);   // keep ISIG for Ctrl-C
    t.c_iflag &= ~(IXON | ICRNL);             // let CR/LF arrive unchanged
    t.c_cc[VMIN] = 1;
    t.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &t) < 0) return 0;
    // Bracketed paste keeps a pasted article one message; modifyOtherKeys
    // makes Shift/Ctrl+Enter distinguishable from plain Enter on terminals
    // that support it (others simply keep Ctrl+J as the line break).
    static const char on[] = "\x1b[?2004h\x1b[>4;2m";
    ssize_t w = write(STDOUT_FILENO, on, sizeof on - 1);
    (void)w;
    g_raw_on = 1;
    return 1;
}

static int term_width(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
    const char *c = getenv("COLUMNS");
    int v = c ? atoi(c) : 0;
    return v > 0 ? v : 80;
}

static int term_rows(void) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) return ws.ws_row;
    const char *l = getenv("LINES");
    int v = l ? atoi(l) : 0;
    return v > 0 ? v : 24;
}

static void footer_draw_locked(void) {
    if (!g_ui) return;
    int rows = term_rows(), cols = term_width();
    if (rows < 6 || cols < 20) return;

    char body[640];
    if (g_ui_hint[0]) {
        snprintf(body, sizeof body, "%s", g_ui_hint);
    } else if (g_thinking) {
        static const char *fr[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };
        double el = now_ms() - g_spin_t0;
        int idx = (int)(el / 80.0) % 10;
        snprintf(body, sizeof body, "%s thinking… %.1fs  |  %s  |  %s  |  [%s]  |  ctx %d",
                 fr[idx], el / 1000.0, g_ui_model, g_ui_backend, g_ui_mode, g_ui_ctx);
    } else {
        snprintf(body, sizeof body, "%s  |  %s  |  [%s]  |  ctx %d  |  gen %ld tok  |  %.1f tok/s",
                 g_ui_model, g_ui_backend, g_ui_mode, g_ui_ctx, g_ui_gen, g_ui_tps);
    }
    if ((int)strlen(body) > cols - 1) body[cols - 1] = 0;

    char out[768];
    int n = snprintf(out, sizeof out, "\x1b" "7\x1b[%d;1H\x1b[K%s\x1b" "8", rows, body);
    if (n > 0) { ssize_t w = write(STDOUT_FILENO, out, (size_t)n); (void)w; }
}

static void footer_draw(void) {
    pthread_mutex_lock(&g_out_mtx);
    footer_draw_locked();
    pthread_mutex_unlock(&g_out_mtx);
}

static void *spinner_fn(void *arg) {
    (void)arg;
    while (g_spin_run) {
        footer_draw();
        struct timespec ts = { 0, 80 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void ui_thinking_start(void) {
    if (!g_ui) return;
    g_thinking = 1;
    g_spin_t0 = now_ms();
    g_spin_run = 1;
    g_spin_started = pthread_create(&g_spin_tid, NULL, spinner_fn, NULL) == 0;
    if (!g_spin_started) g_spin_run = 0;
    footer_draw();
}

static void ui_thinking_stop(void) {
    if (!g_thinking && !g_spin_run) return;
    g_thinking = 0;
    g_spin_run = 0;
    if (g_spin_started) { pthread_join(g_spin_tid, NULL); g_spin_started = 0; }
    footer_draw();
}

static void ui_footer_update(long gen, double tps) {
    if (!g_ui) return;
    g_ui_gen = gen;
    g_ui_tps = tps;
    footer_draw();
}

static void ui_write_out(const char *s, size_t n) {
    pthread_mutex_lock(&g_out_mtx);
    fwrite(s, 1, n, stdout);
    fflush(stdout);
    pthread_mutex_unlock(&g_out_mtx);
}

// While the line starts with "/", turn the footer into a command palette.
// The rendered spans are kept so a click on the footer can pick one.
static const char *g_hint_cmd[24];
static int g_hint_col[24], g_hint_len[24], g_nhints;

static void ui_hint(const char *buf, size_t len) {
    if (!g_ui) return;
    char hint[512] = "";
    g_nhints = 0;
    if (len > 0 && buf[0] == '/' &&
        !memchr(buf, ' ', len) && !memchr(buf, '\n', len)) {
        static const char *cmds[] = {
            "/help", "/settings", "/mode", "/session", "/clear", "/reset",
            "/save", "/model", "/ctx", "/n", "/temp", "/topk", "/topp",
            "/minp", "/repeat", "/repeat-n", "/seed", "/think", "/greedy",
            "/raw", "/stats", "/sys", "/exit", "/quit", NULL
        };
        size_t o = 0;
        o += (size_t)snprintf(hint + o, sizeof hint - o, "commands");
        for (int i = 0; cmds[i] && o + 40 < sizeof hint; i++) {
            if (strncmp(cmds[i], buf, len)) continue;
            o += (size_t)snprintf(hint + o, sizeof hint - o, "  %s", cmds[i]);
            if (g_nhints < (int)(sizeof g_hint_cmd / sizeof g_hint_cmd[0])) {
                g_hint_col[g_nhints] = (int)o - (int)strlen(cmds[i]);
                g_hint_len[g_nhints] = (int)strlen(cmds[i]);
                g_hint_cmd[g_nhints] = cmds[i];
                g_nhints++;
            }
        }
        if (!strcmp(hint, "commands")) { hint[0] = 0; g_nhints = 0; }
    }
    pthread_mutex_lock(&g_out_mtx);
    memcpy(g_ui_hint, hint, sizeof g_ui_hint);
    footer_draw_locked();
    pthread_mutex_unlock(&g_out_mtx);
}

static void ui_init(Chat *c) {
    if (!isatty(STDOUT_FILENO) || !isatty(STDIN_FILENO)) return;
    g_ui_ctx = rt_n_ctx(c->rt);
    g_ui_backend = rt_gpu_active(c->rt) ? "gpu" : "cpu";
    const char *b = c->model ? strrchr(c->model, '/') : NULL;
    b = b ? b + 1 : (c->model ? c->model : "model");
    snprintf(g_ui_model, sizeof g_ui_model, "%s", b);
    char *dot = strrchr(g_ui_model, '.');
    if (dot && dot != g_ui_model) *dot = 0;
    // The full name plus the counters does not fit an 80-column footer.
    // Keep the family and size ("Qwen3.5-0.8B"); /settings has the full path.
    char *d1 = strchr(g_ui_model, '-');
    if (d1) {
        char *d2 = strchr(d1 + 1, '-');
        if (d2) *d2 = 0;
    }
    int rows = term_rows();
    if (rows < 6) return;
    char seq[64];
    int n = snprintf(seq, sizeof seq, "\x1b[1;%dr\x1b[H", rows - 1);
    ssize_t w = write(STDOUT_FILENO, seq, (size_t)n);
    (void)w;
    g_ui = 1;
    footer_draw();
}

static void ui_done(void) {
    if (!g_ui) return;
    ui_thinking_stop();
    pthread_mutex_lock(&g_out_mtx);
    int rows = term_rows();
    char seq[96];
    int n = snprintf(seq, sizeof seq, "\x1b[?25h\x1b" "7\x1b[%d;1H\x1b[K\x1b" "8\x1b[r", rows);
    ssize_t w = write(STDOUT_FILENO, seq, (size_t)n);
    (void)w;
    g_ui_hint[0] = 0;
    g_ui = 0;
    pthread_mutex_unlock(&g_out_mtx);
}

static unsigned char g_in[4096];
static size_t g_in_n, g_in_i;

// SGR mouse reporting (ESC[?1000h + 1006h). Enabled only in raw mode and only
// while the config asks for it; a click or wheel event is returned as
// KEY_MOUSE with the button/x/y globals filled in.
#define KEY_MOUSE (-3)
static int g_mouse_on, g_mouse_b, g_mouse_x, g_mouse_y, g_mouse_release;

static void mouse_set(int on) {
    if (!g_raw_on || g_mouse_on == on) return;
    const char *seq = on ? "\x1b[?1000h\x1b[?1006h" : "\x1b[?1000l\x1b[?1006l";
    ssize_t w = write(STDOUT_FILENO, seq, strlen(seq));
    (void)w;
    g_mouse_on = on;
}

// 1 = data, 0 = EOF, -1 = error, -2 = interrupted by Ctrl-C.
static int refill_keys(void) {
    for (;;) {
        if (g_in_i < g_in_n) return 1;
        ssize_t n = read(STDIN_FILENO, g_in, sizeof g_in);
        if (n > 0) { g_in_i = 0; g_in_n = (size_t)n; return 1; }
        if (n == 0) return 0;
        if (errno == EINTR) { if (g_intr) return -2; continue; }
        return -1;
    }
}

// 1 = byte, 0 = EOF, -1 = error, -2 = interrupted by Ctrl-C, KEY_MOUSE.
static int read_key(unsigned char *c) {
    int r = refill_keys();
    if (r <= 0) return r;
    if (g_in[g_in_i] == 0x1b && g_in_i + 2 < g_in_n &&
        g_in[g_in_i + 1] == '[' && g_in[g_in_i + 2] == '<') {
        size_t j = g_in_i + 3;
        int vals[3] = { 0, 0, 0 }, vi = 0, ok = 1;
        while (j < g_in_n && g_in[j] != 'M' && g_in[j] != 'm') {
            unsigned char ch = g_in[j];
            if (ch == ';') { if (++vi > 2) { ok = 0; break; } }
            else if (ch >= '0' && ch <= '9') vals[vi] = vals[vi] * 10 + (ch - '0');
            else { ok = 0; break; }
            j++;
        }
        if (ok && j < g_in_n) {
            g_mouse_b = vals[0];
            g_mouse_x = vals[1];
            g_mouse_y = vals[2];
            g_mouse_release = g_in[j] == 'm';
            g_in_i = j + 1;
            return KEY_MOUSE;
        }
        if (ok && j >= g_in_n) {
            // A report split across reads: keep the prefix and read the rest.
            size_t have = g_in_n - g_in_i;
            memmove(g_in, g_in + g_in_i, have);
            g_in_i = 0;
            g_in_n = have;
            ssize_t n = read(STDIN_FILENO, g_in + g_in_n, sizeof g_in - g_in_n);
            if (n > 0) { g_in_n += (size_t)n; return read_key(c); }
            if (n < 0 && errno == EINTR && !g_intr) return read_key(c);
        }
    }
    *c = g_in[g_in_i++];
    return 1;
}

// One-row, horizontally scrolling render. Keeping the editor on a single row
// avoids fragile wrap arithmetic; a long paste scrolls around the cursor.
// Geometry of the last prompt render, for click-to-cursor and palette clicks.
static const char *g_draw_prompt;
static size_t g_draw_pw, g_draw_start, g_draw_avail;

static void draw_line(const LineEdit *e, const char *prompt) {
    int w = term_width();
    if (w < 16) w = 16;
    size_t pw = le_visual_cols(prompt, strlen(prompt));
    size_t avail = (size_t)w > pw + 1 ? (size_t)w - pw - 1 : 8;
    size_t cur = le_visual_cols(e->buf, e->pos);
    size_t start = cur >= avail ? cur - avail + 1 : 0;
    size_t end = start + avail;
    g_draw_prompt = prompt;
    g_draw_pw = pw;
    g_draw_start = start;
    g_draw_avail = avail;

    size_t i = 0, col = 0;
    while (i < e->len && col < start) {
        unsigned char b = (unsigned char)e->buf[i];
        if (b == '\n' || (b & 0xC0) != 0x80) col++;
        i++;
        while (i < e->len && ((unsigned char)e->buf[i] & 0xC0) == 0x80) i++;
    }

    char *out = malloc((avail + 1) * 3 + 1);
    if (!out) return;
    size_t o = 0;
    col = start;
    while (i < e->len && col < end) {
        unsigned char b = (unsigned char)e->buf[i];
        if (b == '\n') {
            out[o++] = (char)0xE2; out[o++] = (char)0x86; out[o++] = (char)0xB5;
            i++; col++;
        } else if ((b & 0xC0) == 0x80) {
            i++;
        } else {
            size_t n = 1;
            while (i + n < e->len && ((unsigned char)e->buf[i + n] & 0xC0) == 0x80) n++;
            memcpy(out + o, e->buf + i, n);
            o += n; i += n; col++;
        }
    }
    out[o] = 0;

    fputs("\r\x1b[K", stdout);
    fputs(prompt, stdout);
    fputs(out, stdout);
    free(out);

    size_t ccol = pw + (cur - start);
    fputs("\r", stdout);
    if (ccol) printf("\x1b[%zuC", ccol);
    fflush(stdout);
}

// Byte offset for a visual column in the line buffer (UTF-8 aware).
static size_t pos_for_visual(const char *buf, size_t len, size_t vc) {
    size_t i = 0, col = 0;
    while (i < len && col < vc) {
        unsigned char b = (unsigned char)buf[i];
        if (b == '\n') { i++; col++; continue; }
        i++;
        while (i < len && ((unsigned char)buf[i] & 0xC0) == 0x80) i++;
        col++;
    }
    return i;
}

// Replace the line contents as if typed; used by palette clicks.
static void line_set(LineEdit *e, const char *s) {
    e->len = 0;
    e->pos = 0;
    if (e->cap) e->buf[0] = 0;
    for (const char *p = s; *p; p++) le_feed(e, (unsigned char)*p);
}

// Mouse at the prompt: footer picks a palette command, the input row moves the
// cursor by click, and the wheel walks the input history.
static int handle_mouse(LineEdit *e) {
    if (!g_ui || !g_mouse_on) return 0;
    int rows = term_rows();
    int wheel = (g_mouse_b & 64) != 0;
    if (wheel) {
        const char *seq = (g_mouse_b & 3) == 0 ? "\x1b[A" : "\x1b[B";
        for (; *seq; seq++) le_feed(e, (unsigned char)*seq);
        return 1;
    }
    if (g_mouse_release || (g_mouse_b & 3) != 0) return 0;
    if (g_mouse_y == rows && g_nhints > 0) {
        int x = g_mouse_x - 1;
        for (int i = 0; i < g_nhints; i++) {
            if (x >= g_hint_col[i] && x < g_hint_col[i] + g_hint_len[i]) {
                line_set(e, g_hint_cmd[i]);
                return 1;
            }
        }
        return 0;
    }
    if (g_mouse_y == rows - 1) {
        int x = g_mouse_x - 1;
        if (x < 0 || (size_t)x < g_draw_pw) return 0;
        size_t vc = g_draw_start + ((size_t)x - g_draw_pw);
        e->pos = pos_for_visual(e->buf, e->len, vc);
        return 1;
    }
    return 0;
}

static char *read_message_tty(const char *prompt) {
    LineEdit e;
    le_init(&e);
    ui_hint("", 0);
    draw_line(&e, prompt);
    for (;;) {
        unsigned char c;
        int r = read_key(&c);
        if (r == KEY_MOUSE) {
            if (handle_mouse(&e)) { ui_hint(e.buf, e.len); draw_line(&e, prompt); }
            continue;
        }
        if (r == -2) {                       // Ctrl-C while editing: drop line
            g_intr = 0;
            fputs("^C\n", stdout);
            le_reset(&e);
            ui_hint("", 0);
            draw_line(&e, prompt);
            continue;
        }
        if (r <= 0) { le_free(&e); return NULL; }

        if (le_feed(&e, c)) {
            if (e.submit) {
                fputc('\n', stdout);
                fflush(stdout);
                ui_hint("", 0);
                char *line = le_take_line(&e);
                le_free(&e);
                return line;
            }
            if (e.eof) { fputc('\n', stdout); fflush(stdout); ui_hint("", 0); le_free(&e); return NULL; }
            if (e.cancel) {
                fputs("^C\n", stdout);
                le_clear(&e);
                le_reset(&e);
                ui_hint("", 0);
                draw_line(&e, prompt);
                continue;
            }
        }
        if (e.clear) { e.clear = 0; fputs("\x1b[2J\x1b[H", stdout); }
        // A paste arrives in chunks; don't repaint for every byte inside it.
        if (g_in_i >= g_in_n || !e.paste) {
            ui_hint(e.buf ? e.buf : "", e.len);
            draw_line(&e, prompt);
        }
    }
}

// ---- settings panel --------------------------------------------------------
// A floating list drawn over the bottom rows (the transcript above stays
// visible). Written in the same spirit as the command palette: arrows move,
// Enter toggles, the wheel changes the selected value, clicks select a row.

typedef struct {
    const char *key;
    const char *label;
    int kind;                    // 0 mode, 1 float, 2 int, 3 bool
    float fmin, fmax, fstep;
    int imin, imax, istep;
} SRow;

static const SRow g_srows[] = {
    { "mode",        "mode",                0, 0, 0, 0, 0, 0, 0 },
    { "temp",        "temperature",         1, 0.0f, 2.0f, 0.05f, 0, 0, 0 },
    { "top_k",       "top_k",               2, 0, 0, 0, 0, 1000, 1 },
    { "top_p",       "top_p",               1, 0.0f, 1.0f, 0.05f, 0, 0, 0 },
    { "min_p",       "min_p",               1, 0.0f, 1.0f, 0.01f, 0, 0, 0 },
    { "repeat",      "repeat penalty",      1, 0.0f, 4.0f, 0.01f, 0, 0, 0 },
    { "repeat_last", "repeat last N",       2, 0, 0, 0, 0, 4096, 8 },
    { "n_predict",   "max new tokens",      2, 0, 0, 0, 0, 32768, 16 },
    { "think",       "show thinking",       3, 0, 0, 0, 0, 0, 0 },
    { "greedy",      "greedy sampling",     3, 0, 0, 0, 0, 0, 0 },
    { "stats",       "stats line",          3, 0, 0, 0, 0, 0, 0 },
    { "allow_tools", "tools without asking",3, 0, 0, 0, 0, 0, 0 },
    { "max_steps",   "tool rounds per turn",2, 0, 0, 0, 1, 64, 1 },
    { "mouse",       "mouse",               3, 0, 0, 0, 0, 0, 0 },
};

#define SROW_N ((int)(sizeof g_srows / sizeof g_srows[0]))

static float *sfloat(ChatConfig *c, const char *k) {
    if (!strcmp(k, "temp")) return &c->temp;
    if (!strcmp(k, "top_p")) return &c->top_p;
    if (!strcmp(k, "min_p")) return &c->min_p;
    if (!strcmp(k, "repeat")) return &c->repeat_penalty;
    return NULL;
}

static int *sint(ChatConfig *c, const char *k) {
    if (!strcmp(k, "top_k")) return &c->top_k;
    if (!strcmp(k, "repeat_last")) return &c->repeat_last;
    if (!strcmp(k, "n_predict")) return &c->n_predict;
    if (!strcmp(k, "max_steps")) return &c->max_steps;
    return NULL;
}

static int *sbool(ChatConfig *c, const char *k) {
    if (!strcmp(k, "think")) return &c->think;
    if (!strcmp(k, "greedy")) return &c->greedy;
    if (!strcmp(k, "stats")) return &c->stats;
    if (!strcmp(k, "allow_tools")) return &c->allow_tools;
    if (!strcmp(k, "mouse")) return &c->mouse;
    return NULL;
}

static void srow_text(const ChatConfig *c, int row, char *out, size_t cap) {
    const SRow *r = &g_srows[row];
    if (r->kind == 0) {
        snprintf(out, cap, "%s", c->mode);
    } else if (r->kind == 1) {
        float *p = sfloat((ChatConfig *)c, r->key);
        snprintf(out, cap, "%.2f", p ? *p : 0.0f);
    } else if (r->kind == 2) {
        int *p = sint((ChatConfig *)c, r->key);
        if (!strcmp(r->key, "n_predict") && p && *p == 0) snprintf(out, cap, "unlimited");
        else snprintf(out, cap, "%d", p ? *p : 0);
    } else {
        int *p = sbool((ChatConfig *)c, r->key);
        snprintf(out, cap, "%s", p && *p ? "on" : "off");
    }
}

static void srow_step(ChatConfig *c, int row, int dir) {
    const SRow *r = &g_srows[row];
    if (r->kind == 0) {
        const char *order[3] = { "chat", "agent", "plan" };
        int at = 0;
        for (int i = 0; i < 3; i++) if (!strcmp(c->mode, order[i])) at = i;
        at = (at + dir + 3) % 3;
        snprintf(c->mode, sizeof c->mode, "%s", order[at]);
    } else if (r->kind == 1) {
        float *p = sfloat(c, r->key);
        if (!p) return;
        *p += (float)dir * r->fstep;
        if (*p < r->fmin) *p = r->fmin;
        if (*p > r->fmax) *p = r->fmax;
    } else if (r->kind == 2) {
        int *p = sint(c, r->key);
        if (!p) return;
        *p += dir * r->istep;
        if (*p < r->imin) *p = r->imin;
        if (*p > r->imax) *p = r->imax;
    }
}

static void srow_toggle(ChatConfig *c, int row) {
    const SRow *r = &g_srows[row];
    if (r->kind == 0) srow_step(c, row, 1);
    else if (r->kind == 3) {
        int *p = sbool(c, r->key);
        if (p) *p = !*p;
    }
}

static int panel_height(void) { return SROW_N + 5; }

static void panel_draw(const ChatConfig *c, int sel, const char *path,
                       const char *status) {
    int rows = term_rows();
    int h = panel_height();
    int top = rows - h + 1;
    if (top < 1) top = 1;
    printf("\x1b[?25l");
    for (int i = 0; i < h; i++) {
        printf("\x1b[%d;1H\x1b[K", top + i);
        if (i == 0) {
            printf(" Settings  \x1b[2m%s\x1b[0m", path);
        } else if (i == 1 || i == 2 + SROW_N) {
            printf("\x1b[2m");
            for (int k = 0; k < term_width() - 1; k++) putchar('-');
            printf("\x1b[0m");
        } else if (i >= 2 && i < 2 + SROW_N) {
            int row = i - 2;
            char val[64];
            srow_text(c, row, val, sizeof val);
            if (row == sel) printf("\x1b[7m > ");
            else printf("   ");
            printf("%-22s %-16s", g_srows[row].label, val);
            if (row == sel) printf("\x1b[0m");
        } else if (i == 3 + SROW_N) {
            printf("\x1b[2m arrows: move/change   enter: toggle   "
                   "s: save   esc: close (saves)\x1b[0m");
        } else {
            printf("\x1b[2m %s\x1b[0m", status);
        }
    }
    fflush(stdout);
}

// Short follow-up read for escape sequences; a lone Esc must not block.
static int key_timeout(unsigned char *c, int ms) {
    if (g_in_i < g_in_n) { *c = g_in[g_in_i++]; return 1; }
    struct pollfd p = { STDIN_FILENO, POLLIN, 0 };
    int pr = poll(&p, 1, ms);
    if (pr <= 0) return pr;
    return read_key(c);
}

// Returns 1 when a value changed. `saved` tells whether 's' wrote the file.
static int settings_panel(ChatConfig *c, int *saved) {
    if (!g_raw_on) return 0;
    int rows = term_rows();
    if (rows < panel_height() + 2) {
        printf("[terminal too small for the settings panel; use /settings in a "
               "larger window]\n");
        return 0;
    }
    char path[1024] = "";
    chatc_user_path(path, sizeof path);
    int sel = 0, changed = 0;
    char status[256];
    snprintf(status, sizeof status,
             "changes apply on close and are saved (s saves now)");
    *saved = 0;
    mouse_set(1);

    for (;;) {
        panel_draw(c, sel, path, status);
        unsigned char k;
        int r = read_key(&k);
        if (r == KEY_MOUSE) {
            int top = term_rows() - panel_height() + 1;
            if (g_mouse_b & 64) {
                srow_step(c, sel, (g_mouse_b & 3) == 0 ? 1 : -1);
                changed = 1;
            } else if (!g_mouse_release && (g_mouse_b & 3) == 0) {
                int idx = g_mouse_y - (top + 2);
                if (idx >= 0 && idx < SROW_N) {
                    if (idx == sel) { srow_toggle(c, idx); changed = 1; }
                    else sel = idx;
                }
            }
            continue;
        }
        if (r <= 0) break;
        if (k == 0x1b) {
            unsigned char k2 = 0, k3 = 0;
            if (key_timeout(&k2, 30) == 1 && k2 == '[' && key_timeout(&k3, 30) == 1) {
                if (k3 == 'A' && sel > 0) sel--;
                else if (k3 == 'B' && sel < SROW_N - 1) sel++;
                else if (k3 == 'C') { srow_step(c, sel, 1); changed = 1; }
                else if (k3 == 'D') { srow_step(c, sel, -1); changed = 1; }
                continue;
            }
            break;                       // lone Esc closes
        }
        if (k == 'q' || k == 'Q') break;
        if (k == 's' || k == 'S') {
            if (chatc_save(c) == 0) {
                *saved = 1;
                snprintf(status, sizeof status, "saved to %s", path);
            } else {
                snprintf(status, sizeof status, "error: could not write %s", path);
            }
            continue;
        }
        if (k == 'j' && sel < SROW_N - 1) { sel++; continue; }
        if (k == 'k' && sel > 0) { sel--; continue; }
        if (k == 'h') { srow_step(c, sel, -1); changed = 1; continue; }
        if (k == 'l') { srow_step(c, sel, 1); changed = 1; continue; }
        if (k == '\t') { sel = (sel + 1) % SROW_N; continue; }
        if (k == '\r' || k == '\n' || k == ' ') { srow_toggle(c, sel); changed = 1; continue; }
    }

    int top = term_rows() - panel_height() + 1;
    printf("\x1b[?25h");
    for (int i = 0; i < panel_height(); i++) printf("\x1b[%d;1H\x1b[K", top + i);
    printf("\x1b[%d;1H", term_rows());
    fflush(stdout);
    return changed;
}

static char *read_message(const char *prompt, int tty) {
    if (tty) return read_message_tty(prompt);
    fputs(prompt, stdout);
    fflush(stdout);
    return chat_read_message(stdin);
}

static int tool_index(Chat *c, const char *name) {
    for (int i = 0; i < c->ntools; i++)
        if (!strcmp(c->tools[i].name, name)) return i;
    return -1;
}

// Dangerous tools (write/exec) ask first unless --allow-tools or the user
// already chose "always" for that tool. Without a TTY the answer is no.
static int approve_tool(Chat *c, int idx, const char *name) {
    if (!agent_tool_needs_approval(name)) return 1;
    if (c->allow_tools) return 1;
    if (idx >= 0 && idx < 32 && (c->approved & (1u << idx))) return 1;
    if (!g_raw_on) {
        printf("  denied: %s needs approval and there is no TTY (use --allow-tools)\n", name);
        return 0;
    }
    printf("  allow? [y]es / [n]o / [a]lways: ");
    fflush(stdout);
    int ok = 0;
    for (;;) {
        unsigned char k = 0;
        int r = read_key(&k);
        if (r <= 0) break;
        if (k == 'y' || k == 'Y') { ok = 1; printf("y\n"); break; }
        if (k == 'a' || k == 'A') {
            ok = 1;
            if (idx >= 0 && idx < 32) c->approved |= 1u << idx;
            printf("always\n");
            break;
        }
        if (k == '\r' || k == '\n' || k == 'n' || k == 'N' || k == 0x1b) {
            printf("n\n");
            break;
        }
    }
    fflush(stdout);
    return ok;
}

// One user turn. In chat mode output streams as before; agent and plan buffer
// the reply so a tool call can be rendered as a card instead of raw markup.
static void run_turn(Chat *c, const char *line) {
    char *pre = make_turn_prompt(c, line, !c->started);
    if (!pre) { printf("[prompt too long]\n"); return; }
    hist_push(c, "user", line);

    int total_pt = 0, total_gt = 0, ttfb = -1, rounds = 0, final_step = 0;
    double total_pms = 0, total_gms = 0;

    for (;;) {
        printf("\nassistant: "); fflush(stdout);
        ui_thinking_start();
        int pt = 0, gt = 0; double pms = 0, gms = 0, tf = -1;
        char *asst = NULL;
        size_t shown = 0;
        // Agent replies stream too, but hold back tool-call markup so a call
        // turns into a card instead of leaking <tool_call> into the terminal.
        int hold_markup = c->mode != MODE_CHAT && !c->raw;
        // Release the mouse while tokens stream: the terminal's own wheel
        // scrollback keeps working and no reports pile up in the input buffer.
        mouse_set(0);
        if (generate(c, pre, !c->raw, 1, hold_markup, &asst, &shown,
                     &pt, &pms, &gt, &gms, &tf)) {
            printf("\n[error: context full? use /reset]\n");
            free(asst); free(pre);
            printf("\n");
            print_stats(c, total_pt, total_pms, total_gt, total_gms, ttfb);
            return;
        }
        c->started = 1;
        total_pt += pt; total_gt += gt; total_pms += pms; total_gms += gms;
        if (ttfb < 0) ttfb = tf;
        hist_push(c, "assistant", asst ? asst : "");

        ChatToolCalls tc = {0};
        char *clean = NULL;
        if (c->mode != MODE_CHAT && !c->raw)
            chat_parse_calls_mode(asst ? asst : "", c->cmode, &tc, &clean);
        else
            clean = strdup(asst ? asst : "");

        if (clean && clean[0]) {
            size_t cl = strlen(clean);
            if (cl > shown && asst && !strncmp(clean, asst, shown))
                ui_write_out(clean + shown, cl - shown);
        }
        if (tc.n) printf("\n");
        free(clean);
        free(asst);

        if (!tc.n) { chat_tool_calls_free(&tc); break; }

        if (final_step || g_intr) {
            if (g_intr) printf("\n[interrupted]\n");
            else printf("[tool budget exhausted; not running more calls]\n");
            chat_tool_calls_free(&tc);
            break;
        }

        size_t slots = (size_t)tc.n + 1;
        char **results = calloc(slots, sizeof *results);
        ChatMsg *tmsgs = calloc(slots, sizeof *tmsgs);
        int nres = 0;
        if (!results || !tmsgs) {
            free(results); free(tmsgs); chat_tool_calls_free(&tc);
            printf("[out of memory]\n");
            break;
        }
        for (int i = 0; i < tc.n; i++) {
            const char *name = tc.v[i].name ? tc.v[i].name : "";
            char *sum = agent_tool_summary(name, tc.v[i].args);
            printf("  \xe2\x8f\xba %s\n", sum ? sum : name);
            int ti = tool_index(c, name);
            char *res = NULL;
            int ok = 0;
            if (ti < 0) {
                // A mode that did not offer the tool must not run it.
                size_t need = strlen(name) + 64;
                res = malloc(need);
                if (res)
                    snprintf(res, need, "ERROR: tool \"%s\" is not available in %s mode.",
                             name, mode_name(c->mode));
            } else if (!approve_tool(c, ti, name)) {
                res = strdup("ERROR: the user denied this tool call.");
            } else {
                ok = agent_tool_run(name, tc.v[i].args, &res) == 0;
            }
            if (!res) res = strdup("ERROR: tool returned no result.");
            if (ok) {
                printf("  \xe2\x9c\x93 ok\n");
            } else {
                char one[160];
                size_t n = 0;
                const char *e = res ? res : "";
                while (e[n] && n + 1 < sizeof one && e[n] != '\n') { one[n] = e[n]; n++; }
                one[n] = 0;
                printf("  \xe2\x9c\x97 %s\n", one[0] ? one : "failed");
            }
            free(sum);
            hist_push(c, "tool", res);
            results[nres] = res;
            tmsgs[nres].role = "tool";
            tmsgs[nres].content = res;
            nres++;
        }
        chat_tool_calls_free(&tc);

        rounds++;
        int stop_after = g_intr || rounds >= c->max_steps;
        if (stop_after) {
            if (g_intr) {
                printf("\n[interrupted]\n");
            } else {
                const char *note =
                    "[tool budget for this turn is exhausted; answer the user now "
                    "without calling more tools.]";
                results[nres] = strdup(note);
                if (results[nres]) {
                    hist_push(c, "tool", note);
                    tmsgs[nres].role = "tool";
                    tmsgs[nres].content = results[nres];
                    nres++;
                }
                final_step = 1;
            }
        }

        free(pre);
        pre = make_tool_prompt(c, tmsgs, nres);
        for (int i = 0; i < nres; i++) free(results[i]);
        free(results); free(tmsgs);
        if (!pre) { printf("[tool response too long]\n"); break; }
        if (g_intr) break;
    }

    printf("\n");
    print_stats(c, total_pt, total_pms, total_gt, total_gms, ttfb);
    free(pre);
    mouse_set(c->cfg.mouse);
}

static void repl(Chat *c) {
    int tty = term_raw();
    atexit(term_restore);
    if (tty) ui_init(c);
    if (tty) mouse_set(c->cfg.mouse);
    printf("kepler-llm chat (%s, ctx %d, mode %s). /help for commands, /exit to quit.\n",
           rt_gpu_active(c->rt) ? "gpu" : "cpu", rt_n_ctx(c->rt), mode_name(c->mode));
    for (;;) {
        printf("\n");
        char *line = read_message(mode_prompt(c->mode), tty);
        if (!line) {
            if (g_intr) { g_intr = 0; printf("\n"); continue; }
            break;
        }
        if (!line[0]) { free(line); continue; }
        if (line[0] == '/') { int ex = handle_cmd(c, line); free(line); if (ex) break; continue; }

        g_intr = 0;
        run_turn(c, line);
        g_intr = 0;
        free(line);
    }
    term_restore();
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

    ChatConfig base;
    chatc_defaults(&base);
    snprintf(base.model, sizeof base.model, "%s", kc.model);
    base.ctx = kc.ctx;
    base.temp = kc.temp;
    base.top_k = kc.top_k;
    base.top_p = kc.top_p;
    base.min_p = kc.min_p;
    base.repeat_penalty = kc.repeat_penalty;
    base.repeat_last = kc.repeat_last;
    base.n_predict = kc.n_predict;
    ChatConfig cfg;
    chatc_load_from(&cfg, &base);

    const char *model = getenv("KLLM_MODEL");
    if (!model && cfg.model[0]) model = cfg.model;
    if (!model && kc.model[0]) model = kc.model;
    const char *prompt = NULL, *sys = NULL;
    int repl_forced = 0, ctx = kc.ctx, settings_only = 0;

    Chat c; memset(&c, 0, sizeof c);
    setvbuf(stdin, NULL, _IONBF, 0);   // exec must not lose buffered input
    sp_defaults(&c.sp);
    c.mode = MODE_CHAT;
    c.max_steps = 8;
    c.cmode = CHAT_MODE_QWEN;
    c.cfg = cfg;
    c.sp.temp = kc.temp;
    c.sp.top_k = kc.top_k;
    c.sp.top_p = kc.top_p;
    c.sp.min_p = kc.min_p;
    c.sp.repeat_penalty = kc.repeat_penalty;
    c.sp.repeat_last = kc.repeat_last;
    c.sp.seed = kc.seed;
    c.npred = kc.n_predict;
    c.stats_on = 1;

    // chat.conf sits between kepler.conf and the command line.
    c.sp.temp = cfg.temp;
    c.sp.top_k = cfg.top_k;
    c.sp.top_p = cfg.top_p;
    c.sp.min_p = cfg.min_p;
    c.sp.repeat_penalty = cfg.repeat_penalty;
    c.sp.repeat_last = cfg.repeat_last;
    if (cfg.seed_set) c.sp.seed = cfg.seed;
    c.npred = cfg.n_predict;
    c.think = cfg.think;
    c.greedy = cfg.greedy;
    if (c.greedy) c.sp.temp = 0.0f;
    c.stats_on = cfg.stats;
    c.allow_tools = cfg.allow_tools;
    c.max_steps = cfg.max_steps;
    if (!strcmp(cfg.mode, "agent")) c.mode = MODE_AGENT;
    else if (!strcmp(cfg.mode, "plan")) c.mode = MODE_PLAN;
    if (cfg.ctx > 0) ctx = cfg.ctx;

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
        else if (!strcmp(a, "--mode"))                          {
            if (!strcmp(v, "agent")) c.mode = MODE_AGENT;
            else if (!strcmp(v, "plan")) c.mode = MODE_PLAN;
            else if (!strcmp(v, "chat")) c.mode = MODE_CHAT;
            else { fprintf(stderr, "chat: unknown --mode %s (chat|agent|plan)\n", v); return 1; }
            i++;
        }
        else if (!strcmp(a, "--allow-tools"))                   { c.allow_tools = 1; }
        else if (!strcmp(a, "--max-steps"))                     { c.max_steps = atoi(v); if (c.max_steps < 1) c.max_steps = 8; i++; }
        else if (!strcmp(a, "--repl"))                          { repl_forced = 1; }
        else if (!strcmp(a, "--settings"))                      { settings_only = 1; }
        else if (!strcmp(a, "--no-stats"))                      { c.stats_on = 0; }
        else if (!strcmp(a, "--config") && i + 1 < argc)        { i++; }
        else if (!strcmp(a, "-h") || !strcmp(a, "--help"))      { usage(argv[0]); return 0; }
        else { fprintf(stderr, "unknown argument: %s\n", a); usage(argv[0]); return 1; }
    }

    // Reflect command-line overrides in the settings struct, so the panel
    // shows what this session actually uses.
    cfg_from_chat(&c);

    if (settings_only) {
        ChatConfig g;
        chatc_load_from(&g, &base);
        char path[1024] = "";
        chatc_user_path(path, sizeof path);
        if (!term_raw()) {
            chatc_print(stdout, &g);
            printf("[config: %s]\n", path);
            return 0;
        }
        printf("kepler-llm settings\n");
        int saved = 0;
        int changed = settings_panel(&g, &saved);
        if (changed && !saved) saved = chatc_save(&g) == 0;
        term_restore();
        printf("[settings %s%s; %s]\n", changed ? "updated" : "unchanged",
               saved ? ", saved" : "", path);
        return 0;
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
    agent_tools_set_interrupt(&g_intr);
    c.model = strdup(model);
    c.ctx = ctx;
    c.sys = sys ? strdup(sys) : NULL;
    rt_seed(c.rt, c.sp.seed);

    // Detect the model's own dialect once, exactly like serve does.
    c.cmode = CHAT_MODE_GENERIC;
    {
        ChatMsg probe[1] = { { "user", "hi" } };
        char pb[4096];
        if (rt_chat_prompt(c.rt, probe, 1, pb, sizeof pb, 0) > 0)
            c.cmode = chat_detect_mode(pb);
    }
    mode_bind(&c);

    if (c.raw && c.think) {
        fprintf(stderr, "chat: --think is ignored with --raw (no template to open it)\n");
        c.think = 0;
    }
    if (c.raw && c.mode != MODE_CHAT) {
        fprintf(stderr, "chat: --raw ignores the chat template; tools are unavailable in this turn\n");
        c.mode = MODE_CHAT;
        mode_bind(&c);
    }

    int interactive = repl_forced || (!prompt && isatty(fileno(stdin)));
    int exit_code = 0;

    if (!interactive && c.mode != MODE_CHAT) {
        fprintf(stderr, "chat: --mode %s needs the interactive REPL; this is one chat turn\n",
                mode_name(c.mode));
        c.mode = MODE_CHAT;
        mode_bind(&c);
    }

    if (!interactive) {
        char *text = prompt ? strdup(prompt) : read_all_stdin();
        if (!text) return 1;
        char *pre = make_turn_prompt(&c, text, 1);
        if (!pre) { fprintf(stderr, "prompt too long\n"); return 1; }
        int pt = 0, gt = 0; double pms = 0, gms = 0, ttfb = -1;
        char *asst = NULL;
        size_t shown = 0;
        if (generate(&c, pre, 1, 1, 0, &asst, &shown,
                     &pt, &pms, &gt, &gms, &ttfb)) {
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
