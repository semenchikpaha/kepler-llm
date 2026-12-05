// test_ops.c — validate the device helper kernels against scalar references.
#include "gpu.h"
#include "gpu_ops.h"
#include "qfmt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

static float frand(void) { return (float)(rand() % 2000 - 1000) / 500.0f; }
static double maxerr(const float *a, const float *b, int n) {
    double m = 0;
    for (int i = 0; i < n; i++) { double d = fabs((double)a[i] - b[i]); if (d > m) m = d; }
    return m;
}
static int fails;

#define CHECK(name, a, b, n, tol) do { \
    double e = maxerr((a), (b), (n)); \
    int ok = e <= (tol); \
    printf("%-16s max|err|=%.3e %s\n", name, e, ok ? "OK" : "FAIL"); \
    if (!ok) fails++; \
} while (0)

static unsigned long long alloc_dev(size_t n, const float *src) {
    unsigned long long p = 0;
    if (gpu_ops_alloc(n * 4, &p)) { fprintf(stderr, "alloc: %s\n", gpu_last_error()); exit(1); }
    if (src) gpu_mem_h2d(p, src, n * 4);
    return p;
}
static void get_dev(unsigned long long p, float *dst, size_t n) { gpu_mem_d2h(dst, p, n * 4); }

int main(void) {
    if (gpu_init()) { fprintf(stderr, "gpu_init: %s\n", gpu_last_error()); return 1; }
    if (gpu_ops_init()) { fprintf(stderr, "gpu_ops_init: %s\n", gpu_last_error()); return 1; }
    srand(1234);

    // ---- rmsnorm_w
    {
        int n = 1024; float x[1024], w[1024], ref[1024], got[1024];
        for (int i = 0; i < n; i++) { x[i] = frand(); w[i] = frand() * 0.1f; }
        unsigned long long dx = alloc_dev(n, x), dw = alloc_dev(n, w), dob = alloc_dev(n, NULL);
        if (gpu_ops_rmsnorm(dx, dw, dob, n, 1e-6f)) { printf("rmsnorm launch: %s\n", gpu_last_error()); fails++; }
        get_dev(dob, got, n);
        double ss = 0; for (int i = 0; i < n; i++) ss += (double)x[i] * x[i];
        float inv = 1.0f / sqrtf((float)(ss / n) + 1e-6f);
        for (int i = 0; i < n; i++) ref[i] = x[i] * inv * w[i];
        CHECK("rmsnorm_w", ref, got, n, 2e-4);
    }
    // ---- conv_silu
    {
        int cd = 512; float hist[3 * 512], xin[512], w[4 * 512], ref[512], got[512], hist2[3 * 512];
        for (int i = 0; i < 3 * cd; i++) hist[i] = frand();
        for (int i = 0; i < cd; i++) xin[i] = frand();
        for (int c = 0; c < cd; c++) for (int k = 0; k < 4; k++) w[c * 4 + k] = frand() * 0.1f;
        memcpy(hist2, hist, sizeof hist);
        unsigned long long dO = alloc_dev(cd, NULL), dX = alloc_dev(cd, xin), dW = alloc_dev(4 * cd, w), dH = alloc_dev(3 * cd, hist);
        if (gpu_ops_conv_silu(dO, dX, dW, dH, cd)) { printf("conv launch: %s\n", gpu_last_error()); fails++; }
        get_dev(dO, got, cd); get_dev(dH, hist2, 3 * cd);
        for (int c = 0; c < cd; c++) {
            float v = hist[c] * w[c * 4 + 0] + hist[cd + c] * w[c * 4 + 1] + hist[2 * cd + c] * w[c * 4 + 2] + xin[c] * w[c * 4 + 3];
            ref[c] = v / (1.0f + expf(-v));
        }
        CHECK("conv_silu out", ref, got, cd, 2e-4);
        float href[3 * 512];
        for (int c = 0; c < cd; c++) { href[c] = hist[cd + c]; href[cd + c] = hist[2 * cd + c]; href[2 * cd + c] = xin[c]; }
        CHECK("conv_silu hist", href, hist2, 3 * cd, 2e-4);
    }
    // ---- gdn_prep
    {
        int m = 16, k = 1024; static float wa[16 * 1024], wb[16 * 1024], x[1024], dt[16], sa[16];
        for (int i = 0; i < m * k; i++) { wa[i] = frand() * 0.05f; wb[i] = frand() * 0.05f; }
        for (int i = 0; i < k; i++) x[i] = frand();
        for (int i = 0; i < m; i++) { dt[i] = frand(); sa[i] = -fabsf(frand()); }
        float rd[16], rb[16], gd[16], gb[16];
        unsigned long long dwa = alloc_dev(m * k, wa), dwb = alloc_dev(m * k, wb), dx = alloc_dev(k, x);
        unsigned long long ddt = alloc_dev(m, dt), dsa = alloc_dev(m, sa);
        unsigned long long ddec = alloc_dev(m, NULL), dbt = alloc_dev(m, NULL);
        if (gpu_ops_gdn_prep(dwa, dwb, dx, ddt, dsa, ddec, dbt, m, k)) { printf("prep launch: %s\n", gpu_last_error()); fails++; }
        get_dev(ddec, gd, m); get_dev(dbt, gb, m);
        for (int hh = 0; hh < m; hh++) {
            double a = 0, b = 0;
            for (int i = 0; i < k; i++) { a += (double)wa[hh * k + i] * x[i]; b += (double)wb[hh * k + i] * x[i]; }
            float al = (float)a + dt[hh];
            float sp = al > 20.0f ? al : log1pf(expf(al));
            rd[hh] = expf(sp * sa[hh]);
            rb[hh] = 1.0f / (1.0f + expf(-(float)b));
        }
        CHECK("gdn_prep decay", rd, gd, m, 1e-3);
        CHECK("gdn_prep beta", rb, gb, m, 2e-4);
    }
    // ---- gated_rmsnorm
    {
        int nh = 16, hd = 128; static float o[16 * 128], z[16 * 128], w[128], ref[16 * 128], got[16 * 128];
        for (int i = 0; i < nh * hd; i++) { o[i] = frand(); z[i] = frand(); }
        for (int i = 0; i < hd; i++) w[i] = frand() * 0.1f;
        unsigned long long dO = alloc_dev(nh * hd, o), dZ = alloc_dev(nh * hd, z), dW = alloc_dev(hd, w);
        if (gpu_ops_gated_rmsnorm(dO, dZ, dW, nh, hd, 1e-6f)) { printf("grms launch: %s\n", gpu_last_error()); fails++; }
        get_dev(dO, got, nh * hd);
        for (int hh = 0; hh < nh; hh++) {
            double ss = 0;
            for (int i = 0; i < hd; i++) ss += (double)o[hh * hd + i] * o[hh * hd + i];
            float inv = 1.0f / sqrtf((float)(ss / hd) + 1e-6f);
            for (int i = 0; i < hd; i++) {
                float zz = z[hh * hd + i];
                ref[hh * hd + i] = o[hh * hd + i] * inv * w[i] * (zz / (1.0f + expf(-zz)));
            }
        }
        CHECK("gated_rmsnorm", ref, got, nh * hd, 2e-4);
    }
    // ---- silu_mul + add
    {
        int n = 1000; float fg[1000], fu[1000], ref[1000], got[1000];
        for (int i = 0; i < n; i++) { fg[i] = frand(); fu[i] = frand(); }
        unsigned long long dF = alloc_dev(n, fg), dU = alloc_dev(n, fu);
        if (gpu_ops_silu_mul(dF, dU, n)) { printf("smul launch: %s\n", gpu_last_error()); fails++; }
        get_dev(dF, got, n);
        for (int i = 0; i < n; i++) ref[i] = fg[i] / (1.0f + expf(-fg[i])) * fu[i];
        CHECK("silu_mul", ref, got, n, 2e-4);

        float a[1000], b[1000], r2[1000], g2[1000];
        for (int i = 0; i < n; i++) { a[i] = frand(); b[i] = frand(); r2[i] = a[i] + b[i]; }
        unsigned long long dA = alloc_dev(n, a), dB = alloc_dev(n, b), dD = alloc_dev(n, NULL);
        if (gpu_ops_add(dD, dA, dB, n)) { printf("add launch: %s\n", gpu_last_error()); fails++; }
        get_dev(dD, g2, n);
        CHECK("vadd", r2, g2, n, 1e-6);
    }
    // ---- l2norm
    {
        int nh = 16, kd = 128; float x[16 * 128], ref[16 * 128], got[16 * 128];
        for (int i = 0; i < nh * kd; i++) x[i] = frand();
        memcpy(ref, x, sizeof x);
        unsigned long long dX = alloc_dev(nh * kd, x);
        if (gpu_ops_l2norm(dX, kd, nh, 1e-6f)) { printf("l2 launch: %s\n", gpu_last_error()); fails++; }
        get_dev(dX, got, nh * kd);
        for (int hh = 0; hh < nh; hh++) {
            double ss = 0;
            for (int i = 0; i < kd; i++) ss += (double)ref[hh * kd + i] * ref[hh * kd + i];
            float inv = 1.0f / sqrtf((float)ss + 1e-6f);
            for (int i = 0; i < kd; i++) ref[hh * kd + i] *= inv;
        }
        CHECK("l2norm", ref, got, nh * kd, 2e-4);
    }

    // ---- argmax (includes ties and a length not divisible by 1024)
    {
        int n = 248320;
        float *x = malloc((size_t)n * 4);
        for (int i = 0; i < n; i++) x[i] = frand();
        x[123457] = 9.5f;              // unique maximum near the tail
        unsigned long long dx = alloc_dev(n, x), dv = 0, di = 0;
        gpu_ops_alloc(4, &dv); gpu_ops_alloc(4, &di);
        if (gpu_ops_argmax(dx, dv, di, n)) { printf("argmax launch: %s\n", gpu_last_error()); fails++; }
    if (gpu_ops_argmax(dx, dv, di, n)) { printf("argmax launch: %s\n", gpu_last_error()); fails++; }  // drop the first after module load
        float gv = 0; unsigned gi = 0;
        gpu_mem_d2h(&gv, dv, 4); gpu_mem_d2h(&gi, di, 4);
        int ri = 0; for (int i = 1; i < n; i++) if (x[i] > x[ri]) ri = i;
        int ok = (gi == (unsigned)ri) && fabsf(gv - x[ri]) < 1e-6f;
        printf("%-16s idx=%u (want %d) %s\n", "argmax", gi, ri, ok ? "OK" : "FAIL");
        if (!ok) fails++;

        for (int i = 0; i < n; i++) x[i] = -2.0f;
        x[7] = 3.0f; x[70000] = 3.0f;  // tie must resolve to the lower index
        gpu_mem_h2d(dx, x, (size_t)n * 4);
        gpu_ops_argmax(dx, dv, di, n);
        gpu_mem_d2h(&gi, di, 4);
        ok = (gi == 7);
        printf("%-16s idx=%u (want 7) %s\n", "argmax tie", gi, ok ? "OK" : "FAIL");
        if (!ok) fails++;
        free(x);
    }

    // ---- qf_requant_q4: the opt-in LM-head diet must pack/unpack within a
    // 4-bit block step. This is a CPU-side format check, no GPU needed.
    {
        enum { M = 5, K = 128 };
        QTensor src; memset(&src, 0, sizeof src);
        src.fmt = QF_F32; src.M = M; src.K = K;
        src.Mp = (M + QF_PAD - 1) / QF_PAD * QF_PAD;
        src.nb = K / 32;
        src.f32 = calloc((size_t)src.Mp * K, 4);
        for (int r = 0; r < src.M; r++)
            for (int i = 0; i < K; i++) src.f32[(size_t)r * K + i] = frand() * 3.0f;
        QTensor q4; memset(&q4, 0, sizeof q4);
        int ok = qf_requant_q4(&q4, &src) == 0;
        double e = 0;
        float a[K], b[K];
        for (int r = 0; r < M && ok; r++) {
            qf_row_f32(&src, r, a);
            qf_row_f32(&q4, r, b);
            for (int i = 0; i < K; i++) { double d = fabs((double)a[i] - b[i]); if (d > e) e = d; }
        }
        // Inputs are in [-6, 6], so one 4-bit step is at most 6/8 = 0.75.
        printf("%-16s max|err|=%.4f %s\n", "requant q4", e, (ok && e < 1.0) ? "OK" : "FAIL");
        if (!ok || e >= 1.0) fails++;
        qf_free(&q4); free(src.f32);
    }

    printf("%s\n", fails ? "FAILURES" : "all ops OK");
    return fails ? 1 : 0;
}
