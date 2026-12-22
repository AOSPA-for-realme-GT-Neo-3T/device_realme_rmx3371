// SPDX-License-Identifier: Apache-2.0
#include "raw10_private.h"
#include <stdlib.h>
#include <string.h>

static inline int clamp8(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : v);
}

static inline bool valid_bayer(enum raw10_bayer bayer)
{
    return bayer == RAW10_BGGR || bayer == RAW10_GBRG ||
           bayer == RAW10_RGGB || bayer == RAW10_GRBG;
}

static inline void unpack_rgb(const uint8_t *a, const uint8_t *b, unsigned dx,
                              enum raw10_bayer bayer,
                              unsigned *r10, unsigned *g10, unsigned *b10)
{
    const bool green_diag_00 = (bayer == RAW10_GBRG || bayer == RAW10_GRBG);
    const bool swap_rb = (bayer == RAW10_RGGB || bayer == RAW10_GRBG);
    const unsigned i = dx + (green_diag_00 ? 1u : 0u);
    const unsigned j = i ^ 1u;
    const unsigned c0 = sample(b, j);
    const unsigned c1 = sample(a, i);
    *g10 = (sample(a, j) + sample(b, i) + 1) / 2;
    *r10 = swap_rb ? c1 : c0;
    *b10 = swap_rb ? c0 : c1;
}

bool raw10_to_yuv420(const uint8_t *raw, size_t raw_size, size_t stride,
                     size_t width, size_t height, enum raw10_bayer bayer,
                     const struct raw10_curve *curve, enum yuv420_order order,
                     struct camera_plane y, struct camera_plane uv)
{
    if (!raw || !y.data || !uv.data || (width | height) % 4 ||
        width / 4 > SIZE_MAX / 5 ||
        !valid_bayer(bayer) ||
        (order != YUV420_NV12 && order != YUV420_NV21) ||
        !fits(raw_size, stride, width / 4 * 5, height) ||
        !fits(y.size, y.stride, width / 2, height / 2) ||
        !fits(uv.size, uv.stride, width / 2, height / 4))
        return false;

    const unsigned u = order == YUV420_NV12 ? 0 : 1;
    for (size_t row = 0; row < height; row += 4) {
        uint8_t *chroma = uv.data + (row / 4) * uv.stride;
        for (size_t col = 0; col < width; col += 4) {
            int rs = 0, gs = 0, bs = 0;
            for (unsigned dy = 0; dy < 4; dy += 2) {
                const uint8_t *a = raw + (row + dy) * stride + col / 4 * 5;
                const uint8_t *b = a + stride;
                uint8_t *luma = y.data + ((row + dy) / 2) * y.stride + col / 2;
                for (unsigned dx = 0; dx < 4; dx += 2) {
                    unsigned r10, g10, b10;
                    unpack_rgb(a, b, dx, bayer, &r10, &g10, &b10);
                    int r = curve ? curve->red[r10] : r10 >> 2;
                    int g = curve ? curve->green[g10] : g10 >> 2;
                    int bl = curve ? curve->blue[b10] : b10 >> 2;
                    luma[dx / 2] = (uint8_t)((77 * r + 150 * g + 29 * bl + 128) >> 8);
                    rs += r;
                    gs += g;
                    bs += bl;
                }
            }
            chroma[col / 2 + u] =
                (uint8_t)clamp8((128 * 1024 - 43 * rs - 85 * gs + 128 * bs + 512) / 1024);
            chroma[col / 2 + (u ^ 1)] =
                (uint8_t)clamp8((128 * 1024 + 128 * rs - 107 * gs - 21 * bs + 512) / 1024);
        }
    }
    return true;
}

static void smooth_uv_3x3(struct camera_plane uv, size_t uw, size_t uh)
{
    if (uw < 3 || uh < 3) return;
    for (size_t r = 0; r < uh; ++r) {
        uint8_t *line = uv.data + r * uv.stride;
        int pu = line[0], pv = line[1];
        for (size_t c = 1; c + 1 < uw; ++c) {
            int cu = line[c * 2], cv = line[c * 2 + 1];
            int nu = line[(c + 1) * 2], nv = line[(c + 1) * 2 + 1];
            line[c * 2] = (uint8_t)((pu + 2 * cu + nu + 2) >> 2);
            line[c * 2 + 1] = (uint8_t)((pv + 2 * cv + nv + 2) >> 2);
            pu = cu;
            pv = cv;
        }
    }
    for (size_t c = 0; c < uw; ++c) {
        size_t off = c * 2;
        int pu = uv.data[off], pv = uv.data[off + 1];
        for (size_t r = 1; r + 1 < uh; ++r) {
            uint8_t *cur = uv.data + r * uv.stride + off;
            uint8_t *nxt = uv.data + (r + 1) * uv.stride + off;
            int cu = cur[0], cv = cur[1];
            cur[0] = (uint8_t)((pu + 2 * cu + nxt[0] + 2) >> 2);
            cur[1] = (uint8_t)((pv + 2 * cv + nxt[1] + 2) >> 2);
            pu = cu;
            pv = cv;
        }
    }
}

static void denoise_y_edge_preserving(struct camera_plane y, size_t yw, size_t yh, int thresh)
{
    if (thresh <= 0 || yw < 3 || yh < 3) return;
    /* Thresholds were tuned on limited-range luma; luma is now full range. */
    thresh = (thresh * 255 + 109) / 219;
    const size_t s = y.stride;
    for (size_t r = 1; r + 1 < yh; ++r) {
        uint8_t *prev = y.data + (r - 1) * s;
        uint8_t *cur = y.data + r * s;
        uint8_t *next = y.data + (r + 1) * s;
        int left = cur[0];
        for (size_t c = 1; c + 1 < yw; ++c) {
            int center = cur[c];
            int nb[4] = { left, cur[c + 1], prev[c], next[c] };
            int sum = center * 2;
            int wt = 2;
            for (int k = 0; k < 4; ++k) {
                int d = nb[k] - center;
                if (d >= -thresh && d <= thresh) {
                    sum += nb[k];
                    ++wt;
                }
            }
            left = center;
            cur[c] = (uint8_t)((sum + wt / 2) / wt);
        }
    }
}

static void sharpen_y_inplace(struct camera_plane y, size_t yw, size_t yh, int gain_q8)
{
    if (gain_q8 <= 0 || yw < 3 || yh < 3) return;
    const size_t s = y.stride;
    for (size_t r = 1; r + 1 < yh; ++r) {
        uint8_t *prev = y.data + (r - 1) * s;
        uint8_t *cur = y.data + r * s;
        uint8_t *next = y.data + (r + 1) * s;
        int left = cur[0];
        for (size_t c = 1; c + 1 < yw; ++c) {
            int center = cur[c];
            int blur = (left + cur[c + 1] + prev[c] + next[c] + 2) >> 2;
            int diff = center - blur;
            left = center;
            if (diff > 10 || diff < -10) { /* 9 in limited range */
                int out = center + ((diff * gain_q8) >> 8);
                cur[c] = (uint8_t)clamp8(out);
            }
        }
    }
}

bool raw10_to_yuv420_tuned(const uint8_t *raw, size_t raw_size, size_t stride,
                           size_t width, size_t height, enum raw10_bayer bayer,
                           const struct raw10_isp *isp, enum yuv420_order order,
                           struct camera_plane y, struct camera_plane uv)
{
    if (!isp)
        return raw10_to_yuv420(raw, raw_size, stride, width, height, bayer, NULL, order, y, uv);
    if (!raw || !y.data || !uv.data || (width | height) % 4 ||
        width / 4 > SIZE_MAX / 5 ||
        !valid_bayer(bayer) ||
        (order != YUV420_NV12 && order != YUV420_NV21) ||
        !fits(raw_size, stride, width / 4 * 5, height) ||
        !fits(y.size, y.stride, width / 2, height / 2) ||
        !fits(uv.size, uv.stride, width / 2, height / 4))
        return false;

    const struct raw10_curve *curve = isp->curve;
    const int16_t *m = isp->ccm_q8;
    const int sat = isp->sat_q8 > 0 ? isp->sat_q8 : 256;
    const unsigned u = order == YUV420_NV12 ? 0 : 1;
    /* An identity CCM leaves 8-bit values unchanged: skip it. */
    const bool identity = m[0] == 256 && m[4] == 256 && m[8] == 256 && !m[1] && !m[2] &&
                          !m[3] && !m[5] && !m[6] && !m[7];

    for (size_t row = 0; row < height; row += 4) {
        uint8_t *chroma = uv.data + (row / 4) * uv.stride;
        for (size_t col = 0; col < width; col += 4) {
            int rs = 0, gs = 0, bs = 0;
            for (unsigned dy = 0; dy < 4; dy += 2) {
                const uint8_t *a = raw + (row + dy) * stride + col / 4 * 5;
                const uint8_t *b = a + stride;
                uint8_t *luma = y.data + ((row + dy) / 2) * y.stride + col / 2;
                for (unsigned dx = 0; dx < 4; dx += 2) {
                    unsigned r10, g10, b10;
                    unpack_rgb(a, b, dx, bayer, &r10, &g10, &b10);
                    int r0 = curve ? curve->red[r10] : (int)(r10 >> 2);
                    int g0 = curve ? curve->green[g10] : (int)(g10 >> 2);
                    int b0 = curve ? curve->blue[b10] : (int)(b10 >> 2);
                    int r = r0, g = g0, bl = b0;
                    if (!identity) {
                        r = clamp8((m[0] * r0 + m[1] * g0 + m[2] * b0 + 128) >> 8);
                        g = clamp8((m[3] * r0 + m[4] * g0 + m[5] * b0 + 128) >> 8);
                        bl = clamp8((m[6] * r0 + m[7] * g0 + m[8] * b0 + 128) >> 8);
                    }
                    luma[dx / 2] = (uint8_t)((77 * r + 150 * g + 29 * bl + 128) >> 8);
                    rs += r;
                    gs += g;
                    bs += bl;
                }
            }
            const int cbn = -43 * rs - 85 * gs + 128 * bs;
            const int crn = 128 * rs - 107 * gs - 21 * bs;
            int cb = (cbn + (cbn >= 0 ? 512 : -512)) / 1024;
            int cr = (crn + (crn >= 0 ? 512 : -512)) / 1024;
            cb = (cb * sat + (cb >= 0 ? 128 : -128)) / 256;
            cr = (cr * sat + (cr >= 0 ? 128 : -128)) / 256;
            chroma[col / 2 + u] = (uint8_t)clamp8(128 + cb);
            chroma[col / 2 + (u ^ 1)] = (uint8_t)clamp8(128 + cr);
        }
    }
    if (isp->denoise_uv) {
        smooth_uv_3x3(uv, width / 4, height / 4);
    }
    if (isp->denoise_y_thresh > 0) {
        denoise_y_edge_preserving(y, width / 2, height / 2, isp->denoise_y_thresh);
    }
    if (isp->sharpen_q8 > 0) {
        sharpen_y_inplace(y, width / 2, height / 2, isp->sharpen_q8);
    }
    return true;
}

/* ---- Full-resolution path, used for still captures ----
 *
 * Malvar-He-Cutler gradient-corrected interpolation (5x5, integer /16) on the
 * linear RAW10 samples, then the same curve, CCM and YCbCr maths as the 2x2
 * preview path. Edges are mirrored with Bayer parity kept. */

enum px_type { PX_R, PX_GR, PX_GB, PX_B }; /* GR: green on a red row, GB: on a blue row */

static inline int clamp10(int v)
{
    return v < 0 ? 0 : (v > 1023 ? 1023 : v);
}

static void bayer_types(enum raw10_bayer bayer, unsigned char t[2][2])
{
    /* t[y & 1][x & 1] */
    switch (bayer) {
    case RAW10_RGGB: t[0][0] = PX_R;  t[0][1] = PX_GR; t[1][0] = PX_GB; t[1][1] = PX_B;  break;
    case RAW10_BGGR: t[0][0] = PX_B;  t[0][1] = PX_GB; t[1][0] = PX_GR; t[1][1] = PX_R;  break;
    case RAW10_GBRG: t[0][0] = PX_GB; t[0][1] = PX_B;  t[1][0] = PX_R;  t[1][1] = PX_GR; break;
    default:         t[0][0] = PX_GR; t[0][1] = PX_R;  t[1][0] = PX_B;  t[1][1] = PX_GB; break;
    }
}

static size_t mirror_index(long i, size_t n)
{
    if (i < 0) return (size_t)(-i);
    if ((size_t)i >= n) return 2 * n - 2 - (size_t)i;
    return (size_t)i;
}

/* Unpacks one RAW10 row into dst[2 .. width+1], with two mirrored samples on each side. */
static void unpack_row(const uint8_t *src, size_t width, uint16_t *dst)
{
    uint16_t *d = dst + 2;
    for (size_t x = 0; x < width; x += 4) {
        const uint8_t *g = src + x / 4 * 5;
        const unsigned lo = g[4];
        d[x] = (uint16_t)((g[0] << 2) | (lo & 3));
        d[x + 1] = (uint16_t)((g[1] << 2) | ((lo >> 2) & 3));
        d[x + 2] = (uint16_t)((g[2] << 2) | ((lo >> 4) & 3));
        d[x + 3] = (uint16_t)((g[3] << 2) | ((lo >> 6) & 3));
    }
    dst[0] = d[2];
    dst[1] = d[1];
    d[width] = d[width - 2];
    d[width + 1] = d[width - 3];
}

/* r[0..4] are rows y-2..y+2, each pointing at sample x=0 of a padded row. */
static inline void mhc_pixel(const uint16_t *const r[5], size_t x, unsigned type,
                             int *R, int *G, int *B)
{
    const uint16_t *m2 = r[0], *m1 = r[1], *c0 = r[2], *p1 = r[3], *p2 = r[4];
    const int c = c0[x];
    const int diag = m1[x - 1] + m1[x + 1] + p1[x - 1] + p1[x + 1];
    if (type == PX_R || type == PX_B) {
        const int far = m2[x] + p2[x] + c0[x - 2] + c0[x + 2];
        const int g = (8 * c + 4 * (m1[x] + p1[x] + c0[x - 1] + c0[x + 1]) - 2 * far + 8) >> 4;
        const int o = (12 * c + 4 * diag - 3 * far + 8) >> 4;
        *G = g;
        if (type == PX_R) { *R = c; *B = o; } else { *B = c; *R = o; }
    } else {
        const int vfar = m2[x] + p2[x], hfar = c0[x - 2] + c0[x + 2];
        const int h = (10 * c + 8 * (c0[x - 1] + c0[x + 1]) - 2 * hfar - 2 * diag + vfar + 8) >> 4;
        const int v = (10 * c + 8 * (m1[x] + p1[x]) - 2 * vfar - 2 * diag + hfar + 8) >> 4;
        *G = c;
        if (type == PX_GR) { *R = h; *B = v; } else { *B = h; *R = v; }
    }
}

bool raw10_to_i420_full_rows(const uint8_t *raw, size_t raw_size, size_t stride,
                             size_t width, size_t height, enum raw10_bayer bayer,
                             const struct raw10_isp *isp, size_t row0, size_t row1,
                             struct camera_plane y, struct camera_plane u,
                             struct camera_plane v)
{
    if (!raw || !y.data || !u.data || !v.data || (width | height) % 4 ||
        width < 8 || height < 8 || width / 4 > SIZE_MAX / 5 || !valid_bayer(bayer) ||
        (row0 | row1) % 2 || row0 >= row1 || row1 > height ||
        !fits(raw_size, stride, width / 4 * 5, height) ||
        !fits(y.size, y.stride, width, height) ||
        !fits(u.size, u.stride, width / 2, height / 2) ||
        !fits(v.size, v.stride, width / 2, height / 2))
        return false;

    static const int16_t identity[9] = { 256, 0, 0, 0, 256, 0, 0, 0, 256 };
    const struct raw10_curve *curve = isp ? isp->curve : NULL;
    const int16_t *m = isp ? isp->ccm_q8 : identity;
    const bool use_ccm = memcmp(m, identity, sizeof(identity)) != 0;
    const int sat = isp && isp->sat_q8 > 0 ? isp->sat_q8 : 256;
    unsigned char types[2][2];
    bayer_types(bayer, types);

    const size_t pw = width + 4, cw = width / 2;
    uint16_t *ring = malloc(6 * pw * sizeof(*ring));
    int *sums = malloc(3 * cw * sizeof(*sums));
    if (!ring || !sums) {
        free(ring);
        free(sums);
        return false;
    }

    long loaded = (long)row0 - 3; /* last logical row unpacked into the ring */
    for (size_t row = row0; row < row1; row += 2) {
        while (loaded < (long)row + 3) {
            ++loaded;
            unpack_row(raw + mirror_index(loaded, height) * stride, width,
                       ring + (size_t)((loaded + 12) % 6) * pw);
        }
        memset(sums, 0, 3 * cw * sizeof(*sums));
        for (unsigned dy = 0; dy < 2; ++dy) {
            const size_t yy = row + dy;
            const uint16_t *r[5];
            for (int k = 0; k < 5; ++k)
                r[k] = ring + (size_t)(((long)yy - 2 + k + 12) % 6) * pw + 2;
            uint8_t *luma = y.data + yy * y.stride;
            const unsigned t0 = types[yy & 1][0], t1 = types[yy & 1][1];
            for (size_t x = 0; x < width; ++x) {
                int R, G, B;
                mhc_pixel(r, x, (x & 1) ? t1 : t0, &R, &G, &B);
                R = clamp10(R);
                G = clamp10(G);
                B = clamp10(B);
                int r0 = curve ? curve->red[R] : R >> 2;
                int g0 = curve ? curve->green[G] : G >> 2;
                int b0 = curve ? curve->blue[B] : B >> 2;
                if (use_ccm) {
                    const int rr = clamp8((m[0] * r0 + m[1] * g0 + m[2] * b0 + 128) >> 8);
                    const int gg = clamp8((m[3] * r0 + m[4] * g0 + m[5] * b0 + 128) >> 8);
                    const int bb = clamp8((m[6] * r0 + m[7] * g0 + m[8] * b0 + 128) >> 8);
                    r0 = rr;
                    g0 = gg;
                    b0 = bb;
                }
                luma[x] = (uint8_t)((77 * r0 + 150 * g0 + 29 * b0 + 128) >> 8);
                int *s = sums + (x / 2) * 3;
                s[0] += r0;
                s[1] += g0;
                s[2] += b0;
            }
        }
        uint8_t *cu = u.data + (row / 2) * u.stride;
        uint8_t *cv = v.data + (row / 2) * v.stride;
        for (size_t c = 0; c < cw; ++c) {
            const int *s = sums + c * 3;
            const int cbn = -43 * s[0] - 85 * s[1] + 128 * s[2];
            const int crn = 128 * s[0] - 107 * s[1] - 21 * s[2];
            int cb = (cbn + (cbn >= 0 ? 512 : -512)) / 1024;
            int cr = (crn + (crn >= 0 ? 512 : -512)) / 1024;
            cb = (cb * sat + (cb >= 0 ? 128 : -128)) / 256;
            cr = (cr * sat + (cr >= 0 ? 128 : -128)) / 256;
            cu[c] = (uint8_t)clamp8(128 + cb);
            cv[c] = (uint8_t)clamp8(128 + cr);
        }
    }
    free(ring);
    free(sums);
    return true;
}

/* Separable [1 2 1]/4 smoothing of one planar chroma plane, row-major passes only. */
static void smooth_plane_3x3(struct camera_plane p, size_t w, size_t h)
{
    if (w < 3 || h < 3) return;
    uint8_t *buf = malloc(2 * w);
    if (!buf) return;
    for (size_t r = 0; r < h; ++r) {
        uint8_t *line = p.data + r * p.stride;
        int prev = line[0];
        for (size_t c = 1; c + 1 < w; ++c) {
            const int cur = line[c];
            line[c] = (uint8_t)((prev + 2 * cur + line[c + 1] + 2) >> 2);
            prev = cur;
        }
    }
    uint8_t *prev = buf, *save = buf + w;
    memcpy(prev, p.data, w);
    for (size_t r = 1; r + 1 < h; ++r) {
        uint8_t *cur = p.data + r * p.stride;
        const uint8_t *next = cur + p.stride;
        memcpy(save, cur, w);
        for (size_t c = 0; c < w; ++c)
            cur[c] = (uint8_t)((prev[c] + 2 * save[c] + next[c] + 2) >> 2);
        uint8_t *t = prev;
        prev = save;
        save = t;
    }
    free(buf);
}

bool raw10_full_chroma(const struct raw10_isp *isp, size_t width, size_t height,
                       struct camera_plane c)
{
    if (!c.data || (width | height) % 4 || !fits(c.size, c.stride, width / 2, height / 2))
        return false;
    /* Per-pixel demosaic leaves finer colour noise than the 2x2 preview
     * path; two passes make a 5-tap binomial. */
    if (isp && isp->denoise_uv)
        for (int pass = 0; pass < 2; ++pass)
            smooth_plane_3x3(c, width / 2, height / 2);
    return true;
}

/* Reads only src, so row bands can run in parallel. stage 0 is the
 * edge-preserving luma denoise (thresh in full-range codes), stage 1 the
 * coring sharpen. */
static bool luma_rows(int thresh, int gain, size_t width, size_t height, int stage,
                      struct camera_plane src, struct camera_plane dst, size_t row0, size_t row1)
{
    if (!src.data || !dst.data || src.data == dst.data || width < 3 || height < 3 ||
        row0 >= row1 || row1 > height || (stage != 0 && stage != 1) ||
        !fits(src.size, src.stride, width, height) || !fits(dst.size, dst.stride, width, height))
        return false;
    static const int recip[7] = { 0, 65536, 32768, 21845, 16384, 13107, 10923 };
    for (size_t r = row0; r < row1; ++r) {
        const uint8_t *cur = src.data + r * src.stride;
        uint8_t *out = dst.data + r * dst.stride;
        if (r == 0 || r + 1 == height || (stage == 0 ? thresh <= 0 : gain <= 0)) {
            memcpy(out, cur, width);
            continue;
        }
        const uint8_t *prev = cur - src.stride, *next = cur + src.stride;
        out[0] = cur[0];
        out[width - 1] = cur[width - 1];
        if (stage == 0) {
            const unsigned span = 2u * (unsigned)thresh;
            for (size_t c = 1; c + 1 < width; ++c) {
                const int center = cur[c];
                const int nb[4] = { cur[c - 1], cur[c + 1], prev[c], next[c] };
                int sum = center * 2, wt = 2;
                for (int k = 0; k < 4; ++k) {
                    const int in = (unsigned)(nb[k] - center + thresh) <= span;
                    sum += in ? nb[k] : 0;
                    wt += in;
                }
                out[c] = (uint8_t)((sum * recip[wt] + 32768) >> 16);
            }
        } else {
            for (size_t c = 1; c + 1 < width; ++c) {
                const int center = cur[c];
                const int blur = (cur[c - 1] + cur[c + 1] + prev[c] + next[c] + 2) >> 2;
                const int diff = center - blur;
                out[c] = (uint8_t)(diff > 10 || diff < -10 ? clamp8(center + ((diff * gain) >> 8))
                                                           : center);
            }
        }
    }
    return true;
}

bool raw10_full_luma_rows(const struct raw10_isp *isp, size_t width, size_t height, int stage,
                          struct camera_plane src, struct camera_plane dst,
                          size_t row0, size_t row1)
{
    int thresh = 0, gain = 0;
    if (isp && stage == 0 && isp->denoise_y_thresh > 0) {
        /* No 2x2 averaging here, so per-pixel grain is about 1.5x the preview's;
         * then the same limited-to-full range rescale as the preview filter. */
        thresh = isp->denoise_y_thresh * 3 / 2;
        thresh = (thresh * 255 + 109) / 219;
    }
    if (isp && stage == 1) gain = isp->sharpen_q8;
    return luma_rows(thresh, gain, width, height, stage, src, dst, row0, row1);
}

bool raw10_preview_luma_rows(const struct raw10_isp *isp, size_t width, size_t height, int stage,
                             struct camera_plane src, struct camera_plane dst,
                             size_t row0, size_t row1)
{
    int thresh = 0, gain = 0;
    if (isp && stage == 0 && isp->denoise_y_thresh > 0)
        thresh = (isp->denoise_y_thresh * 255 + 109) / 219; /* tuned on limited range */
    if (isp && stage == 1) gain = isp->sharpen_q8;
    return luma_rows(thresh, gain, width, height, stage, src, dst, row0, row1);
}

bool raw10_smooth_plane(struct camera_plane p, size_t width, size_t height)
{
    if (!p.data || !width || !height || !fits(p.size, p.stride, width, height)) return false;
    smooth_plane_3x3(p, width, height);
    return true;
}

bool raw10_full_finish(const struct raw10_isp *isp, size_t width, size_t height,
                       struct camera_plane y, struct camera_plane u, struct camera_plane v,
                       struct camera_plane scratch)
{
    return raw10_full_chroma(isp, width, height, u) && raw10_full_chroma(isp, width, height, v) &&
           raw10_full_luma_rows(isp, width, height, 0, y, scratch, 0, height) &&
           raw10_full_luma_rows(isp, width, height, 1, scratch, y, 0, height);
}
