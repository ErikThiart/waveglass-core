/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/* The listening presets, the same as the Waveglass Mac app (Sources/Engine/Presets.swift). */
#include "station.h"

#include <math.h>
#include <string.h>

const band_t BANDS[] = {
    { "fm", "FM Radio", "Music and talk stations",
      "Local stations sound clear even with the small antenna that came with the receiver.",
      M_WFM, 180000, 100000, 1, {{88e6, 108e6}} },
    { "air", "Aircraft", "Pilots and air traffic control",
      "Calls are short, so a scanner is the easiest way to catch them. Aircraft in the sky can be heard much further away than the tower on the ground.",
      M_AM, 8000, 25000, 1, {{118e6, 137e6}} },
    { "marine", "Marine", "Ships, ports and coast guard",
      "Marine VHF. Channel 16 (156.800 MHz) is the calling and distress channel.",
      M_NFM, 12500, 25000, 1, {{156e6, 162.025e6}} },
    { "pmr", "Walkie-talkies", "Licence-free radios (PMR446)",
      "The 16 licence-free channels used by consumer walkie-talkies.",
      M_NFM, 10000, 12500, 1, {{446.00625e6, 446.19375e6}} },
    { "vhfbiz", "Two-way radio (VHF)", "Security, farms, taxis, community groups",
      "Licensed radio used by businesses and community groups.",
      M_NFM, 12500, 12500, 3, {{136e6, 144e6}, {146e6, 156e6}, {162.05e6, 174e6}} },
    { "uhfbiz", "Two-way radio (UHF)", "Business and security radio",
      "Business radio on higher frequencies, often relayed through hilltop repeaters.",
      M_NFM, 12500, 12500, 3, {{420e6, 430e6}, {440e6, 446e6}, {446.2e6, 470e6}} },
    { "ham2m", "Ham radio 2 m", "Amateur voice and repeaters",
      "Licensed amateurs talking locally, mostly through repeaters between 145.6 and 145.8 MHz.",
      M_NFM, 12500, 12500, 1, {{144e6, 146e6}} },
    { "ham70", "Ham radio 70 cm", "Amateur UHF",
      "Amateur UHF voice and repeaters.",
      M_NFM, 12500, 12500, 1, {{430e6, 440e6}} },
    { "sw", "Shortwave", "International broadcasters",
      "Stations from other countries, strongest in the evening. Needs a long wire antenna outdoors.",
      M_AM, 8000, 5000, 6, {{5.9e6, 6.2e6}, {7.2e6, 7.45e6}, {9.4e6, 9.9e6}, {11.6e6, 12.1e6}, {13.57e6, 13.87e6}, {15.1e6, 15.8e6}} },
    { "hamhf", "Ham radio shortwave", "Long-distance amateur voice",
      "Amateurs talking across countries and continents. Needs an outdoor antenna.",
      M_LSB, 2700, 500, 2, {{7.05e6, 7.2e6}, {14.15e6, 14.35e6}} },
};
const int NBANDS = (int)(sizeof BANDS / sizeof BANDS[0]);

const band_t *band_by_id(const char *id)
{
    for (int i = 0; i < NBANDS; i++) if (!strcmp(BANDS[i].id, id)) return &BANDS[i];
    return NULL;
}

const band_t *band_for(double f)
{
    for (int i = 0; i < NBANDS; i++)
        for (int r = 0; r < BANDS[i].nranges; r++)
            if (f >= BANDS[i].ranges[r][0] && f <= BANDS[i].ranges[r][1]) return &BANDS[i];
    return NULL;
}

double band_snap(const band_t *b, double f)
{
    if (b->step <= 0) return f;
    double base = 0;
    for (int r = 0; r < b->nranges; r++)
        if (f >= b->ranges[r][0] - b->step / 2 && f <= b->ranges[r][1] + b->step / 2) { base = b->ranges[r][0]; break; }
    return base + round((f - base) / b->step) * b->step;
}

static const char *MODE_NAMES[] = { "WFM", "NFM", "AM", "USB", "LSB" };
static const char *MODE_FRIENDLY[] = { "Wide FM", "Voice FM", "AM", "Sideband (upper)", "Sideband (lower)" };

const char *mode_name(int m) { return m >= 0 && m < M_COUNT ? MODE_NAMES[m] : "NFM"; }
const char *mode_friendly(int m) { return m >= 0 && m < M_COUNT ? MODE_FRIENDLY[m] : "Voice FM"; }

int mode_from_name(const char *s)
{
    for (int i = 0; s && i < M_COUNT; i++) if (!strcmp(MODE_NAMES[i], s)) return i;
    return M_NFM;
}
