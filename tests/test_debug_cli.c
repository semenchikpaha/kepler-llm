#if defined(_WIN32)
// POSIX-only integration harness (fork/exec/shell/sockets); the
// Windows port tracks this test under docs/open-issues.md.
#include <stdio.h>
int main(void) {
    printf("SKIP test_debug_cli: POSIX integration harness\n");
    return 0;
}
#else
// test_debug_cli — `kepler models` and `kepler debug paths|config|agents`
// against the built manager binary. No model is loaded; only headers are read.
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include "kl_platform.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

static int fails;
static void ok(int cond, const char *what) {
    printf("%-62s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic ignored "-Wunused-result"
#endif
static char *run(const char *cmd, int *rc) {
    char tmp[] = "/tmp/kdbg-XXXXXX";
    int fd = mkstemp(tmp);
    if (fd < 0) return NULL;
    close(fd);
    char full[1200];
    snprintf(full, sizeof full, "%s >%s 2>/dev/null", cmd, tmp);
    int r = system(full);
    *rc = WIFEXITED(r) ? WEXITSTATUS(r) : -1;
    FILE *f = fopen(tmp, "r");
    char *buf = NULL;
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        buf = malloc((size_t)n + 1);
        if (buf && n > 0) fread(buf, 1, (size_t)n, f);
        if (buf) buf[n > 0 ? n : 0] = 0;
        fclose(f);
    }
    unlink(tmp);
    return buf;
}

int main(void) {
    const char *bin = getenv("KLLM_DEBUG_BIN");
    if (!bin) bin = "./tools/kepler";
    // Isolate the CLI from the developer's ~/models and config: `models`
    // otherwise probes every checkpoint on disk (seconds of I/O) and the
    // test only checks the output shape for an empty model directory.
    char home[] = "/tmp/kdbg-home-XXXXXX";
    if (mkdtemp(home)) {
        kl_env_set("HOME", home);
        kl_env_set("XDG_CONFIG_HOME", NULL);
        kl_env_set("XDG_DATA_HOME", NULL);
        kl_env_set("XDG_CACHE_HOME", NULL);
        kl_env_set("XDG_STATE_HOME", NULL);
    }
    char cmd[1024];
    int rc = 0;

    snprintf(cmd, sizeof cmd, "%s debug paths --json", bin);
    char *out = run(cmd, &rc);
    ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"sessions\"") &&
       strstr(out, "\"kepler_config\""), "debug paths --json is one JSON object");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug paths", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "sessions") && !strchr(out, '{'),
       "debug paths prints a plain table without --json");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug config --json", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "\"values\"") &&
       strstr(out, "[model]") && strstr(out, "\"exists\""),
       "debug config --json carries the effective values");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug agents --json", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "\"agent\"") && strstr(out, "\"plan\"") &&
       strstr(out, "\"read_only\":false"), "debug agents --json lists the modes");
    free(out);

    // Policy rules from chat.conf are reported by `debug agents`.
    char conf[] = "/tmp/kdbg-conf-XXXXXX";
    int cfd = mkstemp(conf);
    ok(cfd >= 0, "temp chat.conf created");
    if (cfd >= 0) {
        const char *body = "policy write_file /etc/* deny\n"
                           "policy run_command git * allow\n";
        write(cfd, body, strlen(body));
        close(cfd);
        snprintf(cmd, sizeof cmd,
                 "KLLM_CHAT_CONFIG=%s %s debug agents --json", conf, bin);
        out = run(cmd, &rc);
        ok(rc == 0 && out && strstr(out, "\"policy\":[{") &&
           strstr(out, "\"tool\":\"write_file\"") &&
           strstr(out, "\"effect\":\"deny\""),
           "debug agents --json includes the chat.conf policy rules");
        free(out);
        snprintf(cmd, sizeof cmd, "KLLM_CHAT_CONFIG=%s %s debug agents", conf, bin);
        out = run(cmd, &rc);
        ok(rc == 0 && out && strstr(out, "deny  write_file") &&
           strstr(out, "(later rules win)"),
           "debug agents prints the policy table");
        free(out);
        unlink(conf);
    }

    snprintf(cmd, sizeof cmd, "%s debug tuning --json", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"available\"") &&
       (strstr(out, "\"available\":false") ||
        (strstr(out, "\"profile\":") && strstr(out, "\"kernel_hash\":") &&
         strstr(out, "\"cache_state\":") && strstr(out, "\"builtin_rows\":") &&
         strstr(out, "\"overlay_rows\":") && strstr(out, "\"overlay_files\":") &&
         strstr(out, "\"kernel_candidates\":") &&
         strstr(out, "\"default_kernel\":"))),
       "debug tuning --json explains profile, pack and cache");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug tuning", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && (strstr(out, "tuning unavailable") ||
       (strstr(out, "profile") && strstr(out, "autotune"))),
       "debug tuning prints a plain summary");
    free(out);

    // Manifest schema diagnostics: unknown keys are warnings, not load failures.
    char mdir[] = "/tmp/kdbg-mf-XXXXXX";
    if (mkdtemp(mdir)) {
        char mf[512];
        snprintf(mf, sizeof mf, "%s/kepler.json", mdir);
        FILE *f = fopen(mf, "w");
        if (f) {
            fputs("{\"kind\":\"tts\",\"family\":\"vits\",\"rate\":16000,"
                  "\"speaker\":\"xenia\"}", f);
            fclose(f);
        }
        snprintf(cmd, sizeof cmd, "%s debug providers --json", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"providers\":[") &&
       strstr(out, "\"id\":\"cpu\"") && strstr(out, "\"id\":\"native_ptx\"") &&
       strstr(out, "\"status\":\"implemented\"") &&
       strstr(out, "\"kernel_candidates\":") &&
       !strstr(out, "\"id\":\"rocm-hip\""),
       "debug providers --json lists implemented backends only");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug providers", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "providers:") &&
       strstr(out, "native_ptx") && strstr(out, "kernel candidates:"),
       "debug providers prints a plain summary");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug resolve gemv Q6_K 30 4 4 --json", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"ok\":true") &&
       strstr(out, "\"kernel\":\"ptx-gemv\"") &&
       strstr(out, "\"provider\":\"native_ptx\""),
       "debug resolve --json binds op/fmt/sm/R/W to a trusted kernel");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug resolve gemv Q6_K 30 99 4", bin);
    out = run(cmd, &rc);
    ok(rc != 0 && out && strstr(out, "does not support"),
       "debug resolve rejects an unsupported binding");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug manifest %s --json", bin, mdir);
        out = run(cmd, &rc);
        ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"loaded\":true") &&
           strstr(out, "\"kind\":\"tts\"") && strstr(out, "\"known\":true") &&
           strstr(out, "\"errors\":0") && strstr(out, "\"warnings\":0") &&
           strstr(out, "\"diagnostics\":[]"),
           "debug manifest --json validates a clean kepler.json");
        free(out);

        FILE *f2 = fopen(mf, "w");
        if (f2) {
            fputs("{\"kind\":\"tts\",\"raet\":1}", f2);
            fclose(f2);
        }
        snprintf(cmd, sizeof cmd, "%s debug manifest %s", bin, mdir);
        out = run(cmd, &rc);
        ok(rc == 0 && out && strstr(out, "manifest: ok") &&
           strstr(out, "unknown key") && strstr(out, "raet"),
           "debug manifest prints schema warnings");
        free(out);

        snprintf(cmd, sizeof cmd, "%s debug manifest %s/sub/kepler.json --json",
                 bin, mdir);
        out = run(cmd, &rc);
        ok(rc != 0 && out && strstr(out, "\"loaded\":false") &&
           strstr(out, "\"missing\":true"),
           "debug manifest reports a missing manifest");
        free(out);
        unlink(mf);
        rmdir(mdir);
    }

    snprintf(cmd, sizeof cmd, "%s debug formats --json", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && out[0] == '{' &&
       strstr(out, "\"formats\":") && strstr(out, "\"id\":\"Q4_K\"") &&
       strstr(out, "\"kind\":\"weight\"") &&
       strstr(out, "\"kind\":\"activation\"") &&
       strstr(out, "\"id\":\"q8_K256\"") &&
       strstr(out, "\"kind\":\"kv\"") &&
       strstr(out, "\"id\":\"q6_0\""),
       "debug formats --json lists weight, activation and KV contracts");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug formats", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "weight formats:") &&
       strstr(out, "activation formats:") && strstr(out, "kv formats:") &&
       strstr(out, "Q4_K") && strstr(out, "q8_K256") && strstr(out, "q6_0"),
       "debug formats prints a plain table");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug ops --json", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && out[0] == '{' && strstr(out, "\"ops\":[") &&
       strstr(out, "\"id\":\"gemv\"") && strstr(out, "\"family\":\"llm\"") &&
       strstr(out, "\"gpu_pack\":\"gemv\"") &&
       strstr(out, "\"formats\":[\"Q4_0\"") &&
       strstr(out, "\"onnx\":{") && strstr(out, "\"gpu_ops\":["),
       "debug ops --json lists operation contracts and ONNX coverage");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug ops", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && strstr(out, "llm ops:") && strstr(out, "attn ops:") &&
       strstr(out, "gdn ops:") && strstr(out, "onnx ops:") &&
       strstr(out, "onnx executor:") && strstr(out, "gemv"),
       "debug ops prints operation families and executor coverage");
    free(out);

    snprintf(cmd, sizeof cmd, "%s debug nonsense", bin);
    out = run(cmd, &rc);
    ok(rc != 0, "debug rejects an unknown subcommand");
    free(out);

    snprintf(cmd, sizeof cmd, "%s models --json", bin);
    out = run(cmd, &rc);
    // Per-model entries carry "vision"; an empty model dir only has the array.
    ok(rc == 0 && out && strstr(out, "\"models\":[") &&
       (strstr(out, "\"models\":[]") || strstr(out, "\"vision\":")),
       "models --json returns the model array with vision info");
    free(out);

    snprintf(cmd, sizeof cmd, "%s models", bin);
    out = run(cmd, &rc);
    ok(rc == 0 && out && ((strstr(out, "NAME") && strstr(out, "VISION")) ||
                          strstr(out, "no *.gguf")),
       "models prints a table with a VISION column (or an empty-dir note)");
    free(out);

    char rmcmd[256];
    snprintf(rmcmd, sizeof rmcmd, "rm -rf '%s'", home);
    if (system(rmcmd)) { /* best effort */ }
    printf("\ntest_debug_cli: passed (%d failures)\n", fails);
    return fails ? 1 : 0;
}
#endif
