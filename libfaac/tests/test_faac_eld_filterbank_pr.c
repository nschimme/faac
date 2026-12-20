/*
 * ELD filterbank harness: synthesis reference + paraunitary (non-)check.
 *
 * The synthesis is a faithful port of the FFmpeg reference decoder's
 * imdct_and_windowing_eld (signed-permutation prereorder, half-length
 * conventional IMDCT, sign flip, 4-term windowed overlap-add), which itself
 * cites Chivukula/Reznik/Devarajan, "Efficient algorithms for MPEG-4 AAC-ELD,
 * AAC-LD and AAC-LC filterbanks", ICALIP 2008.
 *
 * Phase 2b finding (locked in by the checks below): the synthesis is NOT
 * paraunitary, so the encoder analysis is NOT the transpose of the synthesis.
 * The adjoint identity <Sx,y> == <x,S^T y> holds (S^T is computed correctly),
 * but S(S^T y) is far from g*y. The ELD low-delay analysis is a different
 * operator -- the paper's Section 3 algorithm (pre-emphasis difference
 * z(n)-z(n-N), sign flips, MDCT, reversal, sign flips) -- and must be used
 * for the encoder instead.
 *
 * This is a math/validation harness, not shipped encoder code. The window
 * tables are extracted facts (see eld_ref_windows.h).
 */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "eld_ref_windows.h"
#include "../../tests/ftest.h"

#define N    512
#define N2   (N / 2)
#define N4   (N / 4)
/* Window length 4n - n/4 = 1920 for n = 512. */
#define WIN  (4 * N - N4)

static const float *const win = eld_ref_window_512;

/* Half-length conventional IMDCT (FFmpeg av_tx convention, len = N):
 * N spectral coefficients -> N time samples (the "middle half" of the 2N
 * full IMDCT). scale is applied to the output, matching the decoder. The
 * overall sign is calibrated against the real decoders' output (fdkdec and
 * FFmpeg agree on the reconstructed polarity of a known stream); the naive
 * textbook transcription of this formula carries the opposite global sign. */
static void imdct(const float *restrict src, float *restrict dst, double scale)
{
    const double phase = M_PI / (4.0 * N);
    int i, j;
    for (i = 0; i < N2; i++) {
        const double id = phase * (2 * N - 2 * i - 1);
        const double iu = phase * (3 * N + 2 * i + 1);
        double sd = 0.0, su = 0.0;
        for (j = 0; j < N; j++) {
            const double a = 2 * j + 1;
            sd += cos(a * id) * src[j];
            su += cos(a * iu) * src[j];
        }
        dst[i]        = -scale * sd;
        dst[i + N2]   =  scale * su;
    }
}

/* Adjoint of imdct(): N time samples -> N spectral coefficients. */
static void imdct_T(const float *restrict src, float *restrict dst, double scale)
{
    const double phase = M_PI / (4.0 * N);
    int i, j;
    for (j = 0; j < N; j++) {
        double sum = 0.0;
        const double a = 2 * j + 1;
        for (i = 0; i < N2; i++) {
            sum -= cos(a * phase * (2 * N - 2 * i - 1)) * src[i];
            sum += cos(a * phase * (3 * N + 2 * i + 1)) * src[i + N2];
        }
        dst[j] = scale * sum;
    }
}

/* Signed-permutation prereorder (in place), verbatim from the decoder. */
static void prereorder(float *restrict p)
{
    int i;
    for (i = 0; i < N2; i += 2) {
        float t =  p[i];      p[i]      = -p[N - 1 - i];  p[N - 1 - i] = t;
        t = -p[i + 1];        p[i + 1]  =  p[N - 2 - i];  p[N - 2 - i] = t;
    }
}

/* Adjoint of prereorder. PR is an orthogonal signed permutation with
 * PR^2 = -I, so PR^T = PR^{-1} = -PR: apply prereorder, then negate. */
static void postreorder(float *restrict p)
{
    int i;
    prereorder(p);
    for (i = 0; i < N; i++) p[i] = -p[i];
}

/* Sign flip: negate even indices (self-adjoint). */
static void signflip(float *restrict b)
{
    int i;
    for (i = 0; i < N; i += 2) b[i] = -b[i];
}

/* Overlap-add: current block buf and three history blocks saved (=[buf_{k-1},
 * buf_{k-2}, buf_{k-3}]) -> out. Mirrors the decoder's three loops. */
static void ola_add(const float *restrict buf, const float *restrict saved,
                    float *restrict out)
{
    int i;

    /* Loop 1: out[0 .. N4-1] */
    for (i = N4; i < N2; i++) {
        out[i - N4] =  buf[N2 - 1 - i]      * win[i - N4]
                     + saved[i + N2]        * win[i + N - N4]
                     - saved[N + N2 - 1 - i]* win[i + 2 * N - N4]
                     - saved[2 * N + N2 + i]* win[i + 3 * N - N4];
    }
    /* Loop 2: out[N4 .. N2-1] */
    for (i = 0; i < N2; i++) {
        out[N4 + i] =  buf[i]              * win[i + N2 - N4]
                     - saved[N - 1 - i]    * win[i + N2 + N - N4]
                     - saved[N + i]        * win[i + N2 + 2 * N - N4]
                     + saved[2 * N + N - 1 - i]* win[i + N2 + 3 * N - N4];
    }
    /* Loop 3: out[N2+N4 .. N-1] */
    for (i = 0; i < N4; i++) {
        out[N2 + N4 + i] =  buf[i + N2]        * win[i + N - N4]
                          - saved[N2 - 1 - i]  * win[i + 2 * N - N4]
                          - saved[N + N2 + i]  * win[i + 3 * N - N4];
    }
}

/* One synthesis frame: coefficients X -> out, given the previous three IMDCT
 * blocks in saved (= [buf_{k-1}, buf_{k-2}, buf_{k-3}]). */
static void synth_frame(const float *restrict X, const float *restrict saved,
                        float *restrict buf, float *restrict out)
{
    float p[N];
    memcpy(p, X, sizeof(p));
    prereorder(p);
    imdct(p, buf, 1.0);
    signflip(buf);
    ola_add(buf, saved, out);
}

/* Adjoint of the overlap-add: scatter one frame's output samples out[0..N-1]
 * back into the four coefficient blocks it touched. dst points at buf'_k;
 * dst[-N], dst[-2N], dst[-3N] are buf'_{k-1}, buf'_{k-2}, buf'_{k-3} (the
 * blocks are contiguous, one N apart). Within-block indices are in [0,N);
 * blocks older than the buffer start are skipped (k < lag). Each term mirrors
 * a synthesis loop term with the same window value and sign. */
static void ola_T(const float *restrict out, float *restrict dst, int k)
{
    int i;
    float v;
    /* Loop 1: out[i-N4], i in [N4,N2) */
    for (i = N4; i < N2; i++) {
        v = out[i - N4];
        dst[N2 - 1 - i]        +=  win[i - N4]       * v;                 /* buf_k */
        if (k >= 1) dst[-N     + (i + N2)]      +=  win[i + N - N4]   * v; /* buf_{k-1} */
        if (k >= 2) dst[-2 * N + (N2 - 1 - i)]  += -win[i + 2 * N - N4] * v; /* buf_{k-2} */
        if (k >= 3) dst[-3 * N + (N2 + i)]      += -win[i + 3 * N - N4] * v; /* buf_{k-3} */
    }
    /* Loop 2: out[N4+i], i in [0,N2) */
    for (i = 0; i < N2; i++) {
        v = out[N4 + i];
        dst[i]                 +=  win[i + N2 - N4]   * v;                /* buf_k */
        if (k >= 1) dst[-N     + (N - 1 - i)]  += -win[i + N2 + N - N4]   * v;
        if (k >= 2) dst[-2 * N + i]            += -win[i + N2 + 2 * N - N4]* v;
        if (k >= 3) dst[-3 * N + (N - 1 - i)]  +=  win[i + N2 + 3 * N - N4]* v;
    }
    /* Loop 3: out[N2+N4+i], i in [0,N4) */
    for (i = 0; i < N4; i++) {
        v = out[N2 + N4 + i];
        dst[i + N2]            +=  win[i + N - N4]   * v;                 /* buf_k */
        if (k >= 1) dst[-N     + (N2 - 1 - i)] += -win[i + 2 * N - N4]   * v;
        if (k >= 2) dst[-2 * N + (N2 + i)]     += -win[i + 3 * N - N4]   * v;
    }
}

#define KF 12   /* frames */

/* Analysis = transpose of synthesis: OLA^T scatter, then per frame
 * signflip (SF^T=SF), IMDCT^T, postreorder (PR^T=-PR). */
static void analyze(const float out[][N], float coef[][N])
{
    static float bufp[KF][N];
    int k, j;
    memset(bufp, 0, sizeof(bufp));
    for (k = 0; k < KF; k++)
        ola_T(out[k], bufp[k], k);
    for (j = 0; j < KF; j++) {
        float p[N], q[N];
        memcpy(p, bufp[j], sizeof(p));
        signflip(p);
        imdct_T(p, q, 1.0);   /* imdct_T is not in-place safe: it reads all of
                               * src while writing dst, so src must differ from dst */
        postreorder(q);
        memcpy(coef[j], q, sizeof(q));
    }
}

/* Synthesis: coefficients -> output samples, with 3-block history. */
static void synthesize(const float coef[][N], float out[][N])
{
    static float saved[3 * N];
    static float buf[N];
    int k;
    memset(saved, 0, sizeof(saved));
    for (k = 0; k < KF; k++) {
        synth_frame(coef[k], saved, buf, out[k]);
        memmove(saved + N, saved, 2 * N * sizeof(float));
        memcpy(saved, buf, N * sizeof(float));
    }
}

int main(void)
{
    static float x[KF][N], ys[KF][N];   /* random coefficients, their synthesis */
    static float y[KF][N], xt[KF][N];   /* random outputs, their analysis */
    static float coef[KF][N], outp[KF][N];
    uint32_t seed = 12345;
    int k, i;
    double lhs = 0.0, rhs = 0.0;

    for (k = 0; k < KF; k++)
        for (i = 0; i < N; i++) {
            x[k][i] = ft_rand(&seed) / 2147483648.0 - 1.0;
            y[k][i] = ft_rand(&seed) / 2147483648.0 - 1.0;
        }

    /* --- component adjoint checks (isolate any bug) --- */
    {
        static float a[N], b[N], ia[N], ib[N];
        double l1 = 0.0, l2 = 0.0;
        for (i = 0; i < N; i++) {
            a[i] = ft_rand(&seed) / 2147483648.0 - 1.0;
            b[i] = ft_rand(&seed) / 2147483648.0 - 1.0;
        }
        imdct(a, ia, 1.0);
        imdct_T(b, ib, 1.0);
        for (i = 0; i < N; i++) { l1 += ia[i] * b[i]; l2 += a[i] * ib[i]; }
        printf("imdct adjoint: <imdct(a),b> = %.9g  <a,imdct_T(b)> = %.9g\n", l1, l2);
        FT_CHECK(fabs(l1 - l2) <= 1e-6 * (fabs(l1) + fabs(l2) + 1.0));
    }
    {
        static float v[N], w[N];
        double d = 0.0;
        for (i = 0; i < N; i++) v[i] = ft_rand(&seed) / 2147483648.0 - 1.0;
        memcpy(w, v, sizeof(w));
        prereorder(w);
        postreorder(w);
        for (i = 0; i < N; i++) d += (w[i] - v[i]) * (w[i] - v[i]);
        printf("postreorder(prereorder(v)) residual = %.3e\n", sqrt(d));
        FT_CHECK(sqrt(d) < 1e-6);
    }
    /* OLA adjoint, single frame with zero history: out = A0*buf (saved=0),
     * bp = A0^T*ot (k=0 -> lag-0 scatter only). Must have <A0*buf,ot> == <buf,A0^T ot>. */
    {
        static float buf[N], savedz[3 * N], outv[N], ot[N], bp[N];
        double l1 = 0.0, l2 = 0.0;
        for (i = 0; i < N; i++) {
            buf[i] = ft_rand(&seed) / 2147483648.0 - 1.0;
            ot[i]  = ft_rand(&seed) / 2147483648.0 - 1.0;
        }
        memset(savedz, 0, sizeof(savedz));
        ola_add(buf, savedz, outv);
        memset(bp, 0, sizeof(bp));
        ola_T(ot, bp, 0);
        for (i = 0; i < N; i++) { l1 += outv[i] * ot[i]; l2 += buf[i] * bp[i]; }
        printf("ola adjoint (k=0): <OLA(buf),ot> = %.9g  <buf,A0^T ot> = %.9g\n", l1, l2);
        FT_CHECK(fabs(l1 - l2) <= 1e-6 * (fabs(l1) + fabs(l2) + 1.0));
    }

    /* Adjoint identity <S x, y> == <x, S^T y>: holds iff S^T is the true
     * adjoint of S (no implementation bug), independent of orthogonality. */
    synthesize(x, ys);
    analyze(y, xt);
    for (k = 0; k < KF; k++)
        for (i = 0; i < N; i++) {
            lhs += ys[k][i] * y[k][i];
            rhs += x[k][i] * xt[k][i];
        }
    printf("adjoint: <Sx,y> = %.9g  <x,S^T y> = %.9g\n", lhs, rhs);
    FT_CHECK(fabs(lhs - rhs) <= 1e-5 * (fabs(lhs) + fabs(rhs) + 1.0));

    /* The synthesis is NOT paraunitary: S(S^T y) is far from g*y in steady
     * state. This is the key Phase 2b finding -- the ELD low-delay analysis
     * (paper Section 3: pre-emphasis difference + sign flips + MDCT + reversal)
     * is a different operator, not the transpose of this synthesis. Assert the
     * residual stays large to lock the finding in; the encoder analysis must
     * NOT be synthesis^T. */
    analyze(y, coef);
    synthesize(coef, outp);
    {
        double ref = 0.0, scale_est = 0.0, g, resid = 0.0, rel;
        for (k = 3; k <= KF - 4; k++)
            for (i = 0; i < N; i++) {
                ref += y[k][i] * y[k][i];
                scale_est += outp[k][i] * y[k][i];
            }
        g = scale_est / ref;
        for (k = 3; k <= KF - 4; k++)
            for (i = 0; i < N; i++) {
                double d = outp[k][i] - g * y[k][i];
                resid += d * d;
            }
        rel = sqrt(resid / ref);
        printf("paraunitary check: gain g = %.9g  relative residual = %.3e "
               "(large => synthesis NOT paraunitary => analysis != synthesis^T)\n",
               g, rel);
        FT_CHECK(rel > 1.0);
    }

    return ft_done();
}