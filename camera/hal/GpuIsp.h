// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "raw10.h"

namespace camss {

// One preview frame for GpuIsp::convert(): a packed RAW10 mode in, half-size
// planar YUV 4:2:0 out (the layout of Preview::convert()).
struct GpuFrame {
    const uint8_t* raw = nullptr;
    size_t len = 0;
    int dmabuf = -1;  // the RAW buffer as a dma-buf (read in place), or -1 (copied)
    unsigned width = 0, height = 0, stride = 0;
    raw10_bayer bayer = RAW10_RGGB;
    const raw10_isp* isp = nullptr;
    uint8_t* y = nullptr;
    size_t yStride = 0;
    uint8_t* cb = nullptr;
    uint8_t* cr = nullptr;
    size_t cStride = 0;
};

// The preview conversion as Vulkan compute passes. Its output bytes equal the
// CPU path's (raw10_to_yuv420_tuned with the filters off, raw10_smooth_plane()
// on each chroma plane, raw10_preview_luma_rows() stages 0 and 1). One per
// process; thread-safe.
class GpuIsp {
  public:
    static GpuIsp& instance();
    // Sets up the device on first use; false if there is no usable GPU.
    bool available();
    // False if the GPU is unavailable or a step failed: the caller then runs
    // the CPU path. After a GPU error the instance stays off.
    bool convert(const GpuFrame& f);
    // Forgets imported dma-bufs (call when the V4L2 buffers are freed).
    void releaseImports();
    // Turns the GPU path off for the rest of the process.
    void disable();
    // Per-pass GPU times in Timing::passMs (timestamp queries; self-test).
    void setProfiling(bool on);
    // For logs: device name, and whether frames are read in place.
    std::string describe();

    struct Timing {
        unsigned frames = 0;
        double gpuMs = 0.0, copyMs = 0.0, totalMs = 0.0;
        unsigned zeroCopy = 0;
        double passMs[4] = {0.0, 0.0, 0.0, 0.0};  // demosaic, chroma, denoise, sharpen
    };
    // Totals since the last call.
    Timing takeTiming();

  private:
    GpuIsp();
    ~GpuIsp();
    struct Impl;
    std::mutex lock;
    std::unique_ptr<Impl> impl;
};

}  // namespace camss
