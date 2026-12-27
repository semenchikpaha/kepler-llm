// kepler_vision.c — `kepler vision`: status, list, check and pull for the
// lightweight perception heads (YuNet, SFace, MediaPipe person, NanoDet).
//
// Mirrors `kepler voice`: no model is loaded, discovery uses the same
// perception_resolve() rules as the runtime, and `pull` downloads pinned
// revision URLs (or copies from a file:// mirror) with exact size and SHA-256
// verification, writing a flat kepler.json next to the graph.
#define _GNU_SOURCE
#include "kl_platform.h"
#include "kepler_vision.h"

#include "kl_util.h"
#include "perception.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

#define VISION_MAX_FILES 4

// ---- package catalogue ----------------------------------------------------

typedef struct {
    const char *path;              // name in the repository/archive
    const char *dest;              // file name in the installed directory
    unsigned long long bytes;      // exact size at the pinned revision
    const char *sha256;
} VisionFile;

typedef struct {
    const char *name;              // package id (and primary alias)
    const char *family;            // manifest family / PerceptionSpec
    const char *dir;               // directory under .../kepler/perception
    const char *repo;              // Hugging Face repository
    const char *rev;               // pinned commit
    const char *license;
    const char *note;
    const char *manifest;          // kepler.json body
    int nfiles;
    VisionFile files[VISION_MAX_FILES];
} VisionPackage;

static const char k_yunet_manifest[] =
    "{\n"
    "  \"kind\": \"perception\",\n"
    "  \"family\": \"yunet\",\n"
    "  \"graph\": \"model.onnx\",\n"
    "  \"input_width\": 640,\n"
    "  \"input_height\": 640\n"
    "}\n";

static const char k_sface_manifest[] =
    "{\n"
    "  \"kind\": \"perception\",\n"
    "  \"family\": \"sface\",\n"
    "  \"graph\": \"model.onnx\",\n"
    "  \"input_width\": 112,\n"
    "  \"input_height\": 112,\n"
    "  \"output_dim\": 128\n"
    "}\n";

static const char k_person_manifest[] =
    "{\n"
    "  \"kind\": \"perception\",\n"
    "  \"family\": \"mediapipe-person\",\n"
    "  \"graph\": \"model.onnx\",\n"
    "  \"input_width\": 224,\n"
    "  \"input_height\": 224\n"
    "}\n";

static const char k_nanodet_manifest[] =
    "{\n"
    "  \"kind\": \"perception\",\n"
    "  \"family\": \"nanodet\",\n"
    "  \"graph\": \"model.onnx\",\n"
    "  \"input_width\": 416,\n"
    "  \"input_height\": 416\n"
    "}\n";

static const VisionPackage g_packages[] = {
    {
        "yunet", "yunet", "yunet",
        "opencv/face_detection_yunet",
        "3cc26e7f1014a5ee5d74a42acee58bafc9d0a310",
        "MIT",
        "YuNet 2023mar face detector, 640x640 -> faces + 5 landmarks",
        k_yunet_manifest, 1,
        {
            { "face_detection_yunet_2023mar.onnx", "model.onnx", 232589ULL,
              "8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4" },
        },
    },
    {
        "sface", "sface", "sface",
        "opencv/face_recognition_sface",
        "3d7082438a6e4551e840c9b2bb60b71e8da4b524",
        "Apache-2.0",
        "SFace MobileFaceNet 112x112 -> 128-d face embedding",
        k_sface_manifest, 1,
        {
            { "face_recognition_sface_2021dec.onnx", "model.onnx", 38696353ULL,
              "0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79" },
        },
    },
    {
        "person", "mediapipe-person", "person",
        "opencv/person_detection_mediapipe",
        "531b6da87204aa40aa5cc680b4d032dd09b5055e",
        "Apache-2.0",
        "MediaPipe person detector, 224x224 -> full/upper body + keypoints",
        k_person_manifest, 1,
        {
            { "person_detection_mediapipe_2023mar.onnx", "model.onnx",
              11990159ULL,
              "47fd5599d6fa17608f03e0eb0ae230baa6e597d7e8a2c8199fe00abea55a701f" },
        },
    },
    {
        "nanodet", "nanodet", "nanodet",
        "opencv/object_detection_nanodet",
        "5bfd47077350a726ad440dd7bd1e1e35e8ebcfb2",
        "Apache-2.0",
        "NanoDet-m-plus 1.5x, 416x416 -> 80 COCO classes",
        k_nanodet_manifest, 1,
        {
            { "object_detection_nanodet_2022nov.onnx", "model.onnx", 3800954ULL,
              "4b82da9944b88577175ee23a459dce2e26e6e4be573def65b1055dc2d9720186" },
        },
    },
};
#define N_PACKAGES ((int)(sizeof g_packages / sizeof g_packages[0]))

static int name_eq(const char *a, const char *b) {
    if (!a || !b) return 0;
    for (; *a && *b; a++, b++) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if ((ca == '-' || ca == '_') && (cb == '-' || cb == '_')) continue;
        if (ca != cb) return 0;
    }
    return !*a && !*b;
}

static const VisionPackage *package_find(const char *arg) {
    if (!arg) return NULL;
    const char *alias = arg;
    if (name_eq(arg, "face") || name_eq(arg, "face-detection") ||
        name_eq(arg, "face_detection_yunet"))
        alias = "yunet";
    else if (name_eq(arg, "face-embedding") || name_eq(arg, "face-recognition") ||
             name_eq(arg, "face_recognition_sface"))
        alias = "sface";
    else if (name_eq(arg, "person-detection") || name_eq(arg, "mediapipe") ||
             name_eq(arg, "person_detection_mediapipe"))
        alias = "person";
    else if (name_eq(arg, "object-detection") ||
             name_eq(arg, "object_detection_nanodet"))
        alias = "nanodet";
    for (int i = 0; i < N_PACKAGES; i++)
        if (name_eq(alias, g_packages[i].name) ||
            name_eq(alias, g_packages[i].family) ||
            name_eq(alias, g_packages[i].dir))
            return &g_packages[i];
    return NULL;
}

static unsigned long long package_bytes(const VisionPackage *p) {
    unsigned long long total = 0;
    for (int i = 0; i < p->nfiles; i++) total += p->files[i].bytes;
    return total;
}

// ---- small file / formatting helpers --------------------------------------

static int have_file(const char *path, unsigned long long *size) {
    KlFileInfo fi;
    if (!path || !*path || kl_file_info(path, &fi) != 0 || !fi.regular)
        return 0;
    if (size) *size = fi.size;
    return 1;
}

static void fmt_size(unsigned long long b, char *out, size_t cap) {
    if (b >= 1000000000ULL) snprintf(out, cap, "%.1f GB", (double)b / 1e9);
    else if (b >= 1000000ULL) snprintf(out, cap, "%.1f MB", (double)b / 1e6);
    else if (b >= 1000ULL) snprintf(out, cap, "%.1f KB", (double)b / 1e3);
    else snprintf(out, cap, "%llu B", b);
}

static void vision_home(char *out, size_t cap) {
    char dir[PATH_MAX];
    if (kl_platform_app_dir(KLLM_APPDIR_DATA, "kepler", dir, sizeof dir) != 0)
        snprintf(dir, sizeof dir, ".");
    snprintf(out, cap, "%s/perception", dir);
}

static void json_print_str(FILE *f, const char *s) {
    fputc('"', f);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
            case '"': fputs("\\\"", f); break;
            case '\\': fputs("\\\\", f); break;
            case '\n': fputs("\\n", f); break;
            case '\r': fputs("\\r", f); break;
            case '\t': fputs("\\t", f); break;
            default:
                if (*p < 0x20) fprintf(f, "\\u%04x", (unsigned)*p);
                else fputc(*p, f);
            }
        }
    }
    fputc('"', f);
}

// ---- SHA-256 + download ----------------------------------------------------

typedef struct {
    uint32_t s[8];
    uint64_t total;
    unsigned char buf[64];
    size_t n;
} Sha256;

static uint32_t sha_rotr(uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

static void sha256_block(Sha256 *c, const unsigned char *p) {
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = sha_rotr(w[i - 15], 7) ^ sha_rotr(w[i - 15], 18) ^
                      (w[i - 15] >> 3);
        uint32_t s1 = sha_rotr(w[i - 2], 17) ^ sha_rotr(w[i - 2], 19) ^
                      (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->s[0], b = c->s[1], cc = c->s[2], d = c->s[3];
    uint32_t e = c->s[4], f = c->s[5], g = c->s[6], h = c->s[7];
    for (int k = 0; k < 64; k++) {
        uint32_t S1 = sha_rotr(e, 6) ^ sha_rotr(e, 11) ^ sha_rotr(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K[k] + w[k];
        uint32_t S0 = sha_rotr(a, 2) ^ sha_rotr(a, 13) ^ sha_rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->s[0] += a; c->s[1] += b; c->s[2] += cc; c->s[3] += d;
    c->s[4] += e; c->s[5] += f; c->s[6] += g; c->s[7] += h;
}

static void sha256_init(Sha256 *c) {
    c->s[0] = 0x6a09e667u; c->s[1] = 0xbb67ae85u;
    c->s[2] = 0x3c6ef372u; c->s[3] = 0xa54ff53au;
    c->s[4] = 0x510e527fu; c->s[5] = 0x9b05688cu;
    c->s[6] = 0x1f83d9abu; c->s[7] = 0x5be0cd19u;
    c->total = 0;
    c->n = 0;
}

static void sha256_update(Sha256 *c, const void *data, size_t len) {
    const unsigned char *p = data;
    c->total += len;
    while (len) {
        size_t take = 64 - c->n;
        if (take > len) take = len;
        memcpy(c->buf + c->n, p, take);
        c->n += take;
        p += take;
        len -= take;
        if (c->n == 64) { sha256_block(c, c->buf); c->n = 0; }
    }
}

static void sha256_final(Sha256 *c, char hex[65]) {
    uint64_t bits = c->total * 8;
    unsigned char pad = 0x80;
    sha256_update(c, &pad, 1);
    unsigned char zero = 0;
    while (c->n != 56) sha256_update(c, &zero, 1);
    for (int i = 0; i < 8; i++)
        c->buf[c->n++] = (unsigned char)(bits >> (56 - i * 8));
    sha256_block(c, c->buf);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 4; j++) {
            unsigned v = (c->s[i] >> (24 - j * 8)) & 0xff;
            hex[i * 8 + j * 2] = hx[v >> 4];
            hex[i * 8 + j * 2 + 1] = hx[v & 15];
        }
    hex[64] = 0;
}

static int sha256_file_hex(const char *path, char hex[65]) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    Sha256 c;
    sha256_init(&c);
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        sha256_update(&c, buf, n);
    int bad = ferror(f);
    fclose(f);
    if (bad) return -1;
    sha256_final(&c, hex);
    return 0;
}

static int have_cmd(const char *cmd) {
    return kl_path_find_exe(cmd, NULL, 0) == 0;
}

static int copy_file(const char *src, const char *dst, char *err, size_t cap) {
    FILE *in = fopen(src, "rb");
    if (!in) {
        snprintf(err, cap, "cannot open local file %s: %s", src,
                 strerror(errno));
        return -1;
    }
    FILE *out = fopen(dst, "wb");
    if (!out) {
        snprintf(err, cap, "cannot create %s: %s", dst, strerror(errno));
        fclose(in);
        return -1;
    }
    char buf[65536];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    }
    if (ferror(in)) ok = 0;
    if (fclose(out) != 0) ok = 0;
    fclose(in);
    if (!ok) {
        kl_file_remove(dst, NULL, 0);
        snprintf(err, cap, "copy failed: %s -> %s", src, dst);
        return -1;
    }
    return 0;
}

// Fetch `url` into `dest` (a .part file). file:// mirrors are hardlinked when
// possible and copied otherwise; HTTP(S) uses curl with resume or wget.
static int fetch_url(const char *url, const char *dest, char *err, size_t cap) {
    if (!strncmp(url, "file://", 7)) {
        const char *src = url + 7;
        kl_file_remove(dest, NULL, 0);
        if (kl_file_hardlink(src, dest) == 0) return 0;
        return copy_file(src, dest, err, cap);
    }
    int use_curl = have_cmd("curl");
    int use_wget = !use_curl && have_cmd("wget");
    if (!use_curl && !use_wget) {
        snprintf(err, cap, "neither curl nor wget found in PATH");
        return -1;
    }
    const char *av[16];
    int n = 0;
    if (use_curl) {
        av[n++] = "curl"; av[n++] = "-fL"; av[n++] = "--retry"; av[n++] = "3";
        av[n++] = "--connect-timeout"; av[n++] = "30";
        av[n++] = "-sS"; av[n++] = "-C"; av[n++] = "-";
        av[n++] = "-o"; av[n++] = dest;
    } else {
        av[n++] = "wget"; av[n++] = "-q"; av[n++] = "-c";
        av[n++] = "-O"; av[n++] = dest;
    }
    av[n++] = url;
    av[n] = NULL;
    KlProcessSpec spec = { 0 };
    spec.argv = av;
    spec.inherit_stdio = 1;
    KlProcessResult res = { 0 };
    char perr[128] = "";
    if (kl_process_run_capture(&spec, &res, perr, sizeof perr) != 0) {
        snprintf(err, cap, "cannot start download: %s",
                 perr[0] ? perr : "unknown error");
        return -1;
    }
    int ok = !res.cancelled && !res.timed_out && !res.term_signal &&
             res.exit_code == 0;
    int code = res.exit_code;
    int sig = res.term_signal;
    kl_process_result_free(&res);
    if (ok) return 0;
    kl_file_remove(dest, NULL, 0);
    if (sig)
        snprintf(err, cap, "download interrupted: %s", url);
    else
        snprintf(err, cap, "download failed (exit %d): %s", code, url);
    return -1;
}

static int vision_file_installed(const char *path, const VisionFile *vf) {
    unsigned long long sz = 0;
    if (!have_file(path, &sz) || (vf->bytes && sz != vf->bytes)) return 0;
    if (vf->sha256) {
        char hex[65] = {0};
        if (sha256_file_hex(path, hex) != 0 ||
            strcasecmp(hex, vf->sha256) != 0)
            return 0;
    }
    return 1;
}

// A package is "present" in its conventional directory when every expected
// file exists; hash/size verification is pull's job. list/status report the
// discovery state (`ready`), matching perception_resolve().
static int package_installed(const VisionPackage *p, const char *dir) {
    for (int i = 0; i < p->nfiles; i++) {
        char path[PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", dir, p->files[i].dest);
        if (!have_file(path, NULL)) return 0;
    }
    return 1;
}

// ---- status / list / check ------------------------------------------------

static const char *g_keys[] = { "yunet", "sface", "person", "nanodet" };

static void print_status_json(void) {
    fputs("{", stdout);
    for (int i = 0; i < PERCEPTION_FAMILY_COUNT; i++) {
        PerceptionStatus st;
        perception_resolve(perception_family_for_key(g_keys[i]), &st);
        if (i) fputs(",", stdout);
        printf("\"%s\":{\"ready\":%s,\"found\":%s,\"family\":", g_keys[i],
               st.ready ? "true" : "false", st.found ? "true" : "false");
        json_print_str(stdout, st.family);
        fputs(",\"key\":", stdout);
        json_print_str(stdout, st.key);
        fputs(",\"input_width\":", stdout);
        printf("%d,\"input_height\":%d,\"output_dim\":%d,\"model\":",
               st.input_width, st.input_height, st.output_dim);
        json_print_str(stdout, st.model);
        fputs(",\"dir\":", stdout);
        json_print_str(stdout, st.dir);
        fputs(",\"graph\":", stdout);
        json_print_str(stdout, st.graph);
        fputs(",\"problem\":", stdout);
        json_print_str(stdout, st.problem);
        fputs("}", stdout);
    }
    fputs("}\n", stdout);
}

static int status_cmd(int json) {
    if (json) {
        print_status_json();
        return 0;
    }
    printf("perception models (kepler vision pull):\n");
    for (int i = 0; i < PERCEPTION_FAMILY_COUNT; i++) {
        PerceptionStatus st;
        perception_resolve(perception_family_for_key(g_keys[i]), &st);
        const VisionPackage *p = package_find(g_keys[i]);
        printf("  %-7s %s (%s, %dx%d", st.key, p ? p->note : st.family,
               p ? p->license : "?", st.input_width, st.input_height);
        if (st.output_dim > 0) printf(", %d-d", st.output_dim);
        printf("): %s\n", st.ready ? "ready" : "not ready");
        if (st.ready) {
            printf("    graph: %s\n", st.graph);
        } else if (st.problem[0]) {
            printf("    %s\n", st.problem);
        }
    }
    return 0;
}

static void print_list_json(void) {
    fputs("{\"packages\":[", stdout);
    for (int i = 0; i < N_PACKAGES; i++) {
        const VisionPackage *p = &g_packages[i];
        char root[PATH_MAX], dir[PATH_MAX];
        vision_home(root, sizeof root);
        snprintf(dir, sizeof dir, "%s/%s", root, p->dir);
        int installed = package_installed(p, dir);
        PerceptionStatus st;
        perception_resolve(p->family, &st);
        if (i) fputs(",", stdout);
        fputs("{\"name\":", stdout);
        json_print_str(stdout, p->name);
        fputs(",\"family\":", stdout);
        json_print_str(stdout, p->family);
        fputs(",\"dir\":", stdout);
        json_print_str(stdout, p->dir);
        printf(",\"bytes\":%llu,\"license\":", package_bytes(p));
        json_print_str(stdout, p->license);
        fputs(",\"note\":", stdout);
        json_print_str(stdout, p->note);
        printf(",\"installed\":%s,\"ready\":%s,\"path\":",
               installed ? "true" : "false", st.ready ? "true" : "false");
        json_print_str(stdout, dir);
        fputs("}", stdout);
    }
    fputs("],\"installed\":[", stdout);
    char root[PATH_MAX], base[PATH_MAX];
    vision_home(root, sizeof root);
    snprintf(base, sizeof base, "%s", root);
    KlDirList list;
    int first = 1;
    if (kl_dir_list(base, NULL, 0, &list, NULL, 0) == 0) {
        for (size_t i = 0; i < list.count; i++) {
            char sub[PATH_MAX];
            snprintf(sub, sizeof sub, "%s/%s", base, list.names[i]);
            if (!kl_file_directory(sub)) continue;
            if (!first) fputs(",", stdout);
            first = 0;
            json_print_str(stdout, sub);
        }
        kl_dir_list_free(&list);
    }
    fputs("]}\n", stdout);
}

static int list_cmd(int json) {
    if (json) {
        print_list_json();
        return 0;
    }
    printf("vision packages (kepler vision pull NAME):\n");
    for (int i = 0; i < N_PACKAGES; i++) {
        const VisionPackage *p = &g_packages[i];
        char root[PATH_MAX], dir[PATH_MAX], hs[32];
        vision_home(root, sizeof root);
        snprintf(dir, sizeof dir, "%s/%s", root, p->dir);
        int installed = package_installed(p, dir);
        PerceptionStatus st;
        perception_resolve(p->family, &st);
        fmt_size(package_bytes(p), hs, sizeof hs);
        printf("  %-8s %-20s %8s  %s  %s\n", p->name, p->family, hs,
               installed ? (st.ready ? "installed (ready)" : "installed") :
                           "missing",
               p->note);
        printf("           license: %s  dir: %s\n", p->license, dir);
    }
    return 0;
}

static int check_cmd(int argc, char **argv, int json) {
    const char *want[PERCEPTION_FAMILY_COUNT];
    int nwant = 0;
    for (int i = 0; i < argc; i++) {
        const char *fam = perception_family_for_key(argv[i]);
        if (!fam) {
            fprintf(stderr, "kepler vision check: unknown target '%s'\n",
                    argv[i]);
            return 1;
        }
        int dup = 0;
        for (int j = 0; j < nwant; j++) if (want[j] == fam) dup = 1;
        if (!dup && nwant < PERCEPTION_FAMILY_COUNT) want[nwant++] = fam;
    }
    if (!nwant) {
        for (int i = 0; i < PERCEPTION_FAMILY_COUNT; i++)
            want[nwant++] = perception_family_for_key(g_keys[i]);
    }
    int rc = 0;
    if (json) fputs("{", stdout);
    for (int i = 0; i < nwant; i++) {
        PerceptionStatus st;
        perception_resolve(want[i], &st);
        if (!st.ready) rc = 1;
        if (json) {
            if (i) fputs(",", stdout);
            fputs("\"", stdout);
            fputs(st.key, stdout);
            printf("\":{\"ready\":%s,\"problem\":", st.ready ? "true" : "false");
            json_print_str(stdout, st.problem);
            fputs("}", stdout);
        } else {
            if (st.ready)
                printf("%s: ready\n", st.key);
            else
                printf("%s: not ready: %s\n", st.key,
                       st.problem[0] ? st.problem : "missing graph");
        }
    }
    if (json) fputs("}\n", stdout);
    return rc;
}

// ---- pull -----------------------------------------------------------------

static int pull_one(const VisionPackage *p, const char *mirror, int dry_run,
                    int force) {
    char root[PATH_MAX], dir[PATH_MAX], path[PATH_MAX], url[4096], err[512];
    vision_home(root, sizeof root);
    snprintf(dir, sizeof dir, "%s/%s", root, p->dir);
    printf("%s (%s, %d file%s, %.1f MB, %s):\n", p->name, p->family, p->nfiles,
           p->nfiles == 1 ? "" : "s", (double)package_bytes(p) / 1e6,
           p->license);
    if (!dry_run) kl_mkdir_p(dir);

    int failed = 0;
    for (int i = 0; i < p->nfiles && !failed; i++) {
        const VisionFile *vf = &p->files[i];
        snprintf(path, sizeof path, "%s/%s", dir, vf->dest);
        if (!force && vision_file_installed(path, vf)) {
            printf("  %-28s already installed\n", vf->dest);
            continue;
        }
        snprintf(url, sizeof url, "%s/%s/resolve/%s/%s", mirror, p->repo,
                 p->rev, vf->path);
        if (dry_run) {
            char hs[32];
            fmt_size(vf->bytes, hs, sizeof hs);
            printf("  %-28s would fetch %s (%s, sha256 %s)\n", vf->dest, url,
                   hs, vf->sha256);
            continue;
        }
        char part[PATH_MAX];
        snprintf(part, sizeof part, "%s.part", path);
        if (force) kl_file_remove(part, NULL, 0);
        if (fetch_url(url, part, err, sizeof err)) {
            fprintf(stderr, "kepler vision pull: %s: %s\n", p->name, err);
            kl_file_remove(part, NULL, 0);
            failed = 1;
            break;
        }
        unsigned long long got = 0;
        if (!have_file(part, &got)) {
            fprintf(stderr, "kepler vision pull: %s: %s was not created\n",
                    p->name, part);
            kl_file_remove(part, NULL, 0);
            failed = 1;
            break;
        }
        if (vf->bytes && got != vf->bytes) {
            fprintf(stderr, "kepler vision pull: %s: %s: size mismatch "
                            "(got %llu, expected %llu bytes)\n", p->name,
                    vf->dest, got, vf->bytes);
            kl_file_remove(part, NULL, 0);
            failed = 1;
            break;
        }
        char hex[65] = {0};
        if (vf->sha256 && (sha256_file_hex(part, hex) ||
                           strcasecmp(hex, vf->sha256) != 0)) {
            fprintf(stderr, "kepler vision pull: %s: %s: sha256 mismatch "
                            "(got %s, expected %s)\n", p->name, vf->dest,
                    hex[0] ? hex : "(unreadable)", vf->sha256);
            kl_file_remove(part, NULL, 0);
            failed = 1;
            break;
        }
        if (kl_file_rename(part, path) != 0) {
            fprintf(stderr, "kepler vision pull: %s: rename %s: %s\n", p->name,
                    path, strerror(errno));
            kl_file_remove(part, NULL, 0);
            failed = 1;
            break;
        }
        char hs[32];
        fmt_size(got, hs, sizeof hs);
        printf("  %-28s fetched  %s\n", vf->dest, hs);
    }
    if (!failed && p->manifest) {
        char mpath[PATH_MAX];
        snprintf(mpath, sizeof mpath, "%s/kepler.json", dir);
        if (have_file(mpath, NULL) && !force) {
            printf("  %-28s kept existing\n", "kepler.json");
        } else if (dry_run) {
            printf("  %-28s would write manifest\n", "kepler.json");
        } else if (kl_write_file_atomic_bytes(mpath, p->manifest,
                                              strlen(p->manifest), 0644,
                                              err, sizeof err)) {
            fprintf(stderr, "kepler vision pull: %s: %s\n", p->name, err);
            failed = 1;
        } else {
            printf("  %-28s written\n", "kepler.json");
        }
    }
    if (!failed && !dry_run) {
        PerceptionStatus st;
        perception_resolve(p->family, &st);
        printf("  %s: %s\n", p->name, st.ready ? "ready" : "not ready yet");
    }
    return failed ? 1 : 0;
}

static int pull_cmd(int argc, char **argv) {
    const char *mirror = NULL;
    int dry_run = 0, force = 0, all = 0, rc = 0;
    const VisionPackage *selected[8];
    int nsel = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dry-run")) { dry_run = 1; continue; }
        if (!strcmp(argv[i], "--force")) { force = 1; continue; }
        if (!strcmp(argv[i], "--mirror") && i + 1 < argc) {
            mirror = argv[++i];
            continue;
        }
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            printf("usage: kepler vision pull [--dry-run] [--force] "
                   "[--mirror URL] <package|all>...\n"
                   "packages: yunet (face detection, MIT), sface (face "
                   "embedding, Apache-2.0), person (MediaPipe person, "
                   "Apache-2.0), nanodet (COCO objects, Apache-2.0), all\n"
                   "mirror defaults to $KEPLER_VISION_MIRROR or "
                   "https://huggingface.co\n");
            return 0;
        }
        if (argv[i][0] == '-') {
            fprintf(stderr, "kepler vision pull: unknown option %s\n",
                    argv[i]);
            return 1;
        }
        if (name_eq(argv[i], "all")) { all = 1; continue; }
        const VisionPackage *p = package_find(argv[i]);
        if (!p) {
            fprintf(stderr, "kepler vision pull: unknown package '%s' "
                            "(try: yunet, sface, person, nanodet, all)\n",
                    argv[i]);
            return 1;
        }
        int dup = 0;
        for (int j = 0; j < nsel; j++) if (selected[j] == p) dup = 1;
        if (!dup && nsel < 8) selected[nsel++] = p;
    }
    if (all) {
        for (int i = 0; i < N_PACKAGES && nsel < 8; i++) {
            int dup = 0;
            for (int j = 0; j < nsel; j++)
                if (selected[j] == &g_packages[i]) dup = 1;
            if (!dup) selected[nsel++] = &g_packages[i];
        }
    }
    if (!nsel) {
        fprintf(stderr, "usage: kepler vision pull [--dry-run] [--force] "
                        "[--mirror URL] <package|all>...\n");
        return 1;
    }
    if (!mirror || !*mirror) mirror = getenv("KEPLER_VISION_MIRROR");
    if (!mirror || !*mirror) mirror = "https://huggingface.co";
    char mbuf[1024];
    snprintf(mbuf, sizeof mbuf, "%s", mirror);
    size_t ml = strlen(mbuf);
    while (ml > 8 && mbuf[ml - 1] == '/') mbuf[--ml] = 0;
    for (int i = 0; i < nsel; i++)
        if (pull_one(selected[i], mbuf, dry_run, force)) rc = 1;
    return rc;
}

// ---- dispatch -------------------------------------------------------------

static void vision_help(FILE *f) {
    fputs(
        "usage: kepler vision [status|list|check|pull]\n"
        "\n"
        "  status [--json]            installed perception heads and readiness\n"
        "  list [--json]              catalogue, sizes, licenses, install dirs\n"
        "  check [KEY...] [--json]    0 when ready, 1 otherwise (yunet|sface|\n"
        "                             person|nanodet)\n"
        "  pull [--dry-run] [--force] [--mirror URL] <pkg|all>...\n"
        "                             download pinned ONNX files with SHA-256\n"
        "                             into ~/.local/share/kepler/perception/\n"
        "  help                       this text\n",
        f);
}

int vision_cmd(int argc, char **argv, int json) {
    const char *sub = argc > 0 ? argv[0] : NULL;
    if (!sub || !strcmp(sub, "status")) return status_cmd(json);
    if (!strcmp(sub, "list")) return list_cmd(json);
    if (!strcmp(sub, "check")) return check_cmd(argc - 1, argv + 1, json);
    if (!strcmp(sub, "pull") || !strcmp(sub, "install"))
        return pull_cmd(argc, argv);
    if (!strcmp(sub, "help") || !strcmp(sub, "--help") || !strcmp(sub, "-h")) {
        vision_help(stdout);
        return 0;
    }
    if (sub[0] == '-') {
        fprintf(stderr, "kepler vision: unknown option %s\n", sub);
        vision_help(stderr);
        return 1;
    }
    fprintf(stderr, "kepler vision: unknown subcommand '%s'\n", sub);
    vision_help(stderr);
    return 1;
}
