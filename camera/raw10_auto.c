// SPDX-License-Identifier: Apache-2.0
#include "raw10_private.h"
#include <math.h>

static unsigned percentile(const size_t *hist, size_t index)
{
    for (unsigned i = 0; i < 1024; ++i) {
        if (index < hist[i]) return i;
        index -= hist[i];
    }
    return 1023;
}

static double filmic_curve(double x)
{
    if (x <= 0.0) return 0.0;
    // Soft highlight shoulder roll-off preserves bright sky/lamp detail.
    double mapped = x / (1.0 + 0.18 * x) * 1.18;
    if (mapped > 1.0) mapped = 1.0;
    // sRGB-like toe + gamma encoding
    double g = mapped <= 0.0031308
                   ? 12.92 * mapped
                   : 1.055 * pow(mapped, 1.0 / 2.2) - 0.055;
    // Subtle S-curve contrast boost for natural punch without crushing shadows
    g = g + 0.025 * sin(2.0 * 3.141592653589793 * (g - 0.5));
    if (g < 0.0) return 0.0;
    if (g > 1.0) return 1.0;
    return g;
}

bool raw10_preview_curve(const uint8_t *raw, size_t raw_size, size_t stride,
                         size_t width, size_t height, enum raw10_bayer bayer,
                         int black_level, struct raw10_curve *curve)
{
    if (!raw || !curve || (width | height) % 4 || width / 4 > SIZE_MAX / 5 ||
        (bayer != RAW10_BGGR && bayer != RAW10_GBRG && bayer != RAW10_RGGB && bayer != RAW10_GRBG) ||
        black_level < -1 || black_level > 1023 ||
        !fits(raw_size, stride, width / 4 * 5, height))
        return false;

    size_t hist[3][1024] = {{0}};
    const unsigned blue = (bayer == RAW10_BGGR || bayer == RAW10_RGGB) ? 0 : 1;
    const bool swap_rb = (bayer == RAW10_RGGB || bayer == RAW10_GRBG);
    size_t count = 0;
    uint64_t mid_sum[3] = {0, 0, 0};
    size_t mid_cnt = 0;

    for (size_t y = 0; y < height; y += 16) {
        for (size_t x = 0; x < width; x += 16) {
            const uint8_t *a = raw + y * stride + x / 4 * 5, *b = a + stride;
            for (unsigned i = blue; i < 4; i += 2) {
                unsigned j = i ^ 1;
                unsigned c0 = sample(b, j), c1 = sample(a, i);
                unsigned r = swap_rb ? c1 : c0;
                unsigned g = (sample(a, j) + sample(b, i) + 1) / 2;
                unsigned bl = swap_rb ? c0 : c1;
                ++hist[0][r];
                ++hist[1][g];
                ++hist[2][bl];
                ++count;
                // Midtone non-clipped pixels drive Gray-World AWB (avoid clipped whites & dark noise)
                if (g >= 80 && g <= 920 && r <= 960 && bl <= 960) {
                    mid_sum[0] += r;
                    mid_sum[1] += g;
                    mid_sum[2] += bl;
                    ++mid_cnt;
                }
            }
        }
    }

    unsigned black = black_level < 0 ? 1023u : (unsigned)black_level;
    if (black_level < 0) {
        for (int c = 0; c < 3; ++c) {
            unsigned low = percentile(hist[c], (count - 1) / 200);
            if (low < black) black = low;
        }
        if (black > 128) black = 64;
    }

    // White reference at 99.3rd percentile prevents single hot pixels from dimming the frame.
    unsigned peak[3], white = 32;
    for (int c = 0; c < 3; ++c) {
        unsigned high = percentile(hist[c], (size_t)((count - 1) * 0.993));
        peak[c] = high > black ? high - black : 1;
        if (peak[c] > white) white = peak[c];
    }

    // Hybrid AWB: 65% Gray-World (midtone mean) + 35% White-Patch (99.3rd percentile)
    double gain[3] = {1.0, 1.0, 1.0};
    for (int c = 0; c < 3; c += 2) {
        double wp = (double)peak[1] / (double)peak[c];
        double gw = wp;
        if (mid_cnt > 16) {
            double mg = (double)mid_sum[1] / (double)mid_cnt - (double)black;
            double mc = (double)mid_sum[c] / (double)mid_cnt - (double)black;
            if (mg > 8.0 && mc > 8.0) gw = mg / mc;
        }
        double g = 0.65 * gw + 0.35 * wp;
        if (g > 1.75) g = 1.75;
        if (g < 0.78) g = 0.78;
        gain[c] = g;
    }

    uint8_t *map[] = {curve->red, curve->green, curve->blue};
    for (int c = 0; c < 3; ++c) {
        for (unsigned n = 0; n < 1024; ++n) {
            double v = (n > black ? (double)(n - black) : 0.0) * gain[c] / (double)white;
            map[c][n] = (uint8_t)(255.0 * filmic_curve(v) + 0.5);
        }
    }
    return true;
}
