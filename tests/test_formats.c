// test_formats — weight/activation/KV format contracts stay complete and
// agree with the existing qfmt/kv_fmt facts.
#include "format_contracts.h"

#include <stdio.h>
#include <string.h>

static int fails;
static void check(int ok, const char *what) {
    printf("%-64s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) fails++;
}

int main(void) {
    int n = kllm_format_count();
    check(n == 13, "table has 6 weight + 3 activation + 4 KV formats");
    check(kllm_format_at(-1) == NULL && kllm_format_at(n) == NULL,
          "bounds are enforced");

    int dup = 0;
    for (int i = 0; i < n; i++) {
        const KllmFormatInfo *f = kllm_format_at(i);
        check(f && f->id && *f->id && f->note && *f->note,
              "id and note are set");
        check(f && f->kind >= KLLM_FMT_WEIGHT && f->kind < KLLM_FMT_KIND_N,
              "kind is valid");
        check(f && f->block_vals > 0 && f->block_bytes > 0 &&
              f->internal_block_vals > 0 && f->internal_block_bytes > 0,
              "block geometry is positive");
        check(f && f->scale_bytes >= 0 &&
              f->scale_bytes <= f->internal_block_bytes,
              "scale bytes fit in the internal block");
        for (int j = 0; j < i; j++) {
            const KllmFormatInfo *g = kllm_format_at(j);
            if (g && f && g->kind == f->kind && !strcmp(g->id, f->id))
                dup++;
        }
    }
    check(!dup, "no duplicate kind/id pair");

    // Every qfmt_t has a weight descriptor and its GGUF block facts match.
    for (int f = 0; f < QF_NFMT; f++) {
        const KllmFormatInfo *w = kllm_format_for_weight((qfmt_t)f);
        check(w && w->kind == KLLM_FMT_WEIGHT && w->code == f &&
              !strcmp(w->id, qf_name((qfmt_t)f)),
              "weight descriptor matches qf_name");
        check(w && w->ggml_type >= 0 &&
              (int)qf_ggml_block_vals(w->ggml_type) == w->block_vals &&
              (int)qf_ggml_block_bytes(w->ggml_type) == w->block_bytes,
              "weight descriptor matches GGUF block geometry");
        check(w && kllm_format_find(KLLM_FMT_WEIGHT, w->id) == w,
              "weight lookup by id finds the descriptor");
    }
    check(kllm_format_for_weight(QF_NFMT) == NULL,
          "unknown weight code is NULL");

    check(kllm_format_for_ggml(GG_Q4_0) == kllm_format_for_weight(QF_Q4) &&
          kllm_format_for_ggml(GG_Q4_1) == kllm_format_for_weight(QF_Q4K) &&
          kllm_format_for_ggml(GG_Q4_K) == kllm_format_for_weight(QF_Q4K) &&
          kllm_format_for_ggml(GG_Q5_K) == kllm_format_for_weight(QF_Q5K) &&
          kllm_format_for_ggml(GG_Q6_K) == kllm_format_for_weight(QF_Q6K) &&
          kllm_format_for_ggml(GG_Q8_0) == kllm_format_for_weight(QF_Q8) &&
          kllm_format_for_ggml(GG_F16) == kllm_format_for_weight(QF_F32) &&
          kllm_format_for_ggml(GG_BF16) == kllm_format_for_weight(QF_F32),
          "GGUF type aliases map to the right weight contract");
    check(kllm_format_for_ggml(999) == NULL, "unknown GGUF type is NULL");

    check((kllm_format_for_weight(QF_Q4K)->flags & KLLM_FMT_F_HAS_MIN) &&
          (kllm_format_for_weight(QF_Q5K)->flags & KLLM_FMT_F_HAS_MIN) &&
          !(kllm_format_for_weight(QF_Q6K)->flags & KLLM_FMT_F_HAS_MIN),
          "min-scale flag matches the K-quant layouts");
    check((kllm_format_for_weight(QF_Q6K)->flags & KLLM_FMT_F_GPU_KERNEL) &&
          !(kllm_format_for_weight(QF_F32)->flags & KLLM_FMT_F_GPU_KERNEL),
          "GPU kernel flag distinguishes quantised matrices from host f32");

    // Activation contracts.
    check(kllm_format_for_act(KLLM_ACT_F32) &&
          !strcmp(kllm_format_for_act(KLLM_ACT_F32)->id, "f32") &&
          kllm_format_for_act(KLLM_ACT_Q8_32) &&
          !strcmp(kllm_format_for_act(KLLM_ACT_Q8_32)->id, "q8_32") &&
          kllm_format_for_act(KLLM_ACT_Q8_K256) &&
          !strcmp(kllm_format_for_act(KLLM_ACT_Q8_K256)->id, "q8_K256"),
          "activation codes have descriptors");
    check(kllm_format_for_act(KLLM_ACT_Q8_K256)->block_vals == 256 &&
          kllm_format_for_act(KLLM_ACT_Q8_32)->block_vals == 32 &&
          kllm_format_for_act(KLLM_ACT_N) == NULL,
          "activation block sizes and unknown code");

    // KV contracts match kv_code() and the packed head_dim restriction.
    check(kllm_format_for_kv(KV_F16) &&
          !strcmp(kllm_format_for_kv(KV_F16)->id, "f16") &&
          kllm_format_for_kv(KV_Q8) &&
          !strcmp(kllm_format_for_kv(KV_Q8)->id, "q8") &&
          kllm_format_for_kv(KV_Q4) &&
          !strcmp(kllm_format_for_kv(KV_Q4)->id, "q4_0") &&
          kllm_format_for_kv(KV_Q6) &&
          !strcmp(kllm_format_for_kv(KV_Q6)->id, "q6_0"),
          "KV codes have descriptors with config ids");
    check(kv_code("f16") == KV_F16 && kv_code("q4_0") == KV_Q4 &&
          kv_code("q6_0") == KV_Q6 && kv_code("q8_0") == KV_Q8,
          "kv_code agrees with KV contract ids");
    // Paged KV rows share one size helper between the model and CPU reference.
    check(kv_paged_row_bytes(KV_PAGED_F32, 2, 8) == 2 * 8 * 4 &&
          kv_paged_row_bytes(KV_PAGED_Q8, 2, 8) == 2 * 4 + 2 * 8 &&
          kv_paged_row_bytes(KV_PAGED_Q8, 1, 2) == 8 &&
          kv_paged_row_bytes(KV_PAGED_Q8, 0, 8) == 0 &&
          kv_paged_row_bytes(KV_PAGED_F32, 1, 0) == 0 &&
          kv_paged_row_bytes(99, 2, 8) == 0 &&
          kv_paged_row_bytes(KV_PAGED_Q8, (size_t)-1, 8) == 0,
          "paged KV row bytes match layout, padding and rejection rules");
    check((kllm_format_for_kv(KV_Q4)->flags & KLLM_FMT_F_BLOCKED) &&
          (kllm_format_for_kv(KV_Q6)->flags & KLLM_FMT_F_BLOCKED) &&
          !(kllm_format_for_kv(KV_F16)->flags & KLLM_FMT_F_BLOCKED),
          "packed KV formats are marked as head_dim-blocked");
    check(kllm_format_for_kv(99) == NULL, "unknown KV code is NULL");

    check(kllm_format_find(KLLM_FMT_WEIGHT, "Q4_K") &&
          kllm_format_find(KLLM_FMT_KV, "q8") &&
          kllm_format_find(KLLM_FMT_ACT, "q8_K256") &&
          kllm_format_find(KLLM_FMT_WEIGHT, "q8") == NULL &&
          kllm_format_find(KLLM_FMT_KV, "Q4_K") == NULL &&
          kllm_format_find(KLLM_FMT_WEIGHT, NULL) == NULL,
          "lookup is kind-specific and rejects NULL/unknown ids");

    printf(fails ? "test_formats: %d failure(s)\n"
                 : "test_formats: all checks passed\n", fails);
    return fails ? 1 : 0;
}
