/*
 * msi_fm - demodulate wideband FM from a cs16 capture into a WAV file.
 *
 * Expects a capture at 2.4 MS/s. Pipeline:
 *   shift by -offset
 *   -> FIR anti-alias, /5 to 480 kHz
 *   -> FIR channel filter (sharp, default +/-100 kHz), /2 to 240 kHz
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
        "  -t <us>   de-emphasis time constant (default 50; use 75 in the Americas)\n"
        "  -k / -K   click suppression on (default) / off\n", p);
}

int main(int argc, char **argv)
{
    double offset = 0, tau = 50e-6, chan_cut = 80e3;
    int declick = 1, opt;
    while ((opt = getopt(argc, argv, "o:t:c:kK")) != -1) {
        switch (opt) {
        case 'o': offset = atof(optarg); break;
        case 't': tau = atof(optarg) * 1e-6; break;
        case 'c': chan_cut = atof(optarg); break;
        case 'k': declick = 1; break;
        case 'K': declick = 0; break;
        default: usage(argv[0]); return 1;
        }
    }
    if (argc - optind < 2) { usage(argv[0]); return 1; }

    FILE *in = fopen(argv[optind], "rb"), *out = fopen(argv[optind + 1], "wb");
    if (!in || !out) { perror("open"); return 1; }

    static double ha[TA], hb[TB], hc[TC];
    static double complex za[2 * TA], zb[2 * TB];
    static double zc[2 * TC];
    design_lowpass(ha, TA, 200e3, IN_RATE);
    design_lowpass(hb, TB, chan_cut, RATE_A);
    design_lowpass(hc, TC, 15e3, MID_RATE);
    cfir fa = { ha, TA, 0, za }, fb = { hb, TB, 0, zb };
    rfir fc = { hc, TC, 0, zc };

    int ca = 0, cb = 0, cc = 0;
    double complex prev = 1, nco = 1, step = cexp(-2.0 * I * M_PI * offset / IN_RATE);
    double alpha = 1.0 - exp(-1.0 / (OUT_RATE * tau)), deemph = 0, last_good = 0;
    uint32_t nout = 0;
    long nin = 0, nmid = 0, clicks = 0;
    double dsum = 0;

    /* single-bin DFTs over 10 ms blocks: pilot, two pilot references, guard-band noise */
    enum { NB = 8 };
    const double bfreq[NB] = { 19000, 17750, 20250, 16000, 16500, 17000, 17500, 18250 };
    double complex bacc[NB] = { 0 }, bph[NB], bstep[NB];
    double bpow[NB] = { 0 };
    long bcount = 0;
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
            cfir_push(&fb, cfir_out(&fa));
            if (++cb < DEC_B) continue;
            cb = 0;
            double complex y = cfir_out(&fb);

            double demod = carg(y * conj(prev)) / M_PI;   /* +/-1 = +/-120 kHz deviation */
            prev = y;
            nmid++;
            dsum += demod;

            int click = fabs(demod) > 100e3 / 120e3;
            if (click) clicks++;
            if (declick) {
                if (click) demod = last_good;
                else last_good = demod;
            }

            for (int b = 0; b < NB; b++) { bacc[b] += demod * bph[b]; bph[b] *= bstep[b]; }
            if (++bcount == 2400) {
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
    fprintf(stderr, "carrier offset from requested: %+.0f Hz\n", dsum / nmid * MID_RATE / 2);
    fprintf(stderr, "quality: pilot-to-noise %.1f dB, threshold clicks %ld (%.0f per second)\n",
            10 * log10(bpow[0] / noise), clicks, clicks / secs);
    fprintf(stderr, "wrote %u samples (%.1f s) at %.0f Hz\n", nout, nout / OUT_RATE, OUT_RATE);
    return 0;
}
