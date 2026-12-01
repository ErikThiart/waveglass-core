/*
 * msi_fm - demodulate wideband FM from a cs16 capture into a WAV file.
 *
 * Expects a capture at 2.4 MS/s. Pipeline:
 *   shift by -offset -> FIR low-pass, /10 to 240 kHz -> quadrature
 *   discriminator -> FIR low-pass 15 kHz, /5 to 48 kHz -> de-emphasis -> WAV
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
#define DEC1      10
#define MID_RATE  (IN_RATE / DEC1)
#define DEC2      5
#define OUT_RATE  (MID_RATE / DEC2)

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

int main(int argc, char **argv)
{
    double offset = 0, tau = 50e-6;
    int opt;
    while ((opt = getopt(argc, argv, "o:t:")) != -1) {
        if (opt == 'o') offset = atof(optarg);
        else if (opt == 't') tau = atof(optarg) * 1e-6;
        else { fprintf(stderr, "usage: %s [-o offset_hz] [-t deemph_us] in.cs16 out.wav\n", argv[0]); return 1; }
    }
    if (argc - optind < 2) { fprintf(stderr, "usage: %s [-o offset_hz] [-t deemph_us] in.cs16 out.wav\n", argv[0]); return 1; }

    FILE *in = fopen(argv[optind], "rb"), *out = fopen(argv[optind + 1], "wb");
    if (!in || !out) { perror("open"); return 1; }

    enum { T1 = 101, T2 = 101 };
    double h1[T1], h2[T2];
    design_lowpass(h1, T1, 100e3, IN_RATE);
    design_lowpass(h2, T2, 15e3, MID_RATE);

    double complex hist1[T1] = { 0 };
    double hist2[T2] = { 0 };
    int p1 = 0, p2 = 0, c1 = 0, c2 = 0;
    double complex prev = 1, nco = 1, step = cexp(-2.0 * I * M_PI * offset / IN_RATE);
    double alpha = 1.0 - exp(-1.0 / (OUT_RATE * tau)), deemph = 0;
    uint32_t nout = 0;
    const double gfreq[3] = { 19000, 17500, 20500 };
    double complex gacc[3] = { 0 }, gph[3] = { 1, 1, 1 }, gstep[3];
    long gcount = 0;
    for (int g = 0; g < 3; g++) gstep[g] = cexp(-2.0 * I * M_PI * gfreq[g] / MID_RATE);
    long nin = 0;

    wav_header(out, 0);

    int16_t buf[2 * 8192];
    size_t got;
    while ((got = fread(buf, 4, 8192, in)) > 0) {
        for (size_t i = 0; i < got; i++) {
            double complex x = (buf[2 * i] + I * buf[2 * i + 1]) / 32768.0;
            x *= nco;
            nco *= step;
            if ((++nin & 0xffff) == 0) nco /= cabs(nco);   /* keep the NCO on the unit circle */

            hist1[p1] = x;
            p1 = (p1 + 1) % T1;
            if (++c1 < DEC1) continue;
            c1 = 0;

            double complex y = 0;
            for (int k = 0; k < T1; k++) y += hist1[(p1 + k) % T1] * h1[k];

            double demod = carg(y * conj(prev)) / M_PI;   /* +/-1 = +/-120 kHz deviation */
            prev = y;

            /* stereo pilot detector: Goertzel-style correlators at 19 kHz and two references */
            for (int g = 0; g < 3; g++) {
                gacc[g] += demod * gph[g];
                gph[g] *= gstep[g];
            }
            gcount++;

            hist2[p2] = demod;
            p2 = (p2 + 1) % T2;
            if (++c2 < DEC2) continue;
            c2 = 0;

            double a = 0;
            for (int k = 0; k < T2; k++) a += hist2[(p2 + k) % T2] * h2[k];
            deemph += alpha * (a - deemph);

            double s = deemph * 1.6 * 32767;   /* 75 kHz deviation -> ~full scale */
            if (s > 32767) s = 32767;
            if (s < -32768) s = -32768;
            int16_t o = (int16_t)lrint(s);
            put_le16(out, (uint16_t)o);
            nout++;
        }
    }

    fseek(out, 0, SEEK_SET);
    wav_header(out, nout);
    fclose(out);
    fclose(in);
    double pdb[3];
    for (int g = 0; g < 3; g++) pdb[g] = 20 * log10(cabs(gacc[g]) / gcount + 1e-12);
    fprintf(stderr, "pilot 19 kHz %.1f dB, references 17.5 kHz %.1f dB / 20.5 kHz %.1f dB -> %s\n",
            pdb[0], pdb[1], pdb[2],
            pdb[0] - (pdb[1] > pdb[2] ? pdb[1] : pdb[2]) > 10 ? "stereo pilot PRESENT" : "no clear pilot");
    fprintf(stderr, "wrote %u samples (%.1f s) at %.0f Hz\n", nout, nout / OUT_RATE, OUT_RATE);
    return 0;
}
