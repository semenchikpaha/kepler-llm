// gguf.c — minimal GGUF v3 reader.
#include "gguf.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

static uint8_t *fb; static size_t fp;
static void rd(void *p, size_t n) { memcpy(p, fb + fp, n); fp += n; }
static uint16_t rdu16(void) { uint16_t v; rd(&v, 2); return v; }
static uint32_t rdu32(void) { uint32_t v; rd(&v, 4); return v; }
static uint64_t rdu64(void) { uint64_t v; rd(&v, 8); return v; }

static char *rdstr(void) {
    uint64_t n = rdu64();
    char *s = malloc(n + 1);
    rd(s, n); s[n] = 0;
    return s;
}

static size_t scalar_size(uint32_t t) {
    switch (t) {
        case 0: case 1: case 7: return 1;
        case 2: case 3: return 2;
        case 4: case 5: case 6: return 4;
        case 10: case 11: case 12: return 8;
        default: return 0;
    }
}

int gguf_open(GgufFile *g, const char *path) {
    memset(g, 0, sizeof *g);
    // Map the file read-only instead of copying it: a 2.2 GB f32 model would
    // otherwise sit in RAM twice (mapped weights + repacked tensors) and the
    // kernel can drop clean pages under pressure. Fall back to read() if mmap
    // is unavailable for this path.
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            void *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (p != MAP_FAILED) {
                g->data = p; g->size = (size_t)st.st_size; g->mmapped = 1;
            }
        }
        close(fd);
    }
    if (!g->data) {
        FILE *f = fopen(path, "rb");
        if (!f) { perror(path); return -1; }
        fseek(f, 0, SEEK_END); g->size = ftell(f); fseek(f, 0, SEEK_SET);
        g->data = malloc(g->size);
        if (!g->data || fread(g->data, 1, g->size, f) != g->size) { fclose(f); return -1; }
        fclose(f);
    }
    fb = g->data; fp = 0;
    char magic[4]; rd(magic, 4);
    if (memcmp(magic, "GGUF", 4)) { fprintf(stderr, "not a gguf\n"); return -1; }
    uint32_t ver = rdu32();
    if (ver < 2 || ver > 3) { fprintf(stderr, "gguf v%u unsupported\n", ver); return -1; }
    uint64_t nt = rdu64(), nk = rdu64();
    g->n_kv = (int)nk;
    g->kv = calloc(nk ? nk : 1, sizeof(GgufKV));
    g->align = 32;

    for (uint64_t i = 0; i < nk; i++) {
        GgufKV *e = &g->kv[i];
        char *k = rdstr();
        snprintf(e->key, sizeof e->key, "%s", k);
        free(k);
        e->type = rdu32();
        if (e->type == 8) {
            e->v.s = rdstr();
        } else if (e->type == 9) {
            e->arr_type = rdu32();
            e->arr_n = rdu64();
            if (e->arr_type == 8) {
                e->arr_str = malloc(sizeof(char*) * (e->arr_n ? e->arr_n : 1));
                for (uint64_t j = 0; j < e->arr_n; j++) e->arr_str[j] = rdstr();
            } else {
                size_t ss = scalar_size(e->arr_type);
                if (!ss) { fprintf(stderr, "bad array elem type %u\n", e->arr_type); return -1; }
                uint8_t *raw = fb + fp;
                fp += ss * e->arr_n;
                if (e->arr_type == 4 || e->arr_type == 5 || e->arr_type == 0 || e->arr_type == 7) {
                    e->arr_u32 = malloc((e->arr_n ? e->arr_n : 1) * 4);
                    for (uint64_t j = 0; j < e->arr_n; j++) {
                        if (e->arr_type == 4) e->arr_u32[j] = *(uint32_t*)(raw + j*4);
                        else if (e->arr_type == 5) e->arr_u32[j] = (uint32_t)(*(int32_t*)(raw + j*4));
                        else e->arr_u32[j] = raw[j];
                    }
                } else if (e->arr_type == 6) {
                    e->arr_f32 = malloc((e->arr_n ? e->arr_n : 1) * 4);
                    memcpy(e->arr_f32, raw, e->arr_n * 4);
                }
            }
        } else {
            size_t ss = scalar_size(e->type);
            if (!ss) { fprintf(stderr, "bad kv type %u for %s\n", e->type, e->key); return -1; }
            uint8_t *raw = fb + fp; fp += ss;
            switch (e->type) {
                case 0: case 7: e->v.u = raw[0]; break;
                case 1: e->v.i = (int8_t)raw[0]; break;
                case 2: e->v.u = *(uint16_t*)raw; break;
                case 3: e->v.i = *(int16_t*)raw; break;
                case 4: e->v.u = *(uint32_t*)raw; break;
                case 5: e->v.i = *(int32_t*)raw; break;
                case 6: { float fv; memcpy(&fv, raw, 4); e->v.f = fv; break; }
                case 10: e->v.u = *(uint64_t*)raw; break;
                case 11: e->v.i = *(int64_t*)raw; break;
                case 12: { double dv; memcpy(&dv, raw, 8); e->v.f = dv; break; }
            }
        }
    }
    if (!strcmp(g->kv[0].key, "") ) { /* noop */ }
    g->n_tensors = nt;
    g->tensors = calloc(nt ? nt : 1, sizeof(GgufTensor));
    for (uint64_t i = 0; i < nt; i++) {
        GgufTensor *t = &g->tensors[i];
        char *n = rdstr();
        snprintf(t->name, sizeof t->name, "%s", n);
        free(n);
        t->nd = rdu32();
        for (uint32_t d = 0; d < t->nd && d < 4; d++) t->dims[d] = rdu64();
        t->type = rdu32();
        t->off = rdu64();
    }
    g->data_start = (fp + g->align - 1) / g->align * g->align;
    // general.alignment may override
    for (int i = 0; i < g->n_kv; i++) {
        if (!strcmp(g->kv[i].key, "general.alignment") && g->kv[i].type == 4) {
            g->align = g->kv[i].v.u;
            g->data_start = (fp + g->align - 1) / g->align * g->align;
        }
    }
    return 0;
}

void gguf_close(GgufFile *g) {
    for (int i = 0; i < g->n_kv; i++) {
        GgufKV *e = &g->kv[i];
        if (e->type == 8) free(e->v.s);
        free(e->arr_u32); free(e->arr_f32);
        if (e->arr_str) { for (uint64_t j = 0; j < e->arr_n; j++) free(e->arr_str[j]); free(e->arr_str); }
    }
    free(g->kv); free(g->tensors);
    if (g->data) {
        if (g->mmapped) munmap(g->data, g->size);
        else free(g->data);
    }
    memset(g, 0, sizeof *g);
}

GgufTensor *gguf_find(GgufFile *g, const char *name) {
    for (uint64_t i = 0; i < g->n_tensors; i++)
        if (!strcmp(g->tensors[i].name, name)) return &g->tensors[i];
    return NULL;
}

const uint8_t *gguf_tensor_data(GgufFile *g, const GgufTensor *t) { return g->data + g->data_start + t->off; }

GgufKV *gguf_kv(GgufFile *g, const char *key) {
    for (int i = 0; i < g->n_kv; i++) if (!strcmp(g->kv[i].key, key)) return &g->kv[i];
    return NULL;
}
int gguf_u32(GgufFile *g, const char *key, uint32_t *out) {
    GgufKV *e = gguf_kv(g, key); if (!e || e->type == 8 || e->type == 9) return -1;
    *out = (uint32_t)e->v.u; return 0;
}
int gguf_f32(GgufFile *g, const char *key, float *out) {
    GgufKV *e = gguf_kv(g, key); if (!e || e->type == 8 || e->type == 9) return -1;
    if (e->type == 6 || e->type == 12) { *out = (float)e->v.f; return 0; }
    *out = (float)e->v.u; return 0;
}
const char *gguf_str(GgufFile *g, const char *key) {
    GgufKV *e = gguf_kv(g, key); if (!e || e->type != 8) return NULL; return e->v.s;
}
uint32_t *gguf_arr_u32(GgufFile *g, const char *key, uint64_t *n) {
    GgufKV *e = gguf_kv(g, key); if (!e || e->type != 9 || !e->arr_u32) return NULL;
    if (n) *n = e->arr_n; return e->arr_u32;
}
