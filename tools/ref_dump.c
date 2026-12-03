// ref_dump.c — reference tokenizer + logits via libllama, for numerically
// validating the kepler-llm engine. Writes a plain text file:
//   TOK <id> ...
//   LOGITS <n>
//   <i> <value>          (i = vocab index, value = logit)
//   TOP <id> <value> ... (sorted desc, 16 entries)
#include "llama.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: %s <model.gguf> <prompt> <out.txt> [n_logits]\n", argv[0]);
        return 2;
    }
    const char *mpath = argv[1];
    const char *prompt = argv[2];
    const char *outp = argv[3];
    int nout = argc > 4 ? atoi(argv[4]) : 0;

    llama_backend_init();
    struct llama_model_params mp = llama_model_default_params();
    mp.n_gpu_layers = 0;
    struct llama_model *m = llama_model_load_from_file(mpath, mp);
    if (!m) { fprintf(stderr, "load failed\n"); return 1; }
    struct llama_context_params cp = llama_context_default_params();
    cp.n_ctx = 512;
    cp.n_batch = 512;
    cp.n_ubatch = 512;
    cp.no_perf = true;
    struct llama_context *ctx = llama_init_from_model(m, cp);
    if (!ctx) { fprintf(stderr, "ctx failed\n"); return 1; }

    const struct llama_vocab *vocab = llama_model_get_vocab(m);
    int n = -llama_tokenize(vocab, prompt, (int)strlen(prompt), NULL, 0, false, true);
    llama_token *toks = malloc(sizeof(llama_token) * n);
    if (llama_tokenize(vocab, prompt, (int)strlen(prompt), toks, n, false, true) < 0) {
        fprintf(stderr, "tokenize failed\n"); return 1;
    }

    // decode in one batch so attention sees the whole prompt
    llama_batch batch = llama_batch_init(n, 0, 1);
    for (int i = 0; i < n; i++) {
        batch.token[i] = toks[i];
        batch.pos[i] = i;
        batch.n_seq_id[i] = 1;
        batch.seq_id[i][0] = 0;
        batch.logits[i] = (i == n - 1);
    }
    batch.n_tokens = n;
    if (llama_decode(ctx, batch)) { fprintf(stderr, "decode failed\n"); return 1; }

    const float *logits = llama_get_logits_ith(ctx, n - 1);
    int nv = llama_vocab_n_tokens(vocab);
    // keep the prompt logits: greedy generation below moves `logits`
    float *plogits = malloc(sizeof(float) * nv);
    memcpy(plogits, logits, sizeof(float) * nv);

    int n_gen = argc > 5 ? atoi(argv[5]) : 0;
    int *gen = n_gen > 0 ? malloc(sizeof(int) * n_gen) : NULL;
    int cur_pos = n;
    for (int g = 0; g < n_gen; g++) {
        int bi = 0; float bv = -INFINITY;
        for (int i = 0; i < nv; i++) if (logits[i] > bv) { bv = logits[i]; bi = i; }
        gen[g] = bi;
        llama_batch b2 = llama_batch_init(1, 0, 1);
        b2.token[0] = bi; b2.pos[0] = cur_pos++; b2.n_seq_id[0] = 1;
        b2.seq_id[0][0] = 0; b2.logits[0] = 1; b2.n_tokens = 1;
        if (llama_decode(ctx, b2)) { fprintf(stderr, "gen decode failed\n"); break; }
        logits = llama_get_logits_ith(ctx, 0);
        llama_batch_free(b2);
    }

    FILE *f = fopen(outp, "w");
    if (!f) { perror(outp); return 1; }
    fprintf(f, "TOK");
    for (int i = 0; i < n; i++) fprintf(f, " %d", toks[i]);
    fprintf(f, "\n");

    if (nout <= 0 || nout > nv) nout = nv;
    fprintf(f, "LOGITS %d\n", nout);
    for (int i = 0; i < nout; i++) fprintf(f, "%d %.9g\n", i, plogits[i]);

    // top-16
    int idx[16]; float val[16];
    for (int k = 0; k < 16; k++) { idx[k] = -1; val[k] = -INFINITY; }
    for (int i = 0; i < nv; i++) {
        for (int k = 0; k < 16; k++) {
            if (plogits[i] > val[k]) {
                for (int j = 15; j > k; j--) { val[j] = val[j-1]; idx[j] = idx[j-1]; }
                val[k] = plogits[i]; idx[k] = i;
                break;
            }
        }
    }
    fprintf(f, "TOP");
    for (int k = 0; k < 16; k++) fprintf(f, " %d %.9g", idx[k], val[k]);
    fprintf(f, "\n");
    if (n_gen > 0) {
        fprintf(f, "GEN");
        for (int g = 0; g < n_gen; g++) fprintf(f, " %d", gen[g]);
        fprintf(f, "\n");
        free(gen);
    }
    fclose(f);
    free(plogits);
    fprintf(stderr, "tokens=%d out=%s\n", n, outp);
    llama_batch_free(batch);
    free(toks);
    llama_free(ctx);
    llama_model_free(m);
    llama_backend_free();
    return 0;
}
