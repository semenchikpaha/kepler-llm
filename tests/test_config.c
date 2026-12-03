// test_config.c — parser + planner smoke test (no GPU required).
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
static void ok(int cond, const char *what) {
    printf("%-52s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

int main(void) {
    KeplerConfig c;
    kc_defaults(&c);
    ok(c.ctx == 8192 && c.top_k == 20, "defaults: ctx/top_k");
    ok(c.backend[0] && !strcmp(c.backend, "auto"), "defaults: backend=auto");
    ok(c.flash == 1 && !strcmp(c.kv_k, "q8_0") && !strcmp(c.kv_v, "q8_0"),
       "defaults: flash on, kv q8_0");

    ok(kc_set(&c, "model.ctx", "auto") == 0 && c.ctx == 0, "set model.ctx=auto");
    ok(kc_set(&c, "model.ctx", "4096") == 0 && c.ctx == 4096, "set model.ctx");
    ok(kc_set(&c, "sampling.temperature", "0.25") == 0 && c.temp > 0.24f, "set sampling.temperature");
    ok(kc_set(&c, "runtime.reserve_mb", "512") == 0 && c.reserve_mb == 512, "set runtime.reserve_mb");
    ok(kc_set(&c, "model.flash", "off") == 0 && c.flash == 0, "set model.flash=off");
    ok(kc_set(&c, "nonsense.key", "1") == -1, "unknown key rejected");

    const char *tmp = "/tmp/kepler_test.conf";
    ok(kc_save(&c, tmp) == 0, "save config");
    KeplerConfig d;
    kc_defaults(&d);
    ok(kc_load(&d, tmp) == 0, "load config");
    ok(d.ctx == 4096 && d.reserve_mb == 512 && d.flash == 0, "round-trip values");
    ok(d.temp > 0.24f && d.temp < 0.26f, "round-trip float");

    FILE *f = fopen(tmp, "w");
    fputs("# comment\n[model]\nctx = 777\nbackend = cpu\n", f);
    fclose(f);
    KeplerConfig e;
    kc_defaults(&e);
    ok(kc_load(&e, tmp) == 0 && e.ctx == 777 && !strcmp(e.backend, "cpu"), "parse section file");
    ok(kc_backend_cpu(&e) != NULL, "cpu backend detected");

    const char *model = getenv("KLLM_MODEL");
    if (!model) model = "/home/semen4ik/models/Qwen3.5-0.8B-MTP-Q4_K_M.gguf";
    KcPlan pl;
    if (kc_plan(model, &d, &pl) == 0) {
        printf("\nplan: %d layers (%d attn + %d recr), hidden %d, vocab %d\n",
               pl.n_layer, pl.n_layer_full, pl.n_layer_recr, pl.n_embd, pl.n_vocab);
        printf("      weights %llu MB, kv %llu MB, state %llu MB, scratch %llu MB\n",
               pl.weight_bytes >> 20, pl.kv_bytes >> 20, pl.state_bytes >> 20,
               pl.compute_bytes >> 20);
        ok(pl.n_layer > 0 && pl.n_embd > 0, "plan: hparams");
        ok(pl.weight_bytes > 0 && pl.weight_bytes <= pl.file_bytes, "plan: weights <= file");
        ok(pl.kv_bytes > 0 && pl.n_layer_full > 0, "plan: kv cache for attention layers");
        ok(pl.gpu_bytes > pl.weight_bytes, "plan: total includes kv+scratch");
    } else {
        printf("plan: model not readable (%s), skipped\n", model);
    }

    printf("\n%s\n", fails ? "FAILURES" : "all OK");
    return fails ? 1 : 0;
}
