/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GH_EDID_H
#define GH_EDID_H

#include <stdint.h>
#include <string.h>

static void GhEdidTiming(uint8_t *Timing, unsigned Refresh)
{

    unsigned Clock = (2200u * 1125u * Refresh + 5000u) / 10000u;
    Timing[0] = (uint8_t)Clock;
    Timing[1] = (uint8_t)(Clock >> 8);
    Timing[2] = 0x80; Timing[3] = 0x18; Timing[4] = 0x71;
    Timing[5] = 0x38; Timing[6] = 0x2d; Timing[7] = 0x40;
    Timing[8] = 88; Timing[9] = 44; Timing[10] = 0x45;
    Timing[12] = 0xfe; Timing[13] = 0x22; Timing[14] = 0x11;
    Timing[17] = 0x1e;
}

static void GhEdid1080p(uint8_t Edid[128], unsigned Refresh)
{
    memset(Edid, 0, 128);
    memset(Edid + 1, 0xff, 6);
    Edid[8] = 0x1d; Edid[9] = 0x19;
    Edid[10] = 1;
    Edid[16] = 1; Edid[17] = 36;
    Edid[18] = 1; Edid[19] = 4;
    Edid[20] = 0xa2;
    Edid[21] = 51; Edid[22] = 29; Edid[23] = 120;
    Edid[24] = 0x06;

    const uint8_t Chromaticity[10] = {0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};
    memcpy(Edid + 25, Chromaticity, sizeof(Chromaticity));
    for (unsigned i = 38; i < 54; i++) Edid[i] = 1;
    if (Refresh < 24 || Refresh > 240) Refresh = 60;
    GhEdidTiming(Edid + 54, Refresh);
    GhEdidTiming(Edid + 72, 60);
    Edid[93] = 0xfc;
    memcpy(Edid + 95, "Gunyah\n      ", 13);
    Edid[111] = 0x10;
    unsigned Sum = 0;
    for (unsigned i = 0; i < 127; i++) Sum += Edid[i];
    Edid[127] = (uint8_t)(-Sum);
}

#endif
