// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
#define _DEFAULT_SOURCE   /* usleep, getopt, clock_gettime with -std=c11 on glibc */
/*
 * msi_fm - demodulate wideband FM from a cs16 capture into a WAV file.
 *
 * Expects a capture at 2.4 MS/s. Pipeline:
 *   shift by -offset
 *   -> FIR anti-alias, /5 to 480 kHz
 *   -> FIR channel filter (sharp, default +/-80 kHz), /2 to 240 kHz
 *   -> CMA multipath equalizer (default 15 taps at 480 kHz)
 *   -> quadrature discriminator (optional click suppression)
 *   -> FIR audio low-pass 15 kHz, /5 to 48 kHz -> de-emphasis -> WAV
 *
 * Quality report (all measured on the 240 kHz discriminator output):
 *   pilot-to-noise   19 kHz stereo pilot vs the empty 16-18.5 kHz guard band.
 *                    The guard band is unaffected by the channel filter width,
 *                    so this compares settings fairly.
 *   clicks           samples whose instantaneous deviation exceeds 100 kHz,
 *                    the signature of operating below FM threshold.
 */
#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define IN_RATE   2400000.0
#define DEC_A     5
#define RATE_A    (IN_RATE / DEC_A)    /* 480 kHz */
#define DEC_B     2
#define MID_RATE  (RATE_A / DEC_B)     /* 240 kHz */
#define DEC_C     5
#define OUT_RATE  (MID_RATE / DEC_C)   /* 48 kHz */

enum { TA = 41, TB = 151, TC = 101 };

static void design_lowpass(double *h, int taps, double cutoff, double rate)
{
    double fc = cutoff / rate, sum = 0;
    for (int i = 0; i < taps; i++) {
        double m = i - (taps - 1) / 2.0;
        double sinc = m == 0 ? 2 * fc : sin(2 * M_PI * fc * m) / (M_PI * m);
        double w = 0.42 - 0.5 * cos(2 * M_PI * i / (taps - 1)) + 0.08 * cos(4 * M_PI * i / (taps - 1));
        h[i] = sinc * w;
        sum += h[i];
    }
    for (int i = 0; i < taps; i++) h[i] /= sum;
}

static void put_le32(FILE *f, uint32_t v) { uint8_t b[4] = { v, v >> 8, v >> 16, v >> 24 }; fwrite(b, 1, 4, f); }
static void put_le16(FILE *f, uint16_t v) { uint8_t b[2] = { v, v >> 8 }; fwrite(b, 1, 2, f); }

static void wav_header(FILE *f, uint32_t samples)
{
    fwrite("RIFF", 1, 4, f); put_le32(f, 36 + samples * 2);
    fwrite("WAVEfmt ", 1, 8, f); put_le32(f, 16);
    put_le16(f, 1); put_le16(f, 1); put_le32(f, (uint32_t)OUT_RATE);
    put_le32(f, (uint32_t)OUT_RATE * 2); put_le16(f, 2); put_le16(f, 16);
    fwrite("data", 1, 4, f); put_le32(f, samples * 2);
}

/* Complex FIR with a doubled history buffer so the dot product is contiguous. */
typedef struct { const double *h; int n, pos; double complex *z; } cfir;
typedef struct { const double complex *h; int n, pos; double complex *z; } ccfir;
static void ccfir_push(ccfir *f, double complex x) { f->pos = (f->pos + 1) % f->n; f->z[f->pos] = f->z[f->pos + f->n] = x; }
static double complex ccfir_out(const ccfir *f)
{
    double complex y = 0;
    const double complex *z = f->z + f->pos + 1;
    for (int k = 0; k < f->n; k++) y += z[k] * f->h[k];
    return y;
}
static void cfir_push(cfir *f, double complex x) { f->pos = (f->pos + 1) % f->n; f->z[f->pos] = f->z[f->pos + f->n] = x; }
static double complex cfir_out(const cfir *f)
{
    double complex y = 0;
    const double complex *z = f->z + f->pos + 1;
    for (int k = 0; k < f->n; k++) y += z[k] * f->h[k];
    return y;
}

typedef struct { const double *h; int n, pos; double *z; } rfir;
static void rfir_push(rfir *f, double x) { f->pos = (f->pos + 1) % f->n; f->z[f->pos] = f->z[f->pos + f->n] = x; }
static double rfir_out(const rfir *f)
{
    double y = 0;
    const double *z = f->z + f->pos + 1;
    for (int k = 0; k < f->n; k++) y += z[k] * f->h[k];
    return y;
}

static void usage(const char *p)
{
    fprintf(stderr,
        "usage: %s [options] in.cs16 out.wav\n"
        "  -o <Hz>   station offset from the capture centre\n"
        "  -c <Hz>   channel filter cutoff (default 80e3)\n"
        "  -s <Hz>   shift the channel filter (asymmetric filtering against an adjacent signal)\n"
        "  -t <us>   de-emphasis time constant (default 50; use 75 in the Americas)\n"
        "  -e <taps> multipath equalizer length at 480 kHz, 0 = off (default 15)\n"
        "  -m <mu>   equalizer step size (default 5e-4)\n"
        "  -k / -K   click suppression on (default) / off\n", p);
}

int main(int argc, char **argv)
{
    double offset = 0, tau = 50e-6, chan_cut = 80e3, chan_shift = 0;
    int declick = 1, eq_taps = 15, opt;
    double eq_mu = 5e-4;
    while ((opt = getopt(argc, argv, "o:t:c:s:kKe:m:")) != -1) {
        switch (opt) {
        case 'o': offset = atof(optarg); break;
        case 't': tau = atof(optarg) * 1e-6; break;
        case 'c': chan_cut = atof(optarg); break;
        case 's': chan_shift = atof(optarg); break;
        case 'k': declick = 1; break;
        case 'K': declick = 0; break;
        case 'e': eq_taps = atoi(optarg); break;
        case 'm': eq_mu = atof(optarg); break;
        default: usage(argv[0]); return 1;
        }
    }
    if (argc - optind < 2) { usage(argv[0]); return 1; }

    FILE *in = fopen(argv[optind], "rb"), *out = fopen(argv[optind + 1], "wb");
    if (!in || !out) { perror("open"); return 1; }

    static double ha[TA], hb_re[TB], hc[TC];
    static double complex hb[TB];
    static double complex za[2 * TA], zb[2 * TB];
    static double zc[2 * TC];
    design_lowpass(ha, TA, 200e3, IN_RATE);
    design_lowpass(hb_re, TB, chan_cut, RATE_A);
    for (int k = 0; k < TB; k++)   /* shift the passband by chan_shift: asymmetric channel filter */
        hb[k] = hb_re[k] * cexp(2.0 * I * M_PI * chan_shift * (k - (TB - 1) / 2.0) / RATE_A);
    design_lowpass(hc, TC, 15e3, MID_RATE);
    cfir fa = { ha, TA, 0, za };
    ccfir fb = { hb, TB, 0, zb };
    rfir fc = { hc, TC, 0, zc };

    int ca = 0, cb = 0, cc = 0;
    double complex prev = 1, nco = 1, step = cexp(-2.0 * I * M_PI * offset / IN_RATE);
    double alpha = 1.0 - exp(-1.0 / (OUT_RATE * tau)), deemph = 0, last_good = 0;
    uint32_t nout = 0;
    long nin = 0, nmid = 0, clicks = 0, fades = 0, blanked = 0;
    enum { GUARD = 3, DL = 2 * GUARD + 1 };
    double dl_val[DL] = { 0 }, amp_avg = 0;
    int dl_bad[DL] = { 0 }, dl_pos = 0;
    FILE *demod_dump = getenv("MSI_DEMOD_DUMP") ? fopen(getenv("MSI_DEMOD_DUMP"), "wb") : NULL;
    FILE *click_log = getenv("MSI_CLICK_LOG") ? fopen(getenv("MSI_CLICK_LOG"), "w") : NULL;
    double dsum = 0;

    /* CMA equalizer state */
    enum { EQ_MAX = 64 };
    static double complex eq_w[EQ_MAX], eq_x[2 * EQ_MAX];
    int eq_pos = 0;
    double pwr = 1e-6;
    long eq_n = 0;
    if (eq_taps > EQ_MAX) eq_taps = EQ_MAX;
    if (eq_taps) eq_w[eq_taps / 2] = 1;   /* start as a pass-through */

    /* single-bin DFTs over 10 ms blocks: pilot, two pilot references, guard-band noise */
    enum { NB = 8 };
    const double bfreq[NB] = { 19000, 17750, 20250, 16000, 16500, 17000, 17500, 18250 };
    double complex bacc[NB] = { 0 }, bph[NB], bstep[NB];
    double bpow[NB] = { 0 };
    long bcount = 0;
    enum { MAXPH = 100000 };
    static double ph[MAXPH], pw[MAXPH];
    long nph = 0;
    for (int b = 0; b < NB; b++) { bph[b] = 1; bstep[b] = cexp(-2.0 * I * M_PI * bfreq[b] / MID_RATE); }

    wav_header(out, 0);

    int16_t buf[2 * 8192];
    size_t got;
    while ((got = fread(buf, 4, 8192, in)) > 0) {
        for (size_t i = 0; i < got; i++) {
            double complex x = (buf[2 * i] + I * buf[2 * i + 1]) / 32768.0;
            x *= nco;
            nco *= step;
            if ((++nin & 0xffff) == 0) nco /= cabs(nco);   /* keep the NCO on the unit circle */

            cfir_push(&fa, x);
            if (++ca < DEC_A) continue;
            ca = 0;
            ccfir_push(&fb, cfir_out(&fa));

            /*
             * Multipath equalizer (constant modulus algorithm) at 480 kHz.
             * A broadcast FM signal has a constant envelope; reflections
             * break that. CMA adapts a short complex FIR to restore |y| = 1,
             * which undoes the echo without knowing the transmitted signal.
             */
            double complex xa = ccfir_out(&fb);
            if (eq_taps) {
                double p_in = creal(xa) * creal(xa) + cimag(xa) * cimag(xa);
                pwr = eq_n < 480 ? pwr + (p_in - pwr) / (double)(eq_n + 1)   /* running mean while warming up */
                                 : pwr + (p_in - pwr) * (1.0 / 480);        /* then ~1 ms AGC */  /* ~1 ms AGC */
                double complex xn = xa / sqrt(pwr + 1e-20);
                eq_pos = (eq_pos + 1) % eq_taps;
                eq_x[eq_pos] = eq_x[eq_pos + eq_taps] = xn;
                const double complex *xv = eq_x + eq_pos + 1;   /* oldest .. newest */
                double complex ye = 0;
                for (int k = 0; k < eq_taps; k++) ye += eq_w[k] * xv[k];
                double m2 = creal(ye) * creal(ye) + cimag(ye) * cimag(ye);
                /* adapt only once the AGC has settled, and never on wild outputs */
                if (++eq_n > 4800 && m2 < 9.0) {
                    double complex err = ye * (m2 - 1.0);
                    for (int k = 0; k < eq_taps; k++) eq_w[k] -= eq_mu * err * conj(xv[k]);
                }
                xa = ye;
            }

            if (++cb < DEC_B) continue;
            cb = 0;
            double complex y = xa;

            double demod = carg(y * conj(prev)) / M_PI;   /* +/-1 = +/-120 kHz deviation */
            prev = y;
            nmid++;
            dsum += demod;

            /*
             * Click detection. Below FM threshold the noise occasionally wraps
             * the phase by 2*pi; that shows up as a huge instantaneous deviation
             * and almost always coincides with a deep dip in carrier amplitude.
             * Flag both, then blank a few samples either side (the ramp into a
             * wrap is already corrupted) by holding the last clean value.
             */
            double amp = cabs(y);
            amp_avg += (amp - amp_avg) * (1.0 / 2400);        /* ~10 ms average */
            int click = fabs(demod) > 100e3 / 120e3;
            int fade  = amp < 0.25 * amp_avg;
            if (click) clicks++;
            if (fade) fades++;
            if (demod_dump) { float fd = (float)demod, fa = (float)amp; fwrite(&fd, 4, 1, demod_dump); fwrite(&fa, 4, 1, demod_dump); }
            if (click && click_log) fprintf(click_log, "%ld %.3f %.4f\n", nmid, demod, amp / (amp_avg + 1e-12));

            if (declick) {
                /* delay line of 2*GUARD+1 samples; output the centre one */
                dl_val[dl_pos] = demod;
                dl_bad[dl_pos] = click || fade;
                dl_pos = (dl_pos + 1) % DL;
                int centre = (dl_pos + GUARD) % DL, bad = 0;
                for (int k = 0; k < DL; k++) bad |= dl_bad[k];
                if (bad) { demod = last_good; blanked++; }
                else     { demod = dl_val[centre]; last_good = demod; }
            }

            for (int b = 0; b < NB; b++) { bacc[b] += demod * bph[b]; bph[b] *= bstep[b]; }
            if (++bcount == 2400) {
                /* pilot phase per 10 ms block, for a frequency estimate */
                if (nph < MAXPH) { ph[nph] = carg(bacc[0]); pw[nph] = cabs(bacc[0]); nph++; }
                for (int b = 0; b < NB; b++) {
                    bpow[b] += creal(bacc[b]) * creal(bacc[b]) + cimag(bacc[b]) * cimag(bacc[b]);
                    bacc[b] = 0;
                    bph[b] /= cabs(bph[b]);
                }
                bcount = 0;
            }

            rfir_push(&fc, demod);
            if (++cc < DEC_C) continue;
            cc = 0;

            deemph += alpha * (rfir_out(&fc) - deemph);
            double s = deemph * 1.6 * 32767;   /* 75 kHz deviation -> ~full scale */
            if (s > 32767) s = 32767;
            if (s < -32768) s = -32768;
            put_le16(out, (uint16_t)(int16_t)lrint(s));
            nout++;
        }
    }

    fseek(out, 0, SEEK_SET);
    wav_header(out, nout);
    fclose(out);
    fclose(in);

    double noise = 0;
    for (int b = 3; b < NB; b++) noise += bpow[b];
    noise /= NB - 3;
    double ref = (bpow[1] + bpow[2]) / 2;
    double secs = nmid / MID_RATE;
    fprintf(stderr, "pilot: %.1f dB above neighbours -> %s\n", 10 * log10(bpow[0] / ref),
            bpow[0] > 10 * ref ? "stereo pilot PRESENT" : "no clear pilot");
    if (nph > 100) {
        /*
         * The stereo pilot is locked to 19 kHz at the transmitter, so its
         * apparent frequency measures our sample clock: a clock that runs
         * fast by e makes the pilot read 19 kHz x (1 - e).
         */
        double unwrapped = ph[0], sx = 0, sy = 0, sxx = 0, sxy = 0;
        for (long k = 0; k < nph; k++) {
            if (k) {
                double dd = ph[k] - ph[k - 1];
                while (dd > M_PI) dd -= 2 * M_PI;
                while (dd < -M_PI) dd += 2 * M_PI;
                unwrapped += dd;
            }
            double t = k * 0.01;
            sx += t; sy += unwrapped; sxx += t * t; sxy += t * unwrapped;
        }
        double slope = (nph * sxy - sx * sy) / (nph * sxx - sx * sx);   /* rad/s */
        /* correlator mixes with exp(-j w t): residual phase grows at +2 pi df */
        double df = slope / (2 * M_PI);
        double ppm = -df / 19000.0 * 1e6;
        fprintf(stderr, "pilot frequency %.4f Hz -> sample clock error %+.2f ppm (over %.1f s)\n",
                19000.0 + df, ppm, nph * 0.01);
    }
    fprintf(stderr, "carrier offset from requested: %+.0f Hz\n", dsum / nmid * MID_RATE / 2);
    fprintf(stderr, "quality: pilot-to-noise %.1f dB, threshold clicks %ld (%.0f per second)\n",
            10 * log10(bpow[0] / noise), clicks, clicks / secs);
    fprintf(stderr, "        carrier fades %ld, samples blanked %ld (%.3f%%)\n",
            fades, blanked, 100.0 * blanked / nmid);
    fprintf(stderr, "wrote %u samples (%.1f s) at %.0f Hz\n", nout, nout / OUT_RATE, OUT_RATE);
    return 0;
}
