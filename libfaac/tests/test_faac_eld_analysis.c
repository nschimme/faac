/*
 * ELD library-analysis perfect-reconstruction test.
 *
 * EldAnalysisFrame (libfaac/eld_filterbank.c) plus the reference synthesis must
 * be a perfect-reconstruction pair: in steady state the synthesized signal is
 * the input up to a best-fit gain, to float precision. This complements
 * test_faac_eld_filterbank_pr, which shows the synthesis is NOT paraunitary
 * (so the analysis is not the synthesis transpose); the paper's Section 3
 * analysis -- reversed-synthesis-window analysis window, pre-emphasis
 * difference, sign flips, ELD MDCT, reversal, sign flips -- is the correct
 * inverse.
 *
 * The synthesis below is a faithful port of the FFmpeg reference decoder's
 * imdct_and_windowing_eld, shared as the validation reference. Framing offset
 * A and comparison delay D are the PR-verified pair (A = -512, D = 640).
 */
#include <stdio.h>
#include <math.h>
#include <string.h>

#include "eld_filterbank.h"
#include "eld_ref_windows.h"
#include "../../tests/ftest.h"

#define N    512
#define N2   (N / 2)
#define N4   (N / 4)
#define WIN  (4 * N - N4)   /* 1920 synthesis-window samples */
#define KF   16             /* frames analyzed/synthesized */

static const float *const win = eld_ref_window_512;

/* Half-length conventional IMDCT (FFmpeg av_tx convention, len = N). The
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

/* Signed-permutation prereorder (in place), verbatim from the decoder. */
static void prereorder(float *restrict p)
{
    int i;
    for (i = 0; i < N2; i += 2) {
        float t =  p[i];      p[i]      = -p[N - 1 - i];  p[N - 1 - i] = t;
        t = -p[i + 1];        p[i + 1]  =  p[N - 2 - i];  p[N - 2 - i] = t;
    }
}

/* Sign flip: negate even indices (self-adjoint). */
static void signflip(float *restrict b)
{
    int i;
    for (i = 0; i < N; i += 2) b[i] = -b[i];
}

/* Overlap-add: current block buf and three history blocks saved -> out. */
static void ola_add(const float *restrict buf, const float *restrict saved,
                    float *restrict out)
{
    int i;
    for (i = N4; i < N2; i++) {
        out[i - N4] =  buf[N2 - 1 - i]       * win[i - N4]
                     + saved[i + N2]         * win[i + N - N4]
                     - saved[N + N2 - 1 - i]* win[i + 2 * N - N4]
                     - saved[2 * N + N2 + i]* win[i + 3 * N - N4];
    }
    for (i = 0; i < N2; i++) {
        out[N4 + i] =  buf[i]                 * win[i + N2 - N4]
                     - saved[N - 1 - i]       * win[i + N2 + N - N4]
                     - saved[N + i]           * win[i + N2 + 2 * N - N4]
                     + saved[2 * N + N - 1 - i]* win[i + N2 + 3 * N - N4];
    }
    for (i = 0; i < N4; i++) {
        out[N2 + N4 + i] =  buf[i + N2]         * win[i + N - N4]
                          - saved[N2 - 1 - i]   * win[i + 2 * N - N4]
                          - saved[N + N2 + i]   * win[i + 3 * N - N4];
    }
}

/* One synthesis frame: coefficients X -> out, given the previous three IMDCT
 * blocks in saved. */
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

#define A  (-512)   /* analysis-frame start offset from k*N (PR-verified) */
#define D  640      /* comparison delay: out[k] vs x[k*N + D] (PR-verified) */
#define INL ((KF + 16) * N)

int main(void)
{
    static float x[INL];
    static float in[ELD_WINDOW_LEN];
    static float coef[KF][N], out[KF][N];
    uint32_t seed = 20261213;
    int k, i;
    double num = 0.0, den = 0.0, resid = 0.0, g, rel;

    EldFilterBankTablesInit();

    for (i = 0; i < INL; i++)
        x[i] = ft_rand(&seed) / 2147483648.0 - 1.0;

    for (k = 0; k < KF; k++) {
        int base = k * N + A;
        for (i = 0; i < ELD_WINDOW_LEN; i++) {
            int pos = base + i;
            in[i] = (pos >= 0 && pos < INL) ? x[pos] : 0.0f;
        }
        EldAnalysisFrame(in, coef[k]);
    }

    synthesize(coef, out);

    /* Best-fit gain over steady state, then relative residual. */
    for (k = 3; k <= KF - 4; k++)
        for (i = 0; i < N; i++) {
            int pos = k * N + D + i;
            float xv = (pos >= 0 && pos < INL) ? x[pos] : 0.0f;
            num += out[k][i] * xv;
            den += (double)xv * xv;
        }
    g = num / den;
    for (k = 3; k <= KF - 4; k++)
        for (i = 0; i < N; i++) {
            int pos = k * N + D + i;
            float xv = (pos >= 0 && pos < INL) ? x[pos] : 0.0f;
            double d = out[k][i] - g * xv;
            resid += d * d;
        }
    rel = sqrt(resid / den);
    printf("ELD analysis PR: gain g = %.9g  relative residual = %.3e\n", g, rel);
    printf("  (gain ~ +512 at synthesis scale 1.0; residual ~ float precision)\n");
    FT_CHECK(fabs(g - 512.0) < 1.0);
    FT_CHECK(rel < 1e-3);

    return ft_done();
}