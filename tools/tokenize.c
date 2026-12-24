// tokenize.c — tokenizer smoke test and oracle comparison helper.
//
//   tokenize model.gguf "text"        # ids + pieces
//   tokenize model.gguf --ids "text"  # ids only, one per line
//   tokenize model.gguf --file f      # encode each line of f, print ids
#include "gguf.h"
#include "kl_platform.h"
#include "tokenizer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void encode_print(Tokenizer *t, const char *text, int ids_only) {
    int cap = (int)strlen(text) * 4 + 16;
    int *ids = malloc((size_t)cap * sizeof *ids);
    int n = tok_encode(t, text, ids, cap, 1);
    if (n < 0) { printf("ERROR encode\n"); free(ids); return; }
    if (ids_only) {
        for (int i = 0; i < n; i++) printf("%d\n", ids[i]);
    } else {
        printf("%d ids:", n);
        char buf[512];
        for (int i = 0; i < n; i++) {
            tok_piece(t, ids[i], buf, sizeof buf);
            printf(" %d->'%s'", ids[i], buf);
        }
        printf("\n");
    }
    free(ids);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: %s model.gguf [--ids] TEXT | --file F\n", argv[0]); return 2; }
    GgufFile g;
    if (gguf_open(&g, argv[1])) return 1;
    Tokenizer *t = tok_load(&g);
    if (!t) { fprintf(stderr, "tokenizer load failed\n"); return 1; }
    int ids_only = 0, argi = 2;
    if (!strcmp(argv[2], "--ids")) { ids_only = 1; argi = 3; }
    if (argi < argc && !strcmp(argv[argi], "--rawfile")) {
        if (argi + 1 >= argc) return 2;
        FILE *fp = fopen(argv[argi + 1], "rb");
        if (!fp) { perror("open"); return 1; }
        fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
        char *buf = malloc((size_t)sz + 1);
        if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) { fclose(fp); return 1; }
        buf[sz] = 0; fclose(fp);
        int cap = (int)sz * 4 + 16;
        int *ids = malloc((size_t)cap * sizeof *ids);
        int n = tok_encode(t, buf, ids, cap, 1);
        if (n < 0) { printf("ERROR encode\n"); return 1; }
        printf("[");
        for (int i = 0; i < n; i++) printf("%s%d", i ? ", " : "", ids[i]);
        printf("]\n");
        free(ids); free(buf);
    } else if (argi < argc && !strcmp(argv[argi], "--file")) {
        if (argi + 1 >= argc) return 2;
        FILE *fp = fopen(argv[argi + 1], "r");
        if (!fp) { perror("open"); return 1; }
        char *line = NULL; size_t cap = 0;
        while (kl_file_getline(&line, &cap, fp) > 0) {
            size_t l = strlen(line);
            if (l && line[l - 1] == '\n') line[l - 1] = 0;
            encode_print(t, line, ids_only);
        }
        free(line); fclose(fp);
    } else if (argi < argc) {
        encode_print(t, argv[argi], ids_only);
    }
    printf("eos=%d bos=%d unk=%d add_bos=%d vocab=%d\n",
           tok_eos(t), tok_bos(t), tok_unk(t), tok_add_bos(t), tok_n_vocab(t));
    tok_free(t);
    gguf_close(&g);
    return 0;
}
