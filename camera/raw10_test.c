// SPDX-License-Identifier: Apache-2.0
#include "raw10.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed at %d\n", __LINE__); exit(1); } } while (0)

static void check_frame(size_t w, size_t h, size_t stride, enum raw10_bayer pattern,
                        enum yuv420_order format)
{
    size_t size = h * stride, pitch = w / 2 + 8;
    uint8_t *src = calloc(1, size);
    struct camera_plane y = { malloc(pitch*h/2), pitch*h/2, pitch };
    struct camera_plane uv = { malloc(pitch*h/4), pitch*h/4, pitch };
    CHECK(src && y.data && uv.data);
    memset(y.data, 0x44, y.size);
    memset(uv.data, 0x44, uv.size);
    // Red field in each Bayer layout, with nonzero row padding.
    for (size_t row = 0; row < h; row++) {
        uint8_t *a = src + stride * row;
        if (row & 1) {
            for (size_t i = 0; i < w / 4; i++) {
                unsigned pos = pattern == RAW10_BGGR ? 1 : 0;
                a[5*i+pos] = a[5*i+pos+2] = 255;
                a[5*i+4] = pattern == RAW10_BGGR ? 0xcc : 0x33;
            }
        }
        memset(a+w/4*5, 0xff, stride-w/4*5);
    }
    struct raw10_curve lut = {0};
    lut.red[1023] = 255;
    CHECK(raw10_to_yuv420(src, size, stride, w, h, pattern, &lut, format, y, uv));
    for (size_t i = 0; i < y.size; i++)
        CHECK(y.data[i] == (i % pitch < w/2 ? 82 : 0x44));
    for (size_t i = 0; i < uv.size; i++) {
        int u = format == YUV420_NV12 ? 0 : 1;
        CHECK(uv.data[i] == (i % pitch < w/2 ? ((int)(i % 2) == u ? 90 : 240) : 0x44));
    }
    CHECK(!raw10_to_yuv420(src, size-stride, stride, w, h, pattern, NULL, format, y, uv));
    CHECK(!raw10_to_yuv420(src, size, 0, w, h, pattern, NULL, format, y, uv));
    CHECK(!raw10_to_yuv420(src, size, stride, w-2, h, pattern, NULL, format, y, uv));
    CHECK(!raw10_to_yuv420(src, size, stride, w, 0, pattern, NULL, format, y, uv));
    CHECK(!raw10_to_yuv420(src, size, stride, SIZE_MAX-3, h, pattern, NULL, format, y, uv));
    memset(src, 255, size);
    CHECK(raw10_to_yuv420(src, size, stride, w, h, pattern, NULL, format, y, uv));
    CHECK(y.data[0]==235 && uv.data[0]==128 && uv.data[1]==128);
    uv.size -= pitch;
    CHECK(!raw10_to_yuv420(src, size, stride, w, h, pattern, NULL, format, y, uv));
    free(y.data);
    free(uv.data);
    free(src);
}

int main(void)
{
    check_frame(2328, 1748, 2912, RAW10_BGGR, YUV420_NV12);
    check_frame(3264, 2448, 4080, RAW10_GBRG, YUV420_NV21);
    puts("PASS synthetic RAW10 to NV12/NV21, both sensor sizes, strides, bounds and low bits");
    return 0;
}
