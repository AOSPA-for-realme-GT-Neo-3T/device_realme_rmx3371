// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum raw10_bayer { RAW10_BGGR, RAW10_GBRG, RAW10_RGGB, RAW10_GRBG };
enum yuv420_order { YUV420_NV12, YUV420_NV21 };

struct camera_plane {
    uint8_t *data;
    size_t size;
    size_t stride;
};

struct raw10_curve {
    uint8_t red[1024], green[1024], blue[1024];
};

/* Tuning parameters applied in raw10_to_yuv420_tuned().
 * ccm_q8 is a row-major 3x3 color correction matrix in Q8 fixed point
 * (256 == 1.0). sat_q8 scales chroma U/V around neutral 128 (256 == 1.0).
 * sharpen_q8 adds thresholded luma unsharp masking (0 = off, 64 = 0.25x).
 * denoise_uv enables 3x3 spatial chroma smoothing to suppress color speckle.
 * denoise_y_thresh applies an edge-preserving 3x3 luma grain filter for |diff| <= thresh. */
struct raw10_isp {
    const struct raw10_curve *curve;
    int16_t ccm_q8[9];
    int sat_q8;
    int sharpen_q8;
    bool denoise_uv;
    int denoise_y_thresh;
};

bool raw10_preview_curve(const uint8_t *raw, size_t raw_size, size_t stride,
                         size_t width, size_t height, enum raw10_bayer bayer,
                         int black_level, struct raw10_curve *curve);

bool raw10_to_yuv420(const uint8_t *raw, size_t raw_size, size_t stride,
                     size_t width, size_t height, enum raw10_bayer bayer,
                     const struct raw10_curve *curve, enum yuv420_order order,
                     struct camera_plane y, struct camera_plane uv);

bool raw10_to_yuv420_tuned(const uint8_t *raw, size_t raw_size, size_t stride,
                           size_t width, size_t height, enum raw10_bayer bayer,
                           const struct raw10_isp *isp, enum yuv420_order order,
                           struct camera_plane y, struct camera_plane uv);

/* Full-resolution still path. width x height is the RAW mode; y is
 * width x height and u, v are width/2 x height/2 planar, full range.
 * 1. raw10_to_i420_full_rows(): demosaic RAW rows [row0, row1), both even.
 * 2. raw10_full_chroma() on u and on v, and raw10_full_luma_rows(stage 0)
 *    from y into a scratch plane (denoise).
 * 3. raw10_full_luma_rows(stage 1) from scratch back into y (sharpen).
 * Within a step, row bands and planes may run in parallel.
 * raw10_full_finish() runs steps 2 and 3 serially. */
bool raw10_to_i420_full_rows(const uint8_t *raw, size_t raw_size, size_t stride,
                             size_t width, size_t height, enum raw10_bayer bayer,
                             const struct raw10_isp *isp, size_t row0, size_t row1,
                             struct camera_plane y, struct camera_plane u,
                             struct camera_plane v);

bool raw10_full_chroma(const struct raw10_isp *isp, size_t width, size_t height,
                       struct camera_plane c);

bool raw10_full_luma_rows(const struct raw10_isp *isp, size_t width, size_t height, int stage,
                          struct camera_plane src, struct camera_plane dst,
                          size_t row0, size_t row1);

/* Band-parallel preview: raw10_to_yuv420_tuned() on bands of whole 4-row
 * blocks with the isp filters off, then raw10_smooth_plane() on each planar
 * chroma plane (the same [1 2 1] pass as the interleaved filter) and
 * raw10_preview_luma_rows() stage 0 (denoise, y into scratch) and stage 1
 * (sharpen, scratch into y) on row bands of the half-size luma. */
bool raw10_preview_luma_rows(const struct raw10_isp *isp, size_t width, size_t height, int stage,
                             struct camera_plane src, struct camera_plane dst,
                             size_t row0, size_t row1);

bool raw10_smooth_plane(struct camera_plane p, size_t width, size_t height);

bool raw10_full_finish(const struct raw10_isp *isp, size_t width, size_t height,
                       struct camera_plane y, struct camera_plane u, struct camera_plane v,
                       struct camera_plane scratch);

#ifdef __cplusplus
}
#endif
