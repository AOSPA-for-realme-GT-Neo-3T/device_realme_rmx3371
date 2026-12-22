// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <linux/media.h>
#include <linux/videodev2.h>
#include <algorithm>
#include <array>
#include <string>
#include <vector>
#include "raw10.h"
#include "OmniExposure.h"
#include "Autofocus.h"

namespace camss {
struct Mode {
    const char *sensor, *phy;
    unsigned width, height, stride, code, fourcc;
    raw10_bayer pattern;
    int black;
};
const Mode& mode(int id);
// Nominal optics per internal sensor id, for the view angle apps derive from
// ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS and ANDROID_SENSOR_INFO_PHYSICAL_SIZE
// (not calibrated). Physical size is the active array: width x pixel pitch of the
// sensor's full resolution. maxZoom is the digital zoom limit.
struct Optics {
    float focalMm, aperture, widthMm, heightMm, maxZoom;
};
inline Optics optics(int id) {
    switch (id) {
    case 1: return {3.33f, 2.45f, 4.656f, 3.496f, 4.0f};  // IMX471 front, 4656x3496 at 1.0 um
    case 2: return {4.71f, 1.79f, 6.474f, 4.855f, 8.0f};  // OV64B main, 9248x6936 at 0.7 um
    case 3: return {1.81f, 2.40f, 2.800f, 2.100f, 4.0f};  // OV02B10 macro, 1600x1200 at 1.75 um
    default: return {1.35f, 2.20f, 3.656f, 2.742f, 4.0f};  // HI846 ultra wide (119 deg diagonal), 3264x2448 at 1.12 um
    }
}
// Largest JPEG: the full sensor mode, trimmed to exact 4:3 when it is a few
// rows taller (CameraX only takes exact 4:3 for sizes that are not mod 16, so
// IMX471's 2328x1748 left the front camera at 1024x768).
inline void fullJpegSize(const Mode& m, unsigned* w, unsigned* h) {
    const unsigned h43 = m.width / 4 * 3;
    *w = m.width;
    *h = (m.width % 4 == 0 && h43 <= m.height && m.height - h43 <= 8) ? h43 : m.height;
}
struct Graph {
    std::string media, video;
    std::array<media_entity_desc,5> entities{};
    bool discover(int id);
};
// One request's AF controls (ANDROID_CONTROL_AF_* values). The region is in
// active-array coordinates, which are the RAW frame's (the sensor mode).
struct AfControl {
    uint8_t mode = 0, trigger = 0;
    bool region = false;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};
// AF result of one request: ANDROID_CONTROL_AF_STATE_*, ANDROID_LENS_STATE_*
// and the lens position in uncalibrated diopters.
struct AfReport {
    uint8_t state = 0, lensState = 0;
    float diopters = 0.0f;
};
// ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE of the camera with a lens.
constexpr float kMinFocusDiopters = 10.0f;
// Only the main camera (OV64B, internal id 2) has a lens actuator (AK7375C).
constexpr bool hasFocusLens(int id) { return id == 2; }
class Route {
  public:
    Route() = default;
    Route(const Route&) = delete;
    Route& operator=(const Route&) = delete;
    ~Route() { reset(); }
    bool start(int id, int video);
    void reset();
    bool meteringSettled() const {
        return (sensorId < 0 || sensorId > 3) ||
               exposure.state() == OmniExposure::State::Stable;
    }
    // Request thread, in request order: applies the request's AF controls,
    // runs AE and AF on its RAW frame (null: no usable frame, e.g. muted) and
    // returns the AF result for that request.
    AfReport process(const AfControl& ctl, const uint8_t* data, size_t len, int64_t frameNs);
    // For the flash: the exposure the scene needs (OmniExposure::need) and
    // the current exposure time (9.5 us lines, as settleNs()).
    double exposureNeed() const { return exposure.need(); }
    int64_t exposureNs() const {
        return std::min<int64_t>(45000000, int64_t{exposure.exposureLines()} * 9500);
    }
  private:
    void meter(const uint8_t* data, size_t len);
    int64_t settleNs(const Mode& m) const;
    int openLensSubdev();
    int fd = -1;
    int sensor = -1, sensorId = -1;
    int lens = -1;
    OmniExposure exposure;
    bool gainChanged = false, linesChanged = false;
    int originalGain = 0, originalExposure = 0;
    unsigned enabled = 0;
    media_link_desc links[2]{};
    // Contrast AF (OV64B + AK7375C); fixed focus elsewhere.
    Autofocus af;
    int win[4]{};
    bool lensWriteFailed = false;
};
bool format(int fd, const Mode& m, v4l2_format *fmt);
// CAMSS uses the multi-planar API with one packed plane. Keep plane storage
// alive through QUERYBUF/DQBUF and the matching QBUF.
struct Buffer : v4l2_buffer {
    v4l2_plane plane{};
    explicit Buffer(unsigned i=0) : v4l2_buffer{} {
        index=i;
        type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        memory=V4L2_MEMORY_MMAP;
        length=1;
        m.planes=&plane;
    }
    Buffer(const Buffer&)=delete;
    Buffer& operator=(const Buffer&)=delete;
};
int dequeue(int fd, v4l2_buffer *buf);
class Preview {
  public:
    // The half-size preview of one RAW frame: on the GPU when it can (dmabuf:
    // the RAW buffer as a dma-buf, which the GPU then reads in place; -1: the
    // GPU gets a copy), else on the CPU. Both give the same bytes: the first
    // GPU frames and then every kGpuCheckEvery-th are checked against the CPU.
    int convert(unsigned fourcc, const uint8_t *raw, size_t len, unsigned width, unsigned height,
                void *y, size_t yStride, void *cb, void *cr, size_t cStride, int dmabuf = -1);
    // false: the CPU path only (the self-test's reference).
    void useGpu(bool on) { gpu = on; }
    // Full-resolution I420 (width x height of the sensor mode) for still
    // captures, using the tone curve kept up to date by convert().
    int convertFull(unsigned fourcc, const uint8_t *raw, size_t len, unsigned width,
                    unsigned height, void *y, size_t yStride, void *cb, void *cr,
                    size_t cStride);
  private:
    raw10_curve curve{};
    unsigned frame = 0;
    std::vector<uint8_t> uv;
    std::vector<uint8_t> fullScratch;
    std::vector<uint8_t> yScratch;
    static constexpr unsigned kGpuCheckEvery = 300, kGpuLogEvery = 300;  // ~10 s at 30 fps
    int convertCpu(const Mode& m, const uint8_t *raw, const raw10_isp& isp, unsigned w,
                   unsigned h, uint8_t *y, size_t pitch, uint8_t *cb, uint8_t *cr, size_t cp);
    int checkAgainstCpu(const Mode& m, const uint8_t *raw, const raw10_isp& isp, unsigned w,
                        unsigned h, uint8_t *y, size_t pitch, uint8_t *cb, uint8_t *cr,
                        size_t cp);
    bool gpu = true;
    unsigned gpuFrames = 0, gpuChecks = 0;
    std::vector<uint8_t> check;
};
// --check-gpu: the GPU against the CPU path on synthetic frames of every mode,
// the RAW in a dma-buf as from the camera. 0: the same bytes everywhere,
// 2: no usable GPU (the preview runs on the CPU), 1: a difference.
int checkGpu();
}
