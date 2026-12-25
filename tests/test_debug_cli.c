// test_debug_cli — `kepler models` and `kepler debug paths|config|agents`
// against the built manager binary. No model is loaded; only headers are read.
#include <stdio.h>
#include "kl_platform.h"
#include "test_util.h"
#include <stdlib.h>
#include <string.h>

static int fails;
static void ok(int cond, const char *what) {
    printf("%-62s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

static const char *find_bin(void) {
    const char *bin = getenv("KLLM_DEBUG_BIN");
    if (bin && *bin) return bin;
#if defined(_WIN32)
    static const char *cands[] = {
        "build\\mingw\\kepler.exe", "build\\msvc\\kepler.exe",
        "tools\\kepler.exe", "build\\mingw\\kepler", "build\\msvc\\kepler"
    };
    for (size_t i = 0; i < sizeof cands / sizeof cands[0]; i++)
        if (kl_file_readable(cands[i])) return cands[i];
    return "tools\\kepler.exe";
#else
    return "./tools/kepler";
#endif
}

static char *run(const char *const *argv, const char *const *env_set,
                 int *rc) {
    KlProcessSpec spec = { 0 };
    spec.argv = argv;
    spec.env_set = env_set;
    spec.timeout_ms = 60000;
    spec.discard_stderr = 1;
    spec.max_output = 4 * 1024 * 1024;
    KlProcessResult res = { 0 };
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) {
        *rc = -1;
        return NULL;
    }
    *rc = res.timed_out ? 124 : res.exit_code;
    char *out = strdup(res.out ? res.out : "");
    kl_process_result_free(&res);
    return out;
}

static int write_text(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(text);
    int ok = fwrite(text, 1, n, f) == n;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

static void run0(const char *bin, const char *a, const char *b, const char *c,
                 const char *d, char **out, int *rc) {
    const char *argv[7];
    int n = 0;
    argv[n++] = bin;
    if (a) argv[n++] = a;
    if (b) argv[n++] = b;
    if (c) argv[n++] = c;
    if (d) argv[n++] = d;
    argv[n] = NULL;
    *out = run(argv, NULL, rc);
}

int main(void) {
    const char *bin = find_bin();
    // Isolate the CLI from the developer's ~/models and config: `models`
    // otherwise probes every checkpoint on disk (seconds of I/O) and the
    // test only checks the output shape for an empty model directory.
    char *home = test_mkdtemp("kdbg-home");
    if (home) {
        kl_env_set("HOME", home);
#if defined(_WIN32)
        kl_env_set("APPDATA", home);
        kl_env_set("LOCALAPPDATA", home);
        kl_env_set("USERPROFILE", home);
#else
        kl_env_set("XDG_CONFIG_HOME", NULL);
        kl_env_set("XDG_DATA_HOME", NULL);
        kl_env_set("XDG_CACHE_HOME", NULL);
        kl_env_set("XDG_STATE_HOME", NULL);
#endif
    }
    int rc = 0;
    char *out = NULL;

    run0(bin, "debug", "paths", "--json", NULL, &out, &rc);
    ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"sessions\"") &&
       strstr(out, "\"kepler_config\""), "debug paths --json is one JSON object");
    free(out);

    run0(bin, "debug", "paths", NULL, NULL, &out, &rc);
    ok(rc == 0 && out && strstr(out, "sessions") && !strchr(out, '{'),
       "debug paths prints a plain table without --json");
    free(out);

    run0(bin, "debug", "config", "--json", NULL, &out, &rc);
    ok(rc == 0 && out && strstr(out, "\"values\"") &&
       strstr(out, "[model]") && strstr(out, "\"exists\""),
       "debug config --json carries the effective values");
    free(out);

    run0(bin, "debug", "agents", "--json", NULL, &out, &rc);
    ok(rc == 0 && out && strstr(out, "\"agent\"") && strstr(out, "\"plan\"") &&
       strstr(out, "\"read_only\":false"), "debug agents --json lists the modes");
    free(out);

    // Policy rules from chat.conf are reported by `debug agents`.
    char conf[1024], terr[128] = "";
    if (kl_temp_file_create("kdbg-conf", ".conf", conf, sizeof conf,
                            terr, sizeof terr) != 0) {
        ok(0, "temp chat.conf created");
    } else {
        ok(1, "temp chat.conf created");
        const char *body = "policy write_file /etc/* deny\n"
                           "policy run_command git * allow\n";
        write_text(conf, body);
        char envline[1200];
        snprintf(envline, sizeof envline, "KLLM_CHAT_CONFIG=%s", conf);
        const char *env[] = { envline, NULL };
        const char *argv[] = { bin, "debug", "agents", "--json", NULL };
        out = run(argv, env, &rc);
        ok(rc == 0 && out && strstr(out, "\"policy\":[{") &&
           strstr(out, "\"tool\":\"write_file\"") &&
           strstr(out, "\"effect\":\"deny\""),
           "debug agents --json includes the chat.conf policy rules");
        free(out);
        const char *argv2[] = { bin, "debug", "agents", NULL };
        out = run(argv2, env, &rc);
        ok(rc == 0 && out && strstr(out, "deny  write_file") &&
           strstr(out, "(later rules win)"),
           "debug agents prints the policy table");
        free(out);
        kl_file_remove(conf, NULL, 0);
    }

    run0(bin, "debug", "tuning", "--json", NULL, &out, &rc);
    ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"available\"") &&
       (strstr(out, "\"available\":false") ||
        (strstr(out, "\"profile\":") && strstr(out, "\"kernel_hash\":") &&
         strstr(out, "\"cache_state\":") && strstr(out, "\"builtin_rows\":") &&
         strstr(out, "\"overlay_rows\":") && strstr(out, "\"overlay_files\":") &&
         strstr(out, "\"kernel_candidates\":") &&
         strstr(out, "\"default_kernel\":"))),
       "debug tuning --json explains profile, pack and cache");
    free(out);

    run0(bin, "debug", "tuning", NULL, NULL, &out, &rc);
    ok(rc == 0 && out && (strstr(out, "tuning unavailable") ||
       (strstr(out, "profile") && strstr(out, "autotune"))),
       "debug tuning prints a plain summary");
    free(out);

    // Manifest schema diagnostics: unknown keys are warnings, not load failures.
    char *mdir = test_mkdtemp("kdbg-mf");
    if (mdir) {
        char mf[1200];
        snprintf(mf, sizeof mf, "%s/kepler.json", mdir);
        write_text(mf, "{\"kind\":\"tts\",\"family\":\"vits\",\"rate\":16000,"
                       "\"speaker\":\"xenia\"}");
        const char *argv[] = { bin, "debug", "providers", "--json", NULL };
        out = run(argv, NULL, &rc);
        ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"providers\":[") &&
           strstr(out, "\"id\":\"cpu\"") && strstr(out, "\"id\":\"native_ptx\"") &&
           strstr(out, "\"status\":\"implemented\"") &&
           strstr(out, "\"kernel_candidates\":") &&
           !strstr(out, "\"id\":\"rocm-hip\""),
           "debug providers --json lists implemented backends only");
        free(out);

        run0(bin, "debug", "providers", NULL, NULL, &out, &rc);
        ok(rc == 0 && out && strstr(out, "providers:") &&
           strstr(out, "native_ptx") && strstr(out, "kernel candidates:"),
           "debug providers prints a plain summary");
        free(out);

        {
            const char *argv_r[] = { bin, "debug", "resolve", "gemv", "Q6_K",
                                     "30", "4", "4", "--json", NULL };
            out = run(argv_r, NULL, &rc);
            ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"ok\":true") &&
               strstr(out, "\"kernel\":\"ptx-gemv\"") &&
               strstr(out, "\"provider\":\"native_ptx\""),
               "debug resolve --json binds op/fmt/sm/R/W to a trusted kernel");
            free(out);
        }
        {
            const char *argv_bad[] = { bin, "debug", "resolve", "gemv", "Q6_K",
                                       "30", "99", "4", NULL };
            out = run(argv_bad, NULL, &rc);
            ok(rc != 0 && out && strstr(out, "does not support"),
               "debug resolve rejects an unsupported binding");
            free(out);
        }
        {
            const char *argv_m[] = { bin, "debug", "manifest", mdir, "--json",
                                     NULL };
            out = run(argv_m, NULL, &rc);
            ok(rc == 0 && out && out[0] == '{' &&
               strstr(out, "\"loaded\":true") && strstr(out, "\"kind\":\"tts\"") &&
               strstr(out, "\"known\":true") && strstr(out, "\"errors\":0") &&
               strstr(out, "\"warnings\":0") && strstr(out, "\"diagnostics\":[]"),
               "debug manifest --json validates a clean kepler.json");
            free(out);
        }

        write_text(mf, "{\"kind\":\"tts\",\"raet\":1}");
        {
            const char *argv_m[] = { bin, "debug", "manifest", mdir, NULL };
            out = run(argv_m, NULL, &rc);
            ok(rc == 0 && out && strstr(out, "manifest: ok") &&
               strstr(out, "unknown key") && strstr(out, "raet"),
               "debug manifest prints schema warnings");
            free(out);
        }
        {
            char missing[1400];
            snprintf(missing, sizeof missing, "%s/sub/kepler.json", mdir);
            const char *argv_m[] = { bin, "debug", "manifest", missing,
                                     "--json", NULL };
            out = run(argv_m, NULL, &rc);
            ok(rc != 0 && out && strstr(out, "\"loaded\":false") &&
               strstr(out, "\"missing\":true"),
               "debug manifest reports a missing manifest");
            free(out);
        }
        kl_file_remove(mf, NULL, 0);
        test_rmtree(mdir);
        free(mdir);
    }

    run0(bin, "debug", "formats", "--json", NULL, &out, &rc);
    ok(rc == 0 && out && out[0] == '{' &&
       strstr(out, "\"formats\":") && strstr(out, "\"id\":\"Q4_K\"") &&
       strstr(out, "\"kind\":\"weight\"") &&
       strstr(out, "\"kind\":\"activation\"") &&
       strstr(out, "\"id\":\"q8_K256\"") &&
       strstr(out, "\"kind\":\"kv\"") &&
       strstr(out, "\"id\":\"q6_0\""),
       "debug formats --json lists weight, activation and KV contracts");
    free(out);

    run0(bin, "debug", "formats", NULL, NULL, &out, &rc);
    ok(rc == 0 && out && strstr(out, "weight formats:") &&
       strstr(out, "activation formats:") && strstr(out, "kv formats:") &&
       strstr(out, "Q4_K") && strstr(out, "q8_K256") && strstr(out, "q6_0"),
       "debug formats prints a plain table");
    free(out);

    run0(bin, "debug", "ops", "--json", NULL, &out, &rc);
    ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"ops\":[") &&
       strstr(out, "\"id\":\"gemv\"") && strstr(out, "\"family\":\"llm\"") &&
       strstr(out, "\"gpu_pack\":\"gemv\"") &&
       strstr(out, "\"formats\":[\"Q4_0\"") &&
       strstr(out, "\"onnx\":{") && strstr(out, "\"gpu_ops\":["),
       "debug ops --json lists operation contracts and ONNX coverage");
    free(out);

    run0(bin, "debug", "ops", NULL, NULL, &out, &rc);
    ok(rc == 0 && out && strstr(out, "llm ops:") && strstr(out, "attn ops:") &&
       strstr(out, "gdn ops:") && strstr(out, "onnx ops:") &&
       strstr(out, "onnx executor:") && strstr(out, "gemv"),
       "debug ops prints operation families and executor coverage");
    free(out);

    run0(bin, "debug", "nonsense", NULL, NULL, &out, &rc);
    ok(rc != 0, "debug rejects an unknown subcommand");
    free(out);

    run0(bin, "models", "--json", NULL, NULL, &out, &rc);
    // Per-model entries carry "vision"; an empty model dir only has the array.
    ok(rc == 0 && out && strstr(out, "\"models\":[") &&
       (strstr(out, "\"models\":[]") || strstr(out, "\"vision\":")),
       "models --json returns the model array with vision info");
    free(out);

    run0(bin, "models", NULL, NULL, NULL, &out, &rc);
    ok(rc == 0 && out && ((strstr(out, "NAME") && strstr(out, "VISION")) ||
                          strstr(out, "no *.gguf")),
       "models prints a table with a VISION column (or an empty-dir note)");
    free(out);

    if (home) {
        test_rmtree(home);
        free(home);
    }
    printf("\ntest_debug_cli: passed (%d failures)\n", fails);
    return fails ? 1 : 0;
}
