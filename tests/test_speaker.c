// test_speaker — CAM++ embedding utilities: cosine, average-linkage clustering
// and reference matching. The ONNX graph itself is covered by test_onnx_exec;
// here we check the vector math used for diarization.
#include "speaker.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails;

static void check(int cond, const char *what) {
    printf("%-60s %s\n", what, cond ? "OK" : "FAIL");
    if (!cond) fails++;
}

int main(void) {
    float a[3] = { 1, 0, 0 };
    float b[3] = { 0, 1, 0 };
    float c[3] = { 2, 0, 0 };
    check(fabsf(speaker_cosine(a, a, 3) - 1.0f) < 1e-6f,
          "cosine: identical vectors are 1");
    check(fabsf(speaker_cosine(a, b, 3)) < 1e-6f,
          "cosine: orthogonal vectors are 0");
    check(fabsf(speaker_cosine(a, c, 3) - 1.0f) < 1e-6f,
          "cosine: scales are normalised away");
    float z[3] = { 0, 0, 0 };
    check(speaker_cosine(a, z, 3) == 0.0f, "cosine: zero vector is safe");

    // Two speakers in 4-D: each pair of vectors is close, the groups are far.
    float v[16] = {
        1, 0, 0, 0,  0.99f, 0.14f, 0, 0,
        0, 1, 0, 0,  0.14f, 0.99f, 0, 0,
    };
    int labels[4] = { -1, -1, -1, -1 };
    int n = speaker_cluster(v, 4, 4, 0.5f, 0, labels);
    check(n == 2 && labels[0] == labels[1] && labels[2] == labels[3] &&
          labels[0] != labels[2],
          "cluster: two close pairs form two speakers");

    // Average linkage: a midpoint does not glue two orthogonal speakers.
    float m[9] = {
        1, 0, 0,
        0, 1, 0,
        0.7071f, 0.7071f, 0,
    };
    int ml[3] = { 0 };
    int nm = speaker_cluster(m, 3, 3, 0.6f, 0, ml);
    check(nm == 2, "cluster: average linkage threshold splits midpoint");

    // A forced count stops merging at the requested number of clusters.
    int mf[3] = { 0 };
    int nf = speaker_cluster(m, 3, 3, -1.0f, 2, mf);
    check(nf == 2, "cluster: count caps the number of clusters");

    float refs[6] = { 1, 0, 0, 0, 1, 0 };
    float probes[9] = {
        0.98f, 0.2f, 0,     // ref 1, clear margin
        0.7f, 0.714f, 0,    // too close to call (margin < 0.05)
        0.2f, 0.1f, 0.97f,  // below threshold
    };
    int ids[3] = { -1, -1, -1 };
    speaker_identify(probes, 3, 3, refs, 2, 0.6f, 0.05f, ids);
    check(ids[0] == 1 && ids[1] == 0 && ids[2] == 0,
          "identify: threshold and runner-up margin are enforced");

    printf(fails ? "test_speaker: %d failure(s)\n" : "test_speaker: all checks passed\n",
           fails);
    return fails ? 1 : 0;
}
