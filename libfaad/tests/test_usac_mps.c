/*
 * FAAD - Freeware Advanced Audio Decoder
 * Copyright (C) 2026 Nils Schimmelmann
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 */

/* Stereo reconstruction from cues against a double-precision model written for
 * clarity, then extreme input. */
#include "usac_mps.h"
#include "../../tests/ftest.h"
#include <complex.h>
#include <math.h>
#include <stdlib.h>

typedef double complex cd;
static const double pi = 3.14159265358979323846;

#define SCALE 32768.0f /* full scale in the decoder's units; the model's is 1 */
#define E 1e-9
#define HIST 32

typedef struct {
    UsacMpsSynthConfig cfg;
    long t;
    cd in[71][HIST], out[71][HIST];     /* decorrelator direct form */
    double sin_[28], sout[28];
    cd m[28][4];                        /* matrix of the last set */
    double th[28][2];
    double ad, au[2], rd, ru[2], sg[2];
    double p[3][20], tt[3], qq[3];
} RefModel;

static const int band28[71] = {
    1,0,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,17,18,18,19,19,20,20,21,21,21,22,22,22,
    23,23,23,23,24,24,24,24,24,25,25,25,25,25,25,26,26,26,26,26,26,26,27,27,27,27,27,27,27,
    27,27,27,27,27,27,27,27,27 };
static const int band20[71] = {
    1,0,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,14,15,15,15,16,16,16,16,17,17,17,17,17,
    18,18,18,18,18,18,18,18,18,18,18,18,
    19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19,19 };
static const int maps[6][28] = {
    {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,14,15,15,16,16,17,17,18,18,18,19,19,19},
    {0,0,1,1,2,3,4,4,5,6,6,7,7,8,8,8,9,9,10,10,11,11,12,12,12,13,13,13},
    {0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,7,7,8,8,8,8,9,9,9,9,9,9},
    {0,0,0,0,1,1,2,2,2,3,3,3,3,4,4,4,4,4,5,5,5,5,6,6,6,6,6,6},
    {0,0,0,0,1,1,1,1,2,2,2,2,2,2,3,3,3,3,3,3,3,3,4,4,4,4,4,4},
    {0,0,0,0,0,0,1,1,1,1,1,2,2,2,2,2,2,2,2,2,2,2,3,3,3,3,3,3} };
static const int map_bands[6] = { 20, 14, 10, 7, 5, 4 };
static const double dbs[31] = { -150,-45,-40,-35,-30,-25,-22,-19,-16,-13,-10,-8,-6,-4,-2,0,
    2,4,6,8,10,13,16,19,22,25,30,35,40,45,150 };
static const double rhos[8] = { 1, 0.937, 0.84118, 0.60092, 0.36764, 0, -0.589, -0.99 };

static int is_res(const RefModel *m, int b)
{
    if (m->cfg.stereo_mode == 1) return 0;
    for (int i = 0; i < 6; i++)
        if (map_bands[i] == m->cfg.bands) return maps[i][b] < m->cfg.res_bands;
    return b < m->cfg.res_bands;
}

static RefModel *ref_new(const UsacMpsSynthConfig *cfg)
{
    RefModel *m = calloc(1, sizeof(*m));
    m->cfg = *cfg;
    m->ad = m->rd = E;
    for (int c = 0; c < 2; c++) { m->au[c] = m->ru[c] = E; m->sg[c] = 1; }
    for (int c = 0; c < 3; c++) m->qq[c] = 1;
    return m;
}
static void ref_free(RefModel *m) { free(m); }

static void hybrid(cd (*x)[64], int n, double g, cd *h)
{
    static const double g8[7] = { 0.125,0.117937,0.098851,0.072661,0.045469,0.022704,0.007461 };
    static const double g2[7] = { 0.5, 0.305966, 0, -0.072931, 0, 0.018995, 0 };
    cd y[8], p[3], q[3];
    for (int k = 0; k < 8; k++) {
        y[k] = 0;
        for (int j = -6; j <= 6; j++)
            y[k] += x[n + j][0] * g8[abs(j)] * cexp(-I * (pi / 4) * (k + 0.5) * j);
    }
    for (int b = 1; b < 3; b++) {
        p[b] = q[b] = 0;
        for (int j = -6; j <= 6; j++) {
            p[b] += x[n + j][b] * g2[abs(j)];
            q[b] += x[n + j][b] * g2[abs(j)] * (j & 1 ? -1.0 : 1.0);
        }
    }
    h[0] = y[6]; h[1] = y[7]; h[2] = y[0]; h[3] = y[1]; h[4] = y[2] + y[5]; h[5] = y[3] + y[4];
    h[6] = q[1]; h[7] = p[1]; h[8] = p[2]; h[9] = q[2];
    for (int b = 3; b < 64; b++) h[b + 7] = x[n][b];
    for (int k = 0; k < 71; k++) h[k] *= g;
}

static int region(int type, int q)
{
    if (type == 0) return q <= 1 ? 0 : q <= 13 ? 1 : q <= 22 ? 2 : 3;
    if (type == 1) return q <= 1 ? 0 : q <= 48 ? 1 : 2;
    return q <= 13 ? 1 : 2;
}

static cd allpass(RefModel *m, int k, cd x)
{
    static const int D[4] = { 11, 10, 5, 2 }, M[4] = { 10, 8, 3, 2 };
    static const double A[4][11] = {
        {1,-0.314818,-0.256828,-0.173641,-0.115077,0.000599,0.033343,0.122672,-0.356362,0.128058,0.089800},
        {1,-0.287137,-0.088940,0.123204,-0.126111,0.064218,0.045768,-0.016264,-0.122100},
        {1,0.129403,-0.032633,0.035700}, {1,0.034742,-0.013000} };
    int q = k < 6 ? 0 : k < 8 ? 1 : k < 10 ? 2 : k - 7;
    int r = region(m->cfg.decorr, q);
    long t = m->t + 1024;
    m->in[k][t % HIST] = x;
    cd y = 0;
    for (int i = 0; i <= M[r]; i++)
        y += A[r][M[r] - i] * m->in[k][(t - D[r] - i) % HIST];
    for (int i = 1; i <= M[r]; i++)
        y -= A[r][i] * m->out[k][(t - i) % HIST];
    m->out[k][t % HIST] = y;
    return y;
}

/* Phases are kept in [0, 2 pi); a change wraps only when larger than pi. The
 * tolerance is the decoder's: at a level of 150 dB, phases miss multiples of
 * pi/8 by 3e-8, which single precision cannot tell from rounding. */
static double mod2pi(double a)
{
    a -= 2 * pi * floor(a / (2 * pi) + 1e-6);
    return fmax(a, 0);
}
static double wrap(double d)
{
    if (d > pi + 1e-5) return d - 2 * pi;
    if (d < -pi - 1e-5) return d + 2 * pi;
    return d;
}

static void set_matrix(RefModel *m, int b, int cld, int icc, int ipd, cd o[4], double th[2])
{
    double p = pow(10, dbs[cld + 15] / 10), rho = rhos[icc], phi = ipd * pi / 8;
    double c1 = sqrt(p / (1 + p)), c2 = sqrt(1 / (1 + p));
    th[0] = th[1] = 0;
    if (m->cfg.stereo_mode == 1) {
        double al = acos(rho) / 2, be = atan(tan(al) * (c2 - c1) / (c2 + c1));
        o[0] = c1 * cos(al + be); o[1] = c1 * sin(al + be);
        o[2] = c2 * cos(be - al); o[3] = c2 * sin(be - al);
        double w2 = pow(fmax(0, (1 + 2*c1*c2*rho*cos(phi)) / (1 + 2*c1*c2*rho)), 0.25), w1 = 2 - w2;
        double y = w2 * c2 * sin(phi), x = w1 * c1 + w2 * c2 * cos(phi);
        if (fabs(y) < 1e-12) y = 0;
        if (fabs(x) < 1e-12) x = 0;
        th[0] = x == 0 && y == 0 ? 0 : mod2pi(atan2(y, x));
        if (ipd == 8 && th[0] > 0) th[0] += 3e-5; /* a half turn goes through -pi / 2 */
        th[1] = mod2pi(th[0] - phi);
        return;
    }
    double D = 1 + 2 * c1 * c2 * rho * cos(phi);
    int rs = is_res(m, b);
    if (D < 1e-9) {
        o[0] = 1 / 2.4; o[2] = rs ? 1 / 2.4 : -1 / 2.4;
        o[1] = rs ? 1 / 2.4 : 0; o[3] = -o[1];
        return;
    }
    double G = fmax(sqrt(D), 1 / 1.2) / 2;
    double gr = G * (c2 * c2 - c1 * c1) / D, gi = 2 * G * c1 * c2 * rho * sin(phi) / D;
    o[0] = G - gr + I * gi; o[2] = G + gr - I * gi;
    o[1] = rs ? G : 2 * G * c1 * c2 * sqrt(1 - rho * rho) / D; o[3] = -o[1];
}

static double sq(cd x) { return creal(x) * creal(x) + cimag(x) * cimag(x); }

static double env_norm(RefModel *m, int w, const cd *h)
{
    double e[20] = { 0 }, mean = 0, n = 0;
    for (int k = 0; k < 71; k++) e[band20[k]] += sq(h[k]);
    for (int b = 10; b <= 18; b++) {
        m->p[w][b] = 0.99637864 * m->p[w][b] + 0.00362136 * e[b];
        mean += e[b] / 9;
    }
    m->tt[w] = 0.99637864 * m->tt[w] + 0.00362136 * mean;
    for (int b = 10; b <= 18; b++) n += e[b] * m->tt[w] / (m->p[w][b] + E);
    m->qq[w] = 0.9643691 * m->qq[w] + 0.0356309 * n;
    return sqrt(n / (m->qq[w] + E));
}

static void ref_frame(RefModel *m, const UsacMpsCues *cu, int slots, cd (*x)[64], cd (*r)[64],
               int top, cd (*left)[64], cd (*right)[64])
{
    static const double gains[8] = { 0, 0.25, 0.5, 0.75, 1, 1.25, 1.5, 2 };
    double g = pow(2, gains[m->cfg.gain_code]);
    /* matrices of all sets, index 0 = previous frame */
    static cd V[10][28][4];
    static double T[10][28][2];
    int pos[10] = { -1 }, sets = cu->n_sets;
    if (sets && cu->slot[sets - 1] != slots - 1) sets++; /* the last one again, for the phases */
    memcpy(V[0], m->m, sizeof(m->m));
    memcpy(T[0], m->th, sizeof(m->th));
    for (int s = 1; s <= sets; s++) {
        int from = s <= cu->n_sets ? s - 1 : s - 2;
        pos[s] = s <= cu->n_sets ? cu->slot[from] : slots - 1;
        for (int b = 0; b < 28; b++) {
            double th[2];
            set_matrix(m, b, cu->cld[from][b], cu->icc[from][b], cu->has_ipd ? cu->ipd[from][b] : 0,
                       V[s][b], th);
            if (cu->smooth_bands[from] >> b & 1 && !is_res(m, b))
                for (int i = 0; i < 4; i++)
                    V[s][b][i] = V[s-1][b][i] + (V[s][b][i] - V[s-1][b][i]) * (pos[s] - pos[s-1])
                                                / (64 << cu->smooth_time[from]);
            if (cu->phase_smooth) {
                double tgt[2], sm[2], f = (pos[s] - pos[s - 1]) / 128.0;
                for (int c = 0; c < 2; c++) {
                    tgt[c] = T[s-1][b][c] + wrap(th[c] - T[s-1][b][c]);
                    sm[c] = T[s-1][b][c] + f * (tgt[c] - T[s-1][b][c]);
                }
                double lim = (cu->coarse_phase[from] ? 50 : 25) * pi / 180;
                double dev = wrap((sm[0] - sm[1]) - (tgt[0] - tgt[1]));
                for (int c = 0; c < 2; c++)
                    T[s][b][c] = mod2pi(fabs(dev) > lim ? th[c] : sm[c]);
            } else {
                T[s][b][0] = th[0]; T[s][b][1] = th[1];
            }
        }
    }
    for (int n = 0; n < slots; n++, m->t++) {
        cd h[71], hr[71], u[71], M_[71][4], DL[2][71], U[2][71];
        hybrid(x + 6, n, g, h);
        hybrid(r + 6, n, g, hr);
        int code = m->cfg.temp_shape == 3 && cu->shape_on ? cu->transient[n] : -1;
        double ei[28] = { 0 }, eo[28] = { 0 };
        for (int k = 0; k < 71; k++) {
            cd v = code >= 0 && k >= 7 ? 0 : h[k];
            u[k] = allpass(m, k, v);
            ei[band28[k]] += sq(v); eo[band28[k]] += k < top + 7 ? sq(u[k]) : 0;
        }
        double gn[28];
        for (int b = 0; b < 28; b++) {
            double si = m->sin_[b] = 0.8 * m->sin_[b] + 0.2 * ei[b];
            double so = m->sout[b] = 0.8 * m->sout[b] + 0.2 * eo[b];
            gn[b] = so > 1.5 * si ? sqrt(1.5 * si / (so + E))
                  : si > 1.5 * so ? fmin(2, sqrt(si / (1.5 * so + E))) : 1;
        }
        for (int k = 0; k < 71; k++) {
            u[k] *= gn[band28[k]];
            if (code >= 0 && k >= 7) u[k] += h[k] * cexp(I * pi * code / 4);
        }
        for (int k = 0; k < 71; k++) {
            int b = band28[k], s = 1;
            while (s <= sets && n > pos[s]) s++;
            double f = 0;
            if (s > sets) s = sets; /* hold */
            if (s) f = n >= pos[s] ? 1 : (double)(n - pos[s-1]) / (pos[s] - pos[s-1]);
            for (int i = 0; i < 4; i++) {
                cd a = V[s ? s - 1 : 0][b][i], z = V[s][b][i];
                double t0 = T[s ? s - 1 : 0][b][i / 2], t1 = T[s][b][i / 2];
                M_[k][i] = (a + (z - a) * f) * cexp(I * (t0 + f * wrap(t1 - t0)));
                if (k < 2) M_[k][i] = conj(M_[k][i]);
            }
            for (int c = 0; c < 2; c++) {
                int rs = is_res(m, b);
                DL[c][k] = M_[k][2 * c] * h[k] + (rs ? M_[k][2 * c + 1] * hr[k] : 0);
                U[c][k] = rs ? 0 : M_[k][2 * c + 1] * u[k];
            }
        }
        cd o[2][71];
        for (int c = 0; c < 2; c++)
            for (int k = 0; k < 71; k++) o[c][k] = DL[c][k] + U[c][k];
        if (m->cfg.temp_shape == 1) {
            static const double B[19] = { .9791,.9993,1,1,1,1,.9999,.9984,.9908,.9639,.8952,.7711,
                .6127,.4609,.3391,.2493,.1848,.1387,.1053 };
            static const double F[19] = { 1e-8,8.1e-7,3.61e-6,8.41e-6,1.6e-5,2.704e-5,3.969e-5,
                5.625e-5,7.396e-5,9.801e-5,1.2321e-4,1.5625e-4,1.9881e-4,2.4964e-4,3.2041e-4,
                4.1209e-4,5.3824e-4,7.0756e-4,9.4249e-4 };
            double ed = 0, eu[2] = { 0 };
            for (int j = 0; j < 19; j++) {
                double v = sq(B[j] * F[j]);
                ed += v * sq(DL[0][13 + j] + DL[1][13 + j]);
                for (int c = 0; c < 2; c++) eu[c] += v * sq(U[c][13 + j]);
            }
            if (m->t % 32 == 0) { m->rd = m->ad; m->ru[0] = m->au[0]; m->ru[1] = m->au[1]; }
            m->ad = 0.95 * m->ad + 0.05 * ed;
            for (int c = 0; c < 2; c++) {
                m->au[c] = 0.95 * m->au[c] + 0.05 * eu[c];
                double s = sqrt((ed / (m->rd + E)) / (eu[c] / (m->ru[c] + E) + 1e-9));
                s = fmin(2.82, fmax(1 / 2.82, 0.1 + 0.9 * s));
                m->sg[c] = 0.45 * s + 0.55 * m->sg[c];
                if (cu->shape_on && cu->shape_ch[c])
                    for (int k = 12; k < 71; k++) {
                        double w = k == 12 ? .7392 : k == 13 ? .9791 : k == 14 ? .9993 : 1;
                        o[c][k] = DL[c][k] + m->sg[c] * w * U[c][k];
                    }
            }
        }
        if (m->cfg.temp_shape == 2) {
            double nx = env_norm(m, 0, h);
            for (int c = 0; c < 2; c++) {
                double no = env_norm(m, 1 + c, o[c]), su = 0, sd = 0;
                if (!cu->shape_on || !cu->shape_ch[c]) continue;
                double t = pow(2, cu->env[c][n] / (m->cfg.env_quant + 2.0) - 1);
                for (int k = 6; k < 71; k++) { su += sq(U[c][k]); sd += sq(DL[c][k]); }
                double gg = t * nx / (no + 1e-9), a = sqrt(su / (sd + E));
                double z = fmin(4, fmax(0.25, gg + a * (gg - 1)));
                for (int k = 6; k < 71; k++) o[c][k] = DL[c][k] * z + U[c][k];
            }
        }
        for (int c = 0; c < 2; c++) {
            cd *q = (c ? right : left)[n];
            q[0] = q[1] = q[2] = 0;
            for (int k = 0; k < 6; k++) q[0] += o[c][k];
            q[1] = o[c][6] + o[c][7]; q[2] = o[c][8] + o[c][9];
            for (int k = 3; k < 64; k++) q[k] = o[c][k + 7];
        }
    }
    memcpy(m->m, V[sets], sizeof(m->m));
    memcpy(m->th, T[sets], sizeof(m->th));
}

/* ---- comparison ---- */
static uint32_t rnd_state = 1;
static uint32_t rnd(void) { return ft_rand(&rnd_state); }
static int range(int a, int b) { return a + (int)(rnd() % (uint32_t)(b - a + 1)); }
static double unit(void) { return rnd() / 2147483648.0 - 1.0; }

static UsacMpsSynth st;
#define PAD 6
static float lowbuf[2][3][64 + 2 * PAD][2], hi[2][64][64][2];

static void random_cues(UsacMpsCues *c, const UsacMpsSynthConfig *cfg, int slots, int phase,
                        int keep)
{
    static UsacMpsCues prev;
    memset(c, 0, sizeof(*c));
    c->n_sets = (uint8_t)range(1, 8);
    if (range(0, 3) == 0) c->n_sets = 1;
    int p = -1;
    for (int s = 0; s < c->n_sets; s++) {
        p = range(p + 1, slots - (c->n_sets - s));
        if (s == c->n_sets - 1 && range(0, 1)) p = slots - 1;
        c->slot[s] = (uint8_t)p;
        c->coarse_phase[s] = range(0, 1);
        /* coarse sets and all half turns, to hit the exact cases often */
        int grid = c->coarse_phase[s] ? 2 : 1;
        for (int b = 0; b < 28; b++) {
            int k = range(0, 99) < keep;
            c->cld[s][b] = k ? prev.cld[0][b] : (int8_t)(range(0, 3) ? range(-15, 15) : 0);
            c->icc[s][b] = k ? prev.icc[0][b] : (int8_t)range(0, 7);
            c->ipd[s][b] = k ? prev.ipd[0][b] : (int8_t)(range(0, 5) ? range(0, 15) / grid * grid : 8);
            prev.cld[0][b] = c->cld[s][b]; prev.icc[0][b] = c->icc[s][b];
            prev.ipd[0][b] = c->ipd[s][b];
        }
    }
    c->has_ipd = phase && range(0, 7);
    c->phase_smooth = c->has_ipd && phase == 2 && range(0, 3);
    for (int s = 0; s < c->n_sets && keep; s++) {
        c->smooth_bands[s] = range(0, 1) ? rnd() & 0xfffffff : 0;
        c->smooth_time[s] = (uint8_t)range(0, 3);
    }
    c->shape_on = range(0, 3) != 0;
    c->shape_ch[0] = range(0, 2) != 0; c->shape_ch[1] = range(0, 2) != 0;
    for (int n = 0; n < 64; n++) {
        c->env[0][n] = (uint8_t)range(0, 6 + 2 * cfg->env_quant);
        c->env[1][n] = (uint8_t)range(0, 6 + 2 * cfg->env_quant);
        c->transient[n] = (int8_t)(range(0, 4) ? -1 : range(0, 7));
    }
}

static void call_slot(int n, int res, int top, float l[64][2], float r[64][2])
{
    const float (*lo[3])[2], (*rl[3])[2];
    for (int q = 0; q < 3; q++) {
        lo[q] = (const float (*)[2])lowbuf[0][q] + n;
        rl[q] = (const float (*)[2])lowbuf[1][q] + n;
    }
    usac_mps_synth_slot(&st, n, lo, (const float (*)[2])hi[0][n], res ? rl : NULL,
                        res ? (const float (*)[2])hi[1][n] : NULL, top, l, r);
}

/* narrow: if not 0, the number of bands in use drops to it for a while. */
static double compare(const UsacMpsSynthConfig *cfg, int slots, int full, int narrow, int phase,
                      int frames)
{
    int top = full;
    static cd sig[2][64 * 40 + 12][64], ol[64][64], or_[64][64];
    static UsacMpsCues c;
    int total = slots * frames, keep = range(0, 2) * 45;
    double worst = 0, power = 0, count = 0, tilt = unit() * 0.05;
    double level = pow(10, -1.5 * fabs(unit()));
    memset(sig, 0, sizeof(sig));
    for (int t = 0; t < total + 12; t++) {
        double gate = (t / 50) % 5 == 4 ? 0.01 : (t / 7) % 6 == 5 ? 3 : 1;
        for (int q = 0; q < top; q++)
            for (int k = 0; k < 2; k++) {
                float a = (float)(level * gate * exp(-fabs(tilt) * q) * unit());
                float b = (float)(level * gate * exp(-fabs(tilt) * q) * unit());
                sig[k][t][q] = a + I * b;
            }
    }
    memset(&st, 0, sizeof(st));
    RefModel *m = ref_new(cfg);
    for (int f = 0; f < frames; f++) {
        top = narrow && f % 12 >= 3 && f % 12 < 11 ? narrow : full;
        random_cues(&c, cfg, slots, phase, keep);
        for (int k = 0; k < 2; k++)
            for (int t = 0; t < slots + 12; t++)
                for (int q = 0; q < 64; q++) {
                    if (q >= top) sig[k][f * slots + t][q] = 0;
                    cd v = sig[k][f * slots + t][q];
                    if (q < 3) {
                        lowbuf[k][q][t][0] = SCALE * (float)creal(v);
                        lowbuf[k][q][t][1] = SCALE * (float)cimag(v);
                    } else if (t >= 6 && t < slots + 6) {
                        /* entries from top up must not be used */
                        hi[k][t - 6][q][0] = q < top ? SCALE * (float)creal(v) : NAN;
                        hi[k][t - 6][q][1] = q < top ? SCALE * (float)cimag(v) : NAN;
                    }
                }
        ref_frame(m, &c, slots, sig[0] + f * slots, sig[1] + f * slots, top, ol, or_);
        usac_mps_synth_frame(&st, cfg, &c, slots);
        memset(&c, 0x55, sizeof(c)); /* no pointer to it may be kept */
        for (int n = 0; n < slots; n++) {
            float l[64][2], r[64][2];
            call_slot(n, cfg->stereo_mode != 1, top, l, r);
            for (int q = 0; q < (narrow ? top : 64); q++) {
                cd dl = (l[q][0] + I * l[q][1]) / SCALE - ol[n][q],
                   dr = (r[q][0] + I * r[q][1]) / SCALE - or_[n][q];
                double e = fmax(cabs(dl), cabs(dr));
                if (!(e <= worst)) worst = e;
                if (q < top) { power += pow(cabs(ol[n][q]), 2) + pow(cabs(or_[n][q]), 2); count += 2; }
            }
        }
    }
    ref_free(m);
    return worst / sqrt(power / count);
}

static const int counts[7] = { 28, 20, 14, 10, 7, 5, 4 };

static UsacMpsSynthConfig random_config(void)
{
    UsacMpsSynthConfig c = { 0 };
    c.stereo_mode = (uint8_t)range(1, 3);
    c.bands = (uint8_t)counts[range(0, 6)];
    c.res_bands = (uint8_t)(c.stereo_mode == 1 ? 0 : range(0, c.bands));
    c.decorr = (uint8_t)range(0, 2);
    c.gain_code = (uint8_t)range(0, 7);
    c.temp_shape = (uint8_t)range(0, 3);
    c.env_quant = (uint8_t)range(0, 1);
    return c;
}

static void extremes(int runs)
{
    static const float amp[] = { 0, 1e-44f, 1e-38f, 1e-20f, 1, 1e4f, 1e18f, 1e25f, 1e34f };
    static UsacMpsCues c;
    int bad = 0;
    memset(&st, 0, sizeof(st));
    for (int i = 0; i < runs; i++) {
        UsacMpsSynthConfig cfg = random_config();
        for (int f = 0; f < 3; f++) {
            int slots = range(0, 1) ? 32 : 64, top = range(3, 64);
            random_cues(&c, &cfg, slots, 2, 20);
            if (range(0, 1)) {
                bool *flags[] = { &c.has_ipd, &c.phase_smooth, &c.shape_on, c.shape_ch, c.shape_ch + 1 };
                for (size_t k = 0; k < sizeof(c); k++) ((uint8_t *)&c)[k] = (uint8_t)rnd();
                for (int k = 0; k < 5; k++) *(uint8_t *)flags[k] = rnd() & 1;
                for (int k = 0; k < 8; k++) *(uint8_t *)&c.coarse_phase[k] = rnd() & 1;
            }
            float a = amp[range(0, 8)];
            for (size_t k = 0; k < sizeof(lowbuf) / 4; k++) ((float *)lowbuf)[k] = a * (float)unit();
            for (size_t k = 0; k < sizeof(hi) / 4; k++) ((float *)hi)[k] = a * (float)unit();
            usac_mps_synth_frame(&st, &cfg, &c, slots);
            for (int n = 0; n < slots; n++) {
                /* exact-size buffers let ASan see any read past top */
                float (*x)[2] = malloc(sizeof(float[2]) * (size_t)top), (*y)[2] = malloc(sizeof(float[2]) * (size_t)top);
                const float (*lo[3])[2], (*rl[3])[2];
                float l[64][2], r[64][2];
                memcpy(x, hi[0][n], sizeof(float[2]) * (size_t)top);
                memcpy(y, hi[1][n], sizeof(float[2]) * (size_t)top);
                for (int q = 0; q < 3; q++) {
                    lo[q] = (const float (*)[2])lowbuf[0][q] + n; rl[q] = (const float (*)[2])lowbuf[1][q] + n;
                }
                usac_mps_synth_slot(&st, n, lo, (const float (*)[2])x, cfg.stereo_mode == 1 ? NULL : rl,
                                    cfg.stereo_mode == 1 ? NULL : (const float (*)[2])y, top, l, r);
                for (int q = 0; q < 128; q++) bad += !isfinite(l[q / 2][q & 1]) || !isfinite(r[q / 2][q & 1]);
                free(x); free(y);
            }
        }
    }
    FT_CHECK_INT(bad, 0);
}

void faad_init_global_tables(void);

int main(void)
{
    static const int tops[6] = { 3, 4, 5, 48, 63, 64 };
    faad_init_global_tables();
    for (int shape = 0; shape < 4; shape++)
        for (int mode = 1; mode < 4; mode++)
            for (int phase = 0; phase < 3; phase++)
                for (int i = 0; i < 12; i++) {
                    UsacMpsSynthConfig cfg = random_config();
                    cfg.temp_shape = (uint8_t)shape;
                    cfg.stereo_mode = (uint8_t)mode;
                    if (mode == 1) cfg.res_bands = 0;
                    else if (!cfg.res_bands && range(0, 1)) cfg.res_bands = cfg.bands;
                    FT_CHECK(compare(&cfg, range(0, 1) ? 32 : 64, range(0, 1) ? range(3, 64) : tops[range(0, 5)],
                                     0, phase, range(2, 12)) < 1e-3);
                }
    for (int i = 0; i < 12; i++) {
        UsacMpsSynthConfig cfg = random_config();
        cfg.temp_shape = range(0, 1) ? 3 : 0;
        FT_CHECK(compare(&cfg, 64, range(40, 64), range(3, 39), 1, 24) < 1e-3);
    }
    extremes(200);
    return ft_done();
}
