// kepler_face.c — `kepler face`: explicit face book management (SFace).
//
// Enrolment and identification decode one image, run YuNet (largest face) and
// SFace through the installed perception heads, and read/write the private
// 0600 face book. Embeddings are biometric data and are never printed; only
// names, roles, print counts and cosine scores are shown. A face match is a
// presence hint, never authorisation.
#define _GNU_SOURCE
#include "kl_platform.h"
#include "kepler_face.h"

#include "face_profile.h"
#include "kl_util.h"
#include "perception_engine.h"
#include "person_store.h"
#include "vision.h"
#include "voice_profile.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FACE_CLI_MAX_FACES 32
#define FACE_CLI_MAX_DIM 4096

static void jstr(FILE *f, const char *s) {
    fputc('"', f);
    kl_json_fput(f, s);
    fputc('"', f);
}

static void jstr_or_null(FILE *f, const char *s) {
    if (!s) fputs("null", f);
    else jstr(f, s);
}

static int role_valid(const char *role) {
    return role && (!strcmp(role, "owner") || !strcmp(role, "member") ||
                    !strcmp(role, "guest"));
}

static int parse_float(const char *s, float *out) {
    if (!s || !*s) return -1;
    char *end = NULL;
    errno = 0;
    float v = strtof(s, &end);
    if (end == s || *end || errno == ERANGE || !isfinite(v)) return -1;
    *out = v;
    return 0;
}

static int pick_largest(const PerceptionFace *faces, int n) {
    int best = 0;
    double best_area = (double)faces[0].w * faces[0].h;
    for (int i = 1; i < n; i++) {
        double area = (double)faces[i].w * faces[i].h;
        if (area > best_area ||
            (area == best_area && faces[i].score > faces[best].score)) {
            best = i;
            best_area = area;
        }
    }
    return best;
}

static int open_face_engine(const char *verb, PerceptionEngine **eng_out,
                            PerceptionBackend *backend_out) {
    char err[512] = "";
    PerceptionEngine *e = perception_engine_open(err, sizeof err);
    if (!e) {
        fprintf(stderr, "kepler face %s: %s\n", verb,
                err[0] ? err : "perception engine unavailable");
        return -1;
    }
    if (!perception_engine_has_sface(e)) {
        fprintf(stderr, "kepler face %s: sface: not installed "
                        "(run: kepler vision pull sface)\n", verb);
        perception_engine_free(e);
        return -1;
    }
    *eng_out = e;
    *backend_out = perception_engine_backend(e);
    return 0;
}

// Decode `image`, detect faces, pick the largest one and embed it with SFace.
// The image is decoded before the engine opens, so a bad path is reported
// without needing installed models.
static int extract_embedding(const char *verb, const char *image,
                             float **emb_out, int *dim_out, int *faces_out) {
    unsigned char *rgb = NULL;
    int w = 0, h = 0;
    if (vision_image_load(image, &rgb, &w, &h) != 0) {
        const char *why = vision_error();
        fprintf(stderr, "kepler face %s: %s\n", verb,
                why && *why ? why : "cannot decode image");
        return -1;
    }
    PerceptionEngine *eng = NULL;
    PerceptionBackend b;
    memset(&b, 0, sizeof b);
    if (open_face_engine(verb, &eng, &b) != 0) {
        free(rgb);
        return -1;
    }
    char err[512] = "";
    PerceptionFace faces[FACE_CLI_MAX_FACES];
    int n = b.detect(b.ctx, rgb, w, h, faces, FACE_CLI_MAX_FACES, err,
                     sizeof err);
    if (n < 0) {
        fprintf(stderr, "kepler face %s: %s\n", verb,
                err[0] ? err : "face detection failed");
        perception_engine_free(eng);
        free(rgb);
        return -1;
    }
    if (n == 0) {
        fprintf(stderr, "kepler face %s: no face detected in %s\n", verb,
                image);
        perception_engine_free(eng);
        free(rgb);
        return -1;
    }
    int best = pick_largest(faces, n);
    float *emb = malloc((size_t)FACE_CLI_MAX_DIM * sizeof *emb);
    if (!emb) {
        fprintf(stderr, "kepler face %s: out of memory\n", verb);
        perception_engine_free(eng);
        free(rgb);
        return -1;
    }
    int dim = 0;
    err[0] = 0;
    if (b.embed(b.ctx, rgb, w, h, &faces[best], emb, FACE_CLI_MAX_DIM, &dim,
                err, sizeof err) != 0 || dim <= 0) {
        fprintf(stderr, "kepler face %s: %s\n", verb,
                err[0] ? err : "face embedding failed");
        free(emb);
        perception_engine_free(eng);
        free(rgb);
        return -1;
    }
    perception_engine_free(eng);
    free(rgb);
    *emb_out = emb;
    *dim_out = dim;
    *faces_out = n;
    return 0;
}

// ---- subcommands ----------------------------------------------------------

static int list_cmd(int argc, char **argv, int json) {
    if (argc > 0) {
        fprintf(stderr, "kepler face list: unexpected argument: %s\n",
                argv[0]);
        return 1;
    }
    char err[512] = "";
    FaceBook *b = face_book_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler face: %s\n", err);
        return 1;
    }
    int nu = face_book_unique_count(b);
    if (json) {
        fputs("{\"faces\":[", stdout);
        for (int u = 0; u < nu; u++) {
            if (u) fputc(',', stdout);
            const char *nm = face_book_unique_name(b, u);
            const char *rl = face_book_role(b, nm);
            fputs("{\"name\":", stdout);
            jstr_or_null(stdout, nm);
            fputs(",\"role\":", stdout);
            jstr_or_null(stdout, rl ? rl : "member");
            printf(",\"prints\":%d}", face_book_unique_prints(b, u));
        }
        printf("],\"count\":%d}\n", nu);
    } else if (!nu) {
        printf("no enrolled faces (kepler face enroll NAME IMAGE)\n");
    } else {
        for (int u = 0; u < nu; u++) {
            const char *nm = face_book_unique_name(b, u);
            const char *rl = face_book_role(b, nm);
            printf("  %-24s %-7s %d print%s\n", nm, rl ? rl : "member",
                   face_book_unique_prints(b, u),
                   face_book_unique_prints(b, u) == 1 ? "" : "s");
        }
    }
    face_book_free(b);
    return 0;
}

static void enroll_usage(FILE *f) {
    fputs("usage: kepler face enroll NAME IMAGE [--role owner|member|guest]\n",
          f);
}

static int enroll_cmd(int argc, char **argv, int json) {
    const char *name = NULL, *image = NULL, *role = NULL;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--role")) {
            if (++i >= argc) {
                fprintf(stderr, "kepler face enroll: --role needs a value\n");
                return 1;
            }
            if (role) {
                fprintf(stderr, "kepler face enroll: --role given twice\n");
                return 1;
            }
            role = argv[i];
        } else if (a[0] == '-') {
            fprintf(stderr, "kepler face enroll: unknown option %s\n", a);
            return 1;
        } else if (!name) {
            name = a;
        } else if (!image) {
            image = a;
        } else {
            fprintf(stderr, "kepler face enroll: unexpected argument: %s\n",
                    a);
            return 1;
        }
    }
    if (!name || !image) {
        enroll_usage(stderr);
        return 1;
    }
    if (!voice_profile_valid_name(name)) {
        fprintf(stderr, "kepler face enroll: name must be 1..60 printable "
                        "chars without : \" \\ [ ]\n");
        return 1;
    }
    if (role && !role_valid(role)) {
        fprintf(stderr, "kepler face enroll: role must be owner, member or "
                        "guest\n");
        return 1;
    }
    float *emb = NULL;
    int dim = 0, nfaces = 0;
    if (extract_embedding("enroll", image, &emb, &dim, &nfaces) != 0)
        return 1;
    char err[512] = "";
    FaceBook *b = face_book_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler face enroll: %s\n", err);
        free(emb);
        return 1;
    }
    int rc = role ? face_book_add_role(b, name, role, emb, dim, err,
                                       sizeof err)
                  : face_book_add(b, name, emb, dim, err, sizeof err);
    free(emb);
    if (rc != 0 || face_book_save(b, err, sizeof err) != 0) {
        fprintf(stderr, "kepler face enroll: %s\n", err);
        face_book_free(b);
        return 1;
    }
    const char *got_role = face_book_role(b, name);
    int prints = 0, nu = face_book_unique_count(b);
    for (int u = 0; u < nu; u++)
        if (!strcmp(face_book_unique_name(b, u), name))
            prints = face_book_unique_prints(b, u);
    if (json) {
        fputs("{\"ok\":true,\"name\":", stdout);
        jstr(stdout, name);
        fputs(",\"role\":", stdout);
        jstr_or_null(stdout, got_role);
        printf(",\"prints\":%d,\"dim\":%d,\"faces\":%d}\n", prints, dim,
               nfaces);
    } else {
        printf("enrolled '%s' (%s): %d print%s, %d-d embedding\n", name,
               got_role ? got_role : "member", prints,
               prints == 1 ? "" : "s", dim);
    }
    face_book_free(b);
    return 0;
}

static void identify_usage(FILE *f) {
    fputs("usage: kepler face identify IMAGE [--threshold F] [--margin F]\n",
          f);
}

static int identify_cmd(int argc, char **argv, int json) {
    const char *image = NULL;
    float threshold = FACE_COSINE_THRESHOLD_DEFAULT;
    float margin = FACE_COSINE_MARGIN_DEFAULT;
    for (int i = 0; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--threshold") || !strcmp(a, "--margin")) {
            int is_thr = !strcmp(a, "--threshold");
            if (++i >= argc) {
                fprintf(stderr, "kepler face identify: %s needs a value\n", a);
                return 1;
            }
            float v = 0;
            if (parse_float(argv[i], &v) != 0) {
                fprintf(stderr, "kepler face identify: invalid number: %s\n",
                        argv[i]);
                return 1;
            }
            if (is_thr) {
                if (v < -1.0f || v > 1.0f) {
                    fprintf(stderr, "kepler face identify: threshold must be "
                                    "between -1 and 1\n");
                    return 1;
                }
                threshold = v;
            } else {
                if (v < 0.0f || v > 2.0f) {
                    fprintf(stderr, "kepler face identify: margin must be "
                                    "between 0 and 2\n");
                    return 1;
                }
                margin = v;
            }
        } else if (a[0] == '-') {
            fprintf(stderr, "kepler face identify: unknown option %s\n", a);
            return 1;
        } else if (!image) {
            image = a;
        } else {
            fprintf(stderr, "kepler face identify: unexpected argument: %s\n",
                    a);
            return 1;
        }
    }
    if (!image) {
        identify_usage(stderr);
        return 1;
    }
    float *emb = NULL;
    int dim = 0, nfaces = 0;
    if (extract_embedding("identify", image, &emb, &dim, &nfaces) != 0)
        return 1;
    char err[512] = "";
    FaceBook *b = face_book_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler face identify: %s\n", err);
        free(emb);
        return 1;
    }
    float score = -2.0f;
    int ui = face_book_identify_ex(b, emb, dim, threshold, margin, &score);
    free(emb);
    int has_score = isfinite(score) && score >= -1.0001f && score <= 1.0001f;
    const char *nm = ui >= 0 ? face_book_unique_name(b, ui) : NULL;
    const char *rl = nm ? face_book_role(b, nm) : NULL;
    if (json) {
        printf("{\"match\":%s,\"name\":", ui >= 0 ? "true" : "false");
        jstr_or_null(stdout, nm);
        fputs(",\"role\":", stdout);
        jstr_or_null(stdout, rl ? rl : (nm ? "member" : NULL));
        fputs(",\"score\":", stdout);
        if (has_score) printf("%.4f", (double)score);
        else fputs("null", stdout);
        printf(",\"threshold\":%.4f,\"margin\":%.4f,\"faces\":%d}\n",
               (double)threshold, (double)margin, nfaces);
    } else if (ui >= 0) {
        printf("%s (%s)  match %.4f (threshold %.4f, margin %.4f)\n", nm,
               rl ? rl : "member", (double)score, (double)threshold,
               (double)margin);
    } else if (!has_score) {
        printf("unknown (empty face book)\n");
    } else {
        printf("unknown  best score %.4f (threshold %.4f, margin %.4f)\n",
               (double)score, (double)threshold, (double)margin);
    }
    face_book_free(b);
    return 0;
}

static int forget_cmd(int argc, char **argv, int json) {
    if (argc != 1) {
        fprintf(stderr, "usage: kepler face forget NAME\n");
        return 1;
    }
    char err[512] = "";
    FaceBook *b = face_book_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler face forget: %s\n", err);
        return 1;
    }
    if (!face_book_forget(b, argv[0])) {
        fprintf(stderr, "kepler face forget: no such face '%s'\n", argv[0]);
        face_book_free(b);
        return 1;
    }
    if (face_book_save(b, err, sizeof err) != 0) {
        fprintf(stderr, "kepler face forget: %s\n", err);
        face_book_free(b);
        return 1;
    }
    if (json) {
        fputs("{\"ok\":true,\"forgot\":", stdout);
        jstr(stdout, argv[0]);
        fputs("}\n", stdout);
    } else {
        printf("forgot '%s'\n", argv[0]);
    }
    face_book_free(b);
    return 0;
}

static int role_cmd(int argc, char **argv, int json) {
    if (argc != 2) {
        fprintf(stderr, "usage: kepler face role NAME ROLE\n");
        return 1;
    }
    if (!role_valid(argv[1])) {
        fprintf(stderr, "kepler face role: role must be owner, member or "
                        "guest\n");
        return 1;
    }
    char err[512] = "";
    FaceBook *b = face_book_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler face role: %s\n", err);
        return 1;
    }
    if (face_book_set_role(b, argv[0], argv[1], err, sizeof err) != 0 ||
        face_book_save(b, err, sizeof err) != 0) {
        fprintf(stderr, "kepler face role: %s\n", err);
        face_book_free(b);
        return 1;
    }
    if (json) {
        fputs("{\"ok\":true,\"name\":", stdout);
        jstr(stdout, argv[0]);
        fputs(",\"role\":", stdout);
        jstr(stdout, argv[1]);
        fputs("}\n", stdout);
    } else {
        printf("role '%s' -> %s\n", argv[0], argv[1]);
    }
    face_book_free(b);
    return 0;
}

static int transfer_cmd(int argc, char **argv, int json) {
    if (argc != 2) {
        fprintf(stderr, "usage: kepler face transfer FROM TO\n");
        return 1;
    }
    char err[512] = "";
    FaceBook *b = face_book_load(err, sizeof err);
    if (!b) {
        fprintf(stderr, "kepler face transfer: %s\n", err);
        return 1;
    }
    if (face_book_transfer_owner(b, argv[0], argv[1], err, sizeof err) != 0 ||
        face_book_save(b, err, sizeof err) != 0) {
        fprintf(stderr, "kepler face transfer: %s\n", err);
        face_book_free(b);
        return 1;
    }
    if (json) {
        fputs("{\"ok\":true,\"from\":", stdout);
        jstr(stdout, argv[0]);
        fputs(",\"to\":", stdout);
        jstr(stdout, argv[1]);
        fputs("}\n", stdout);
    } else {
        printf("transferred owner: '%s' -> '%s'\n", argv[0], argv[1]);
    }
    face_book_free(b);
    return 0;
}

static void face_help(FILE *f) {
    fputs(
        "usage: kepler face [list|enroll|identify|forget|role|transfer]\n"
        "\n"
        "  list [--json]                  enrolled faces, roles and prints\n"
        "  enroll NAME IMAGE [--role owner|member|guest]\n"
        "                                 add an SFace print (private, 0600)\n"
        "  identify IMAGE [--threshold F] [--margin F]\n"
        "                                 match the largest face in IMAGE\n"
        "  forget NAME                    delete every print of NAME\n"
        "  role NAME ROLE                 set owner, member or guest\n"
        "  transfer FROM TO               hand the owner role to another face\n"
        "  help                           this text\n"
        "\n"
        "The book lives in ~/.local/share/kepler/faces/reference.json\n"
        "(KEPLER_FACE_PROFILE overrides it). Embeddings are never printed;\n"
        "a face match is a presence hint, not authorisation. --json is\n"
        "honoured by all subcommands.\n",
        f);
}

static int sync_person_store(int rc) {
    if (rc == 0) {
        char err[256] = "";
        (void)person_store_sync(err, sizeof err);
    }
    return rc;
}

int face_cmd(int argc, char **argv, int json) {
    const char *sub = argc > 0 ? argv[0] : NULL;
    if (!sub || !strcmp(sub, "list") || !strcmp(sub, "ls"))
        return list_cmd(argc > 0 ? argc - 1 : 0, argc > 0 ? argv + 1 : NULL,
                        json);
    if (!strcmp(sub, "enroll") || !strcmp(sub, "add-face"))
        return sync_person_store(enroll_cmd(argc - 1, argv + 1, json));
    if (!strcmp(sub, "identify") || !strcmp(sub, "who"))
        return identify_cmd(argc - 1, argv + 1, json);
    if (!strcmp(sub, "forget"))
        return sync_person_store(forget_cmd(argc - 1, argv + 1, json));
    if (!strcmp(sub, "role"))
        return sync_person_store(role_cmd(argc - 1, argv + 1, json));
    if (!strcmp(sub, "transfer"))
        return sync_person_store(transfer_cmd(argc - 1, argv + 1, json));
    if (!strcmp(sub, "help") || !strcmp(sub, "--help") || !strcmp(sub, "-h")) {
        face_help(stdout);
        return 0;
    }
    if (sub[0] == '-') {
        fprintf(stderr, "kepler face: unknown option %s\n", sub);
        face_help(stderr);
        return 1;
    }
    fprintf(stderr, "kepler face: unknown subcommand '%s'\n", sub);
    face_help(stderr);
    return 1;
}
