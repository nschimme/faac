/*
 * ELD 480-frame analysis direct-sum test (built with -Dencoder-eld-480).
 *
 * EldAnalysisFrame480 (libfaac/eld_filterbank.c) must reproduce the paper's
 * Section 3 analysis at the 960-point analysis length: windowed pre-emphasis
 * difference with even-index negation (N/4 = 240 is even), the MDCT with
 * p0 = N/4 + 1/2 and scale 2, output reversal, and odd-index negation (N/2 =
 * 480 is even). The reference below is the brute-force double-precision sum
 * over the time-reversed reference synthesis window (eld_ref_window_480);
 * agreement to float precision validates the packing, the 15x32 prime-factor
 * FFT and the 960-point tables together.
 */
#include <stdio.h>
#include <math.h>
#include <string.h>

#include "eld_filterbank.h"
#include "fft.h"
#include "eld_ref_windows.h"
#include "../../tests/ftest.h"

#define NA  ELD480_ANALYSIS_LEN   /* 960 */
#define N   ELD480_FRAME_LEN      /* 480 */
#define WIN ELD480_WINDOW_LEN     /* 1920 */
#define KF  4

/* Analysis-window sample at an offset from the frame start: the reference
 * synthesis window reversed, zero past the active head. */
static double wv(int off)
{
    return off < ELD480_WINDOW_ACTIVE
         ? eld_ref_window_480[ELD480_WINDOW_ACTIVE - 1 - off]
         : 0.0;
}

int main(void)
{
    static float x[WIN + KF * N];
    static float in[WIN];
    static float coef[N];
    uint32_t seed = 20261214;
    int k, i, n;
    double worst = 0.0, scale = 0.0;

    fft_init();
    EldFilterBankTablesInit();

    for (i = 0; i < (int)(sizeof(x) / sizeof(x[0])); i++)
        x[i] = ft_rand(&seed) / 2147483648.0 - 1.0;

    for (k = 0; k < KF; k++) {
        int base = k * N;
        for (i = 0; i < WIN; i++)
            in[i] = x[base + i];
        EldAnalysisFrame480(in, coef);

        for (i = 0; i < N; i++) {
            int kk = N - 1 - i;              /* MDCT bin before reversal */
            double sum = 0.0;
            for (n = 0; n < NA; n++) {
                double vlo = wv(n) * x[base + n];
                double vhi = wv(n + NA) * x[base + n + NA];
                double fold = ((n & 1) ? 1.0 : -1.0) * (vhi - vlo);
                sum += fold * cos(2.0 * M_PI * (n + NA / 4 + 0.5) * (kk + 0.5) / NA);
            }
            double ref = (i & 1) ? -2.0 * sum : 2.0 * sum;
            double d = fabs((double)coef[i] - ref);
            if (d > worst)
                worst = d;
            if (fabs(ref) > scale)
                scale = fabs(ref);
        }
    }

    double rel = worst / (scale + 1e-300);
    printf("ELD 480 analysis vs direct sum: max |coef| = %.6g  relative error = %.3e\n",
           scale, rel);
    FT_CHECK(rel < 1e-4);

    return ft_done();
}