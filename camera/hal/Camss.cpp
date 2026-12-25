// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "SpartanCamss"
#include "Camss.h"
#include "GpuIsp.h"
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <sys/mman.h>
#include <chrono>
#include <cstdio>
#include <time.h>
#include <android-base/unique_fd.h>
#include <linux/media-bus-format.h>
#include <linux/v4l2-subdev.h>
#include <log/log.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <libyuv.h>
#include <functional>
#include <thread>

namespace camss {
using android::base::unique_fd;
static std::atomic_bool active{false};
const Mode& mode(int id) {
    // Live-verified black level = 64 for all four sensors.
    // Live Bayer correlation proved IMX471 emits GBRG/GRBG diagonal (00,11)
    // while keeping V4L2 fourcc/mbus aligned with the kernel imx471 driver.
    static const Mode imx{"imx471 ", "msm_csiphy4", 2328,1748,2912,
        MEDIA_BUS_FMT_SBGGR10_1X10,V4L2_PIX_FMT_SBGGR10P,RAW10_BGGR,64};
    static const Mode hi{"hi846 ", "msm_csiphy0", 3264,2448,4080,
        MEDIA_BUS_FMT_SGBRG10_1X10,V4L2_PIX_FMT_SGBRG10P,RAW10_GBRG,64};
    // These are internal sensor indices. The provider assigns public Android IDs.
    static const Mode main{"ov64b ", "msm_csiphy2", 4624,3468,5792,
        MEDIA_BUS_FMT_SBGGR10_1X10,V4L2_PIX_FMT_SBGGR10P,RAW10_RGGB,64};
    static const Mode macro{"ov02b10 ", "msm_csiphy3", 1600,1200,2000,
        MEDIA_BUS_FMT_SBGGR10_1X10,V4L2_PIX_FMT_SBGGR10P,RAW10_RGGB,64};
    switch (id) {
    case 1: return imx;
    case 2: return main;
    case 3: return macro;
    default: return hi;
    }
}

static std::string node(const media_entity_desc& e, bool video) {
    for (int n=0; n<64; ++n) {
        std::string path = (video ? "/dev/video" : "/dev/v4l-subdev") + std::to_string(n);
        struct stat st{};
        if (!stat(path.c_str(), &st) && S_ISCHR(st.st_mode) &&
            st.st_rdev == makedev(e.dev.major, e.dev.minor)) return path;
    }
    return {};
}

static inline unsigned raw10_sample(const uint8_t* row, unsigned x) {
    const uint8_t* g = row + (x / 4) * 5;
    unsigned i = x & 3;
    return (static_cast<unsigned>(g[i]) << 2) | ((g[4] >> (2 * i)) & 3u);
}

// Mean of the 4 same-phase greens of a 4x4 block, and their mixed second
// difference a - b - c + d, which is almost all noise: E[n^2] = 4 sigma^2.
static inline int greenBox(const uint8_t* raw, unsigned stride, unsigned x, unsigned y,
                           unsigned gx, int& n) {
    const uint8_t* r0 = raw + y * stride;
    const uint8_t* r1 = raw + (y + 2) * stride;
    const int a = raw10_sample(r0, x + gx), b = raw10_sample(r0, x + gx + 2);
    const int c = raw10_sample(r1, x + gx), d = raw10_sample(r1, x + gx + 2);
    n = a - b - c + d;
    return (a + b + c + d) >> 2;
}

// Contrast score of a focus window (RAW coordinates): RMS difference of
// 4x4-block green means between neighbours 4 pixels apart, less what sensor
// noise adds to it, over the mean level above black. Each block mean carries
// sigma^2/4 of noise, so dx^2 + dy^2 carries sigma^2 = E[n^2]/4: without
// removing it a dim, grainy frame scores nearly as high out of focus as in
// focus. meanOut is the mean green level.
static void focusMetric(const uint8_t* raw, size_t len, const Mode& m, const int win[4],
                        double& scoreOut, double& meanOut) {
    scoreOut = 0.0;
    meanOut = m.black;
    if (!raw || len < static_cast<size_t>(m.stride) * m.height) return;
    const unsigned x0 = static_cast<unsigned>(std::max(win[0], 0)) & ~1u;  // keep Bayer phase
    const unsigned y0 = static_cast<unsigned>(std::max(win[1], 0)) & ~1u;
    const unsigned x1 = std::min(static_cast<unsigned>(std::max(win[2], 0)), m.width);
    const unsigned y1 = std::min(static_cast<unsigned>(std::max(win[3], 0)), m.height);
    // A tapped region is small: sample it more densely.
    const unsigned step = x1 > x0 && x1 - x0 < 1200 ? 4u : 6u;
    const unsigned gx = (m.pattern == RAW10_GBRG || m.pattern == RAW10_GRBG) ? 0u : 1u;
    double energy = 0.0, noise = 0.0, sum = 0.0;
    size_t cnt = 0;
    for (unsigned y = y0; y + 8 <= y1; y += step) {
        for (unsigned x = x0; x + 8 <= x1; x += step) {
            int n = 0, nr = 0, nd = 0;
            const int g  = greenBox(raw, m.stride, x, y, gx, n);
            const int gr = greenBox(raw, m.stride, x + 4, y, gx, nr);
            const int gd = greenBox(raw, m.stride, x, y + 4, gx, nd);
            const int dx = gr - g;
            const int dy = gd - g;
            energy += static_cast<double>(dx * dx + dy * dy);
            noise += static_cast<double>(n * n);
            sum += g;
            ++cnt;
        }
    }
    if (!cnt) return;
    const double mean = sum / static_cast<double>(cnt);
    const double contrast = std::max(8.0, mean - static_cast<double>(m.black));
    const double signal = std::max(0.0, (energy - noise / 4.0) / static_cast<double>(cnt));
    scoreOut = std::sqrt(signal) / contrast;
    meanOut = mean;
}

bool Graph::discover(int id) {
    const Mode& m = mode(id);
    const char *names[] = {m.sensor, m.phy, "msm_csid0", "msm_vfe0_rdi0", "msm_vfe0_video0"};
    for (int i=0; i<8; ++i) {
        media = "/dev/media" + std::to_string(i);
        unique_fd dev(open(media.c_str(), O_RDONLY | O_CLOEXEC));
        media_device_info info{};
        if (dev.get()<0 || ioctl(dev.get(), MEDIA_IOC_DEVICE_INFO, &info) ||
            strcmp(info.driver,"qcom-camss")) continue;
        entities = {};
        media_entity_desc e{};
        for (;;) {
            e.id |= MEDIA_ENT_ID_FLAG_NEXT;
            if (ioctl(dev.get(), MEDIA_IOC_ENUM_ENTITIES, &e)) break;
            e.name[sizeof(e.name)-1] = 0;
            for (unsigned j=0; j<entities.size(); ++j) {
                if (j ? !strcmp(e.name,names[j]) : !strncmp(e.name,names[j],strlen(names[j])))
                    entities[j]=e;
            }
        }
        bool found = true;
        for (const auto& ent : entities) found &= ent.id != 0;
        if (found && !(video = node(entities[4],true)).empty()) return true;
    }
    return false;
}

static bool control(int fd, unsigned id, int& value, bool write) {
    v4l2_control ctrl{};
    ctrl.id=id;
    ctrl.value=value;
    if (ioctl(fd,write ? VIDIOC_S_CTRL : VIDIOC_G_CTRL,&ctrl)) return false;
    value=ctrl.value;
    return true;
}

int Route::openLensSubdev() {
    if (fd < 0) return -1;
    media_entity_desc e{};
    for (;;) {
        e.id |= MEDIA_ENT_ID_FLAG_NEXT;
        if (ioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &e)) break;
        e.name[sizeof(e.name) - 1] = 0;
        if (e.type == MEDIA_ENT_F_LENS || !strncmp(e.name, "ak7375", 6)) {
            std::string p = node(e, false);
            if (!p.empty()) {
                int lfd = open(p.c_str(), O_RDWR | O_CLOEXEC);
                if (lfd >= 0) {
                    ALOGI("Opened lens actuator %s at %s", e.name, p.c_str());
                    return lfd;
                }
            }
        }
    }
    return -1;
}

static int64_t monoNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

void Route::meter(const uint8_t* data, size_t len) {
    if (sensor<0 || sensorId<0 || sensorId>3) return;
    const auto& m=mode(sensorId);
    auto before=exposure.state();
    auto state=exposure.update(data,len,m.width,m.height,m.stride,
        m.pattern==RAW10_GBRG || m.pattern==RAW10_GRBG,
        [this](OmniExposure::Control item, int value) {
            const bool gain=item==OmniExposure::Control::Gain;
            const int id=gain ? V4L2_CID_ANALOGUE_GAIN : V4L2_CID_EXPOSURE;
            (gain ? gainChanged : linesChanged)=true;
            int applied=value;
            return control(sensor,id,applied,true) && applied==value;
        });
    if (state==OmniExposure::State::Failed && before!=state)
        ALOGW("Stopping %sexposure control after invalid input or failed write",m.sensor);
}

// The buffer timestamp marks the end of readout. The focus window's first
// row was read out (1 - y0/height) of a frame earlier and exposed for the
// exposure time before that; the VCM needs ~20 ms to settle before then.
int64_t Route::settleNs(const Mode& m) const {
    constexpr int64_t kFrameNs = 33333333, kVcmNs = 20000000, kLineNs = 9500;
    const double fromTop = 1.0 - static_cast<double>(win[1]) / m.height;
    const int64_t expo = std::min<int64_t>(45000000, int64_t{exposure.exposureLines()} * kLineNs);
    return kVcmNs + static_cast<int64_t>(kFrameNs * fromTop) + expo;
}

// The AF window: the request's region (at least an eighth of each side,
// inside the frame), else the centre 40% of the frame.
static void focusWindow(const AfControl& c, const Mode& m, int w[4]) {
    const int W = static_cast<int>(m.width), H = static_cast<int>(m.height);
    int x0 = W * 3 / 10, y0 = H * 3 / 10, x1 = W * 7 / 10, y1 = H * 7 / 10;
    if (c.region) {
        const int ax = std::clamp(c.x0, 0, W), ay = std::clamp(c.y0, 0, H);
        const int bx = std::clamp(c.x1, 0, W), by = std::clamp(c.y1, 0, H);
        if (bx > ax && by > ay) {
            const int rw = std::max(bx - ax, W / 8), rh = std::max(by - ay, H / 8);
            x0 = std::clamp((ax + bx) / 2 - rw / 2, 0, W - rw);
            y0 = std::clamp((ay + by) / 2 - rh / 2, 0, H - rh);
            x1 = x0 + rw;
            y1 = y0 + rh;
        }
    }
    w[0] = x0 & ~1;
    w[1] = y0 & ~1;
    w[2] = x1;
    w[3] = y1;
}

AfReport Route::process(const AfControl& ctl, const uint8_t* data, size_t len, int64_t frameNs) {
    const bool live = sensor >= 0 && sensorId >= 0 && sensorId <= 3;
    const Mode& m = mode(live ? sensorId : 0);
    const bool usable = live && data && len == static_cast<size_t>(m.stride) * m.height;
    if (usable) meter(data, len);
    focusWindow(ctl, m, win);
    uint64_t key = 0;
    for (int i = 0; i < 4; ++i) key |= uint64_t{static_cast<uint16_t>(win[i])} << (16 * i);
    const uint8_t mode0 = af.mode(), state0 = af.state();
    const int code = af.step(ctl.mode, ctl.trigger, key, usable ? frameNs : 0, monoNs(),
            settleNs(m), exposure.state() == OmniExposure::State::Searching,
            [&](double& score, double& level) {
                double mean = 0.0;
                focusMetric(data, len, m, win, score, mean);
                level = std::max(0.0, mean - m.black);
            });
    if (code >= 0 && lens >= 0) {
        int value = code;
        if (!control(lens, V4L2_CID_FOCUS_ABSOLUTE, value, true) && !lensWriteFailed) {
            lensWriteFailed = true;
            ALOGW("AK7375C focus write failed: %s", strerror(errno));
        }
    }
    if (ctl.trigger != Autofocus::kTriggerIdle || af.mode() != mode0)
        ALOGI("AF mode %u trigger %u, %s window %d,%d-%d,%d: state %u -> %u",
              static_cast<unsigned>(af.mode()), static_cast<unsigned>(ctl.trigger),
              ctl.region ? "region" : "default", win[0], win[1], win[2], win[3],
              static_cast<unsigned>(state0), static_cast<unsigned>(af.state()));
    if (af.takeFinished()) {
        const auto& s = af.last();
        char trace[400];
        size_t n = 0;
        trace[0] = 0;
        for (unsigned i = 0; i < s.samples; ++i) {
            const int k = snprintf(trace + n, sizeof(trace) - n, " %d:%.4f", s.sampleCode[i],
                                   static_cast<double>(s.sampleScore[i]));
            if (k < 0 || static_cast<size_t>(k) >= sizeof(trace) - n) break;
            n += static_cast<size_t>(k);
        }
        ALOGI("AF %s search %s: code %d score %.4f floor %.4f, %u moves, %u frames, %lld ms;%s",
              s.kind == 'V' ? "verify" : "full", s.found ? "focused" : "found no peak", s.code, s.peak,
              s.floor, s.moves, s.frames, static_cast<long long>(s.ms), trace);
    }
    AfReport out;
    out.state = af.state();
    out.lensState = af.moving() ? 1 : 0;
    out.diopters = af.hasLens() ? kMinFocusDiopters * af.code() / Autofocus::kMaxCode : 0.0f;
    return out;
}

void Route::reset() {
    if (fd<0) return;
    if (lens>=0) {
        close(lens);
        lens=-1;
    }
    af=Autofocus{};
    memset(win,0,sizeof(win));
    lensWriteFailed=false;
    if (sensor>=0) {
        if (gainChanged) control(sensor,V4L2_CID_ANALOGUE_GAIN,originalGain,true);
        if (linesChanged) control(sensor,V4L2_CID_EXPOSURE,originalExposure,true);
        close(sensor);
        sensor=-1;
    }
    sensorId=-1;
    exposure={};
    gainChanged=linesChanged=false;
    for (unsigned i=enabled; i-->0;) {
        links[i].flags=0;
        ioctl(fd, MEDIA_IOC_SETUP_LINK, &links[i]);
    }
    enabled=0;
    close(fd);
    fd=-1;
    active=false;
}

bool Route::start(int id, int video) {
    if (fd>=0 || active.exchange(true)) return false;
    auto fail=[this](const char* what) {
        ALOGE("CAMSS %s failed: %s", what, strerror(errno));
        if (fd>=0) reset();
        else active=false;
        return false;
    };
    Graph g;
    if (!g.discover(id)) return fail("discover");
    struct stat wanted{}, actual{};
    if (fstat(video,&wanted) || stat(g.video.c_str(),&actual) || wanted.st_rdev!=actual.st_rdev)
        return fail("video device");
    fd=open(g.media.c_str(), O_RDWR | O_CLOEXEC);
    if (fd<0) return fail("open media");
    // Entity 0->1 (sensor->csiphy) is immutable; 1->2 (csiphy->csid0) and 2->3 (csid0->vfe0_rdi0) are mutable.
    for (unsigned i=1; i<=2; ++i) {
        media_link_desc list[32]{};
        media_pad_desc pads[16]{};
        media_links_enum e{};
        e.entity=g.entities[i].id;
        e.pads=pads;
        e.links=list;
        if (g.entities[i].links>32 || g.entities[i].pads>16 ||
            ioctl(fd, MEDIA_IOC_ENUM_LINKS, &e)) return fail("links");
        bool ok=false;
        for (unsigned j=0; j<g.entities[i].links; ++j) {
            const auto& link=list[j];
            if (link.source.entity==g.entities[i].id && link.sink.entity==g.entities[i+1].id &&
                !(link.flags & MEDIA_LNK_FL_IMMUTABLE)) {
                links[i-1]=link;
                ok=true;
            }
        }
        if (!ok) return fail("topology");
    }
    for (auto& link : links) {
        link.flags=MEDIA_LNK_FL_ENABLED;
        if (ioctl(fd, MEDIA_IOC_SETUP_LINK, &link)) return fail("enable");
        ++enabled;
    }
    const auto& m=mode(id);
    for (unsigned i=0; i<4; ++i) {
        std::string p=node(g.entities[i],false);
        unique_fd sub(open(p.c_str(), O_RDWR | O_CLOEXEC));
        if (sub.get()<0) return fail("subdev open");
        v4l2_subdev_format f{};
        f.which=V4L2_SUBDEV_FORMAT_ACTIVE;
        f.format.width=m.width;
        f.format.height=m.height;
        f.format.code=m.code;
        f.format.field=V4L2_FIELD_NONE;
        if (ioctl(sub.get(),VIDIOC_SUBDEV_S_FMT,&f) ||
            f.format.width!=m.width || f.format.height!=m.height || f.format.code!=m.code)
            return fail("subdev format");
        if (i==0) {
            if (control(sub.get(),V4L2_CID_EXPOSURE,originalExposure,false) &&
                control(sub.get(),V4L2_CID_ANALOGUE_GAIN,originalGain,false)) {
                int startGain = originalGain;
                bool lowered = false;
                if (id == 2 && originalGain > 512) {
                    int initGain = 512;
                    if (control(sub.get(), V4L2_CID_ANALOGUE_GAIN, initGain, true)) {
                        startGain = initGain;
                        lowered = true;
                    }
                }
                if (exposure.startSensor(id, originalExposure, startGain)) {
                    sensorId = id;
                    gainChanged = lowered;
                    sensor = sub.release();
                } else if (lowered) {
                    control(sub.get(), V4L2_CID_ANALOGUE_GAIN, originalGain, true);
                }
            }
        }
    }
    // Open AK7375C AF actuator for OV64B (internal id 2) if linked via lens-focus.
    if (id == 2) {
        lens = openLensSubdev();
        if (lens >= 0) {
            int initPos = 1024;
            if (control(lens, V4L2_CID_FOCUS_ABSOLUTE, initPos, true)) {
                af = Autofocus(true, initPos);
            } else {
                ALOGW("AK7375C V4L2_CID_FOCUS_ABSOLUTE failed: %s", strerror(errno));
                close(lens);
                lens = -1;
            }
        }
    }
    return true;
}

bool format(int fd, const Mode& m, v4l2_format *fmt) {
    *fmt = {};
    fmt->type=V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    auto& p=fmt->fmt.pix_mp;
    p.num_planes=1;
    p.width=m.width;
    p.height=m.height;
    p.field=V4L2_FIELD_NONE;
    p.pixelformat=m.fourcc;
    return !ioctl(fd,VIDIOC_S_FMT,fmt) && p.width==m.width && p.height==m.height &&
        p.pixelformat==m.fourcc && p.num_planes==1 &&
        p.plane_fmt[0].bytesperline==m.stride && p.plane_fmt[0].sizeimage==m.height*m.stride;
}

int dequeue(int fd, v4l2_buffer *buf) {
    pollfd p{fd,POLLIN,0};
    int ret = TEMP_FAILURE_RETRY(poll(&p,1,1800));
    if (ret<=0 || !(p.revents & POLLIN)) {
        if (ret>=0) errno=ret ? EIO : ETIMEDOUT;
        return -1;
    }
    return TEMP_FAILURE_RETRY(ioctl(fd, VIDIOC_DQBUF, buf));
}

// Runs tasks on up to 4 threads, this one included. Each thread takes the
// next task when it finishes one, so a thread on a little core does fewer of
// them. True if all succeed.
static bool parallel(const std::vector<std::function<bool()>>& tasks) {
    constexpr size_t kThreads = 4;
    std::atomic_bool ok{true};
    std::atomic_size_t next{0};
    auto work = [&ok, &next, &tasks] {
        for (size_t i = next++; i < tasks.size(); i = next++)
            if (!tasks[i]()) ok = false;
    };
    std::vector<std::thread> workers;
    for (size_t i=1; i<std::min(kThreads, tasks.size()); ++i) workers.emplace_back(work);
    work();
    for (auto& t : workers) t.join();
    return ok.load();
}

// Per-sensor ISP tuning: mild chroma smoothing + coring unsharp mask,
// without B34's noise-amplifying 1.18x saturation boost.
static raw10_isp tuning(int selectedId, const raw10_curve* curve) {
    raw10_isp isp{};
    isp.curve = curve;
    isp.denoise_uv = true;
    if (selectedId == 2) {
        // OV64B main (RAW10_RGGB): neutral CCM, mild edge-preserving luma denoise + gentle sharpen
        const int16_t ccm[9] = { 256, 0, 0, 0, 256, 0, 0, 0, 256 };
        memcpy(isp.ccm_q8, ccm, sizeof(ccm));
        isp.sat_q8 = 256;
        isp.denoise_y_thresh = 8;
        isp.sharpen_q8 = 48;
    } else if (selectedId == 0) {
        // HI846 ultrawide: suppress grain (luma denoise, no noise-amplifying sharpen)
        const int16_t ccm[9] = { 256, 0, 0, 0, 256, 0, 0, 0, 256 };
        memcpy(isp.ccm_q8, ccm, sizeof(ccm));
        isp.sat_q8 = 248;
        isp.denoise_y_thresh = 14;
        isp.sharpen_q8 = 0;
    } else if (selectedId == 1) {
        // IMX471 front: clean balanced color
        const int16_t ccm[9] = { 256, 0, 0, 0, 256, 0, 0, 0, 256 };
        memcpy(isp.ccm_q8, ccm, sizeof(ccm));
        isp.sat_q8 = 248;
        isp.denoise_y_thresh = 8;
        isp.sharpen_q8 = 24;
    } else {
        // OV02B10 macro: aggressive grain & chroma suppression
        const int16_t ccm[9] = { 256, 0, 0, 0, 256, 0, 0, 0, 256 };
        memcpy(isp.ccm_q8, ccm, sizeof(ccm));
        isp.sat_q8 = 224;
        isp.denoise_y_thresh = 16;
        isp.sharpen_q8 = 0;
    }
    return isp;
}

int Preview::convert(unsigned fourcc, const uint8_t *raw, size_t len, unsigned w, unsigned h,
                     void *y, size_t pitch, void *cb, void *cr, size_t cp, int dmabuf) {
    // RAW10 pixel order alone cannot identify the sensor. Reject ambiguous frames.
    const Mode *selected=nullptr;
    int selectedId = -1;
    for (int id=0; id<4; ++id) {
        const Mode& entry=mode(id);
        if (fourcc==entry.fourcc && w==entry.width/2 && h==entry.height/2 &&
            len==entry.stride*entry.height) {
            if (selected) return -EINVAL;
            selected=&entry;
            selectedId = id;
        }
    }
    if (!selected) return -EINVAL;
    const auto& m=*selected;
    if (!raw || !y || !cb || !cr || fourcc!=m.fourcc || w!=m.width/2 || h!=m.height/2 ||
        len!=m.height*m.stride || pitch<w || cp<w/2 || pitch>65536 || cp>65536) return -EINVAL;
    if (frame < 3 || frame % 4 == 0) {
        raw10_curve next;
        if (!raw10_preview_curve(raw,len,m.stride,m.width,m.height,m.pattern,m.black,&next))
            return -EINVAL;
        if (!frame) curve=next;
        else {
            auto blend=[](auto& out, const auto& in) {
                for (int i=0;i<1024;++i) out[i]=(3*out[i]+in[i]+2)/4;
            };
            blend(curve.red,next.red);
            blend(curve.green,next.green);
            blend(curve.blue,next.blue);
        }
    }
    ++frame;
    const raw10_isp isp = tuning(selectedId, &curve);
    uint8_t* const py = static_cast<uint8_t*>(y);
    uint8_t* const pcb = static_cast<uint8_t*>(cb);
    uint8_t* const pcr = static_cast<uint8_t*>(cr);
    if (gpu) {
        GpuFrame f;
        f.raw = raw;
        f.len = len;
        f.dmabuf = dmabuf;
        f.width = m.width;
        f.height = m.height;
        f.stride = m.stride;
        f.bayer = m.pattern;
        f.isp = &isp;
        f.y = py;
        f.yStride = pitch;
        f.cb = pcb;
        f.cr = pcr;
        f.cStride = cp;
        GpuIsp& g = GpuIsp::instance();
        if (g.convert(f)) {
            if (gpuFrames < 3 || gpuFrames % kGpuCheckEvery == 0) {
                if (const int r = checkAgainstCpu(m, raw, isp, w, h, py, pitch, pcb, pcr, cp))
                    return r;
            }
            if (++gpuFrames % kGpuLogEvery == 0) {
                const GpuIsp::Timing t = g.takeTiming();
                if (t.frames)
                    ALOGI("GPU preview %ux%u: %.1f ms a frame (GPU %.1f, copy-out %.1f), %u of %u "
                          "read in place, %u checks against the CPU path passed", w, h,
                          t.totalMs / t.frames, t.gpuMs / t.frames, t.copyMs / t.frames,
                          t.zeroCopy, t.frames, gpuChecks);
            }
            return 0;
        }
    }
    return convertCpu(m, raw, isp, w, h, py, pitch, pcb, pcr, cp);
}

// The CPU path recomputes the frame into a scratch buffer and must give the
// same bytes; else the GPU is turned off and the frame becomes the CPU's.
int Preview::checkAgainstCpu(const Mode& m, const uint8_t *raw, const raw10_isp& isp,
                             unsigned w, unsigned h, uint8_t *py, size_t pitch, uint8_t *pcb,
                             uint8_t *pcr, size_t cp) {
    const size_t ys = static_cast<size_t>(w) * h, cs = static_cast<size_t>(w / 2) * (h / 2);
    check.resize(ys + 2 * cs);
    uint8_t* const ry = check.data();
    uint8_t* const rcb = ry + ys;
    uint8_t* const rcr = rcb + cs;
    if (convertCpu(m, raw, isp, w, h, ry, w, rcb, rcr, w / 2)) return -EINVAL;
    size_t rows = 0;
    for (unsigned r = 0; r < h; ++r)
        rows += memcmp(py + r * pitch, ry + static_cast<size_t>(r) * w, w) != 0;
    for (unsigned r = 0; r < h / 2; ++r) {
        rows += memcmp(pcb + r * cp, rcb + static_cast<size_t>(r) * (w / 2), w / 2) != 0;
        rows += memcmp(pcr + r * cp, rcr + static_cast<size_t>(r) * (w / 2), w / 2) != 0;
    }
    if (!rows) {
        if (++gpuChecks == 1)
            ALOGI("GPU preview %ux%u (%s) matches the CPU path byte for byte", w, h,
                  GpuIsp::instance().describe().c_str());
        return 0;
    }
    ALOGE("GPU preview differs from the CPU path in %zu rows: the preview stays on the CPU",
          rows);
    GpuIsp::instance().disable();
    gpu = false;
    for (unsigned r = 0; r < h; ++r) memcpy(py + r * pitch, ry + static_cast<size_t>(r) * w, w);
    for (unsigned r = 0; r < h / 2; ++r) {
        memcpy(pcb + r * cp, rcb + static_cast<size_t>(r) * (w / 2), w / 2);
        memcpy(pcr + r * cp, rcr + static_cast<size_t>(r) * (w / 2), w / 2);
    }
    return 0;
}

int Preview::convertCpu(const Mode& m, const uint8_t *raw, const raw10_isp& isp, unsigned w,
                        unsigned h, uint8_t *py, size_t pitch, uint8_t *pcb, uint8_t *pcr,
                        size_t cp) {
    uv.resize(w*h/2);
    // In parallel: demosaic bands of whole 4-row blocks with the filters off,
    // then the filters over the whole frame (chroma per plane; luma from y
    // into a scratch plane and back), each step split into bands.
    raw10_isp plain = isp;
    plain.denoise_uv = false;
    plain.denoise_y_thresh = 0;
    plain.sharpen_q8 = 0;
    constexpr unsigned kBands = 12;  // more bands than threads: see parallel()
    std::vector<std::function<bool()>> demosaic, denoise, sharpen;
    for (unsigned i=0; i<kBands; ++i) {
        const size_t r0 = (static_cast<size_t>(m.height) * i / kBands) & ~size_t{3};
        const size_t r1 = i + 1 == kBands ? m.height :
                (static_cast<size_t>(m.height) * (i + 1) / kBands) & ~size_t{3};
        demosaic.push_back([&, r0, r1] {
            return raw10_to_yuv420_tuned(raw + r0*m.stride, (r1-r0)*m.stride, m.stride, m.width,
                    r1-r0, m.pattern, &plain, YUV420_NV12,
                    {py + r0/2*pitch, pitch*((r1-r0)/2), pitch},
                    {uv.data() + r0/4*w, static_cast<size_t>(w)*((r1-r0)/4), w});
        });
    }
    if (!parallel(demosaic)) return -EINVAL;
    libyuv::SplitUVPlane(uv.data(),w,pcb,cp,pcr,cp,w/2,h/2);
    if (isp.denoise_uv) {
        denoise.push_back([&] { return raw10_smooth_plane({pcb, cp*(h/2), cp}, w/2, h/2); });
        denoise.push_back([&] { return raw10_smooth_plane({pcr, cp*(h/2), cp}, w/2, h/2); });
    }
    if (isp.denoise_y_thresh > 0 || isp.sharpen_q8 > 0) {
        yScratch.resize(static_cast<size_t>(w)*h);
        const camera_plane ly{py, pitch*h, pitch}, ls{yScratch.data(), yScratch.size(), w};
        for (unsigned i=0; i<kBands; ++i) {
            const size_t r0 = static_cast<size_t>(h) * i / kBands;
            const size_t r1 = static_cast<size_t>(h) * (i + 1) / kBands;
            denoise.push_back([&, ly, ls, r0, r1] {
                return raw10_preview_luma_rows(&isp, w, h, 0, ly, ls, r0, r1);
            });
            sharpen.push_back([&, ly, ls, r0, r1] {
                return raw10_preview_luma_rows(&isp, w, h, 1, ls, ly, r0, r1);
            });
        }
    }
    if (!parallel(denoise) || !parallel(sharpen)) return -EINVAL;
    return 0;
}

static double msBetween(std::chrono::steady_clock::time_point a,
                        std::chrono::steady_clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

int checkGpu() {
    GpuIsp& g = GpuIsp::instance();
    if (!g.available()) {
        puts("GPU unavailable: the preview runs on the CPU");
        return 2;
    }
    printf("GPU %s\n", g.describe().c_str());
    g.setProfiling(true);
    const unique_fd heap(open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC));
    int failed = 0;
    uint32_t seed = 1;
    for (int id = 0; id < 4; ++id) {
        const Mode& m = mode(id);
        const unsigned w = m.width / 2, h = m.height / 2;
        const size_t len = static_cast<size_t>(m.stride) * m.height;
        // The RAW frame in a dma-buf when the system heap allows, else in memory.
        unique_fd buf;
        uint8_t* raw = nullptr;
        std::vector<uint8_t> mem;
        if (heap.get() >= 0) {
            dma_heap_allocation_data alloc{};
            alloc.len = len;
            alloc.fd_flags = O_RDWR | O_CLOEXEC;
            if (ioctl(heap.get(), DMA_HEAP_IOCTL_ALLOC, &alloc) == 0) {
                buf.reset(static_cast<int>(alloc.fd));
                void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, buf.get(), 0);
                if (p != MAP_FAILED) raw = static_cast<uint8_t*>(p);
                else buf.reset();
            }
        }
        if (!raw) {
            mem.resize(len);
            raw = mem.data();
        }
        dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW};
        if (buf.get() >= 0) ioctl(buf.get(), DMA_BUF_IOCTL_SYNC, &sync);
        // A gradient with blocks and noise; every fifth byte holds the low bits.
        for (unsigned yy = 0; yy < m.height; ++yy) {
            uint8_t* row = raw + static_cast<size_t>(yy) * m.stride;
            for (unsigned x = 0; x < m.stride; ++x) {
                seed = seed * 1664525u + 1013904223u;
                const unsigned px = x / 5 * 4 + x % 5;
                const unsigned v = 16 + yy * 120 / m.height + px * 60 / m.width +
                                   ((px / 37 + yy / 23) % 3 == 0 ? 50 : 0) + (seed >> 27);
                row[x] = static_cast<uint8_t>(x % 5 == 4 ? seed >> 24 : std::min(v, 255u));
            }
        }
        if (buf.get() >= 0) {
            sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
            ioctl(buf.get(), DMA_BUF_IOCTL_SYNC, &sync);
        }
        const size_t ys = static_cast<size_t>(w) * h, cs = static_cast<size_t>(w / 2) * (h / 2);
        std::vector<uint8_t> a(ys + 2 * cs), b(ys + 2 * cs);
        Preview onGpu, onCpu;
        onCpu.useGpu(false);
        constexpr int kFrames = 12, kWarm = 3;  // the first frames also run the CPU check
        double gpuMs = 0, cpuMs = 0;
        size_t differ = 0;
        for (int i = 0; i < kFrames; ++i) {
            if (i == kWarm) g.takeTiming();
            const auto t0 = std::chrono::steady_clock::now();
            const int rg = onGpu.convert(m.fourcc, raw, len, w, h, a.data(), w, a.data() + ys,
                                         a.data() + ys + cs, w / 2, buf.get());
            const auto t1 = std::chrono::steady_clock::now();
            const int rc = onCpu.convert(m.fourcc, raw, len, w, h, b.data(), w, b.data() + ys,
                                         b.data() + ys + cs, w / 2);
            const auto t2 = std::chrono::steady_clock::now();
            if (rg || rc) {
                printf("FAIL %s: convert returned %d (GPU) %d (CPU)\n", m.sensor, rg, rc);
                return 1;
            }
            for (size_t k = 0; k < a.size(); ++k) differ += a[k] != b[k];
            if (i >= kWarm) {
                gpuMs += msBetween(t0, t1);
                cpuMs += msBetween(t1, t2);
            }
        }
        const GpuIsp::Timing t = g.takeTiming();
        const bool off = g.describe() == "off";
        const unsigned n = kFrames - kWarm;
        printf("%s %s%ux%u: GPU path %.1f ms a frame (GPU %.1f, copy-out %.1f, RAW %s), "
               "CPU path %.1f ms, %zu bytes differ\n",
               differ || off ? "FAIL" : "PASS", m.sensor, w, h, gpuMs / n,
               t.frames ? t.gpuMs / t.frames : 0.0, t.frames ? t.copyMs / t.frames : 0.0,
               !t.frames ? "-" : t.zeroCopy == t.frames ? "read in place" : "copied",
               cpuMs / n, differ);
        if (t.frames)
            printf("     GPU passes: demosaic %.2f, chroma %.2f, denoise %.2f, sharpen %.2f ms\n",
                   t.passMs[0] / t.frames, t.passMs[1] / t.frames, t.passMs[2] / t.frames,
                   t.passMs[3] / t.frames);
        if (buf.get() >= 0) munmap(raw, len);
        g.releaseImports();
        if (differ || off) failed = 1;
    }
    g.setProfiling(false);
    return failed;
}

int Preview::convertFull(unsigned fourcc, const uint8_t *raw, size_t len, unsigned w, unsigned h,
                         void *y, size_t pitch, void *cb, void *cr, size_t cp) {
    const Mode *selected=nullptr;
    int selectedId = -1;
    for (int id=0; id<4; ++id) {
        const Mode& entry=mode(id);
        if (fourcc==entry.fourcc && w==entry.width && h==entry.height &&
            len==entry.stride*entry.height) {
            if (selected) return -EINVAL;
            selected=&entry;
            selectedId = id;
        }
    }
    if (!selected || !raw || !y || !cb || !cr || pitch<w || cp<w/2 || pitch>65536 || cp>65536)
        return -EINVAL;
    const auto& m=*selected;
    if (!frame) {
        // No preview frame yet: take the tone curve from this frame.
        if (!raw10_preview_curve(raw,len,m.stride,m.width,m.height,m.pattern,m.black,&curve))
            return -EINVAL;
        frame = 1;
    }
    const raw10_isp isp = tuning(selectedId, &curve);
    const camera_plane py{static_cast<uint8_t*>(y), pitch*h, pitch};
    const camera_plane pu{static_cast<uint8_t*>(cb), cp*(h/2), cp};
    const camera_plane pv{static_cast<uint8_t*>(cr), cp*(h/2), cp};
    fullScratch.resize(static_cast<size_t>(w)*h);
    const camera_plane pt{fullScratch.data(), fullScratch.size(), w};
    // Each step runs as parallel tasks; steps are separated by a join.
    constexpr unsigned kBands = 4;
    auto rows = [&](unsigned i, size_t& r0, size_t& r1) {
        r0 = (static_cast<size_t>(h) * i / kBands) & ~size_t{1};
        r1 = i + 1 == kBands ? h : (static_cast<size_t>(h) * (i + 1) / kBands) & ~size_t{1};
    };
    std::vector<std::function<bool()>> demosaic, denoise, sharpen;
    for (unsigned i=0; i<kBands; ++i) {
        demosaic.push_back([&, i] {
            size_t r0, r1;
            rows(i, r0, r1);
            return raw10_to_i420_full_rows(raw,len,m.stride,m.width,m.height,m.pattern,&isp,
                                           r0,r1,py,pu,pv);
        });
        denoise.push_back([&, i] {
            size_t r0, r1;
            rows(i, r0, r1);
            return raw10_full_luma_rows(&isp,w,h,0,py,pt,r0,r1);
        });
        sharpen.push_back([&, i] {
            size_t r0, r1;
            rows(i, r0, r1);
            return raw10_full_luma_rows(&isp,w,h,1,pt,py,r0,r1);
        });
    }
    denoise.push_back([&] { return raw10_full_chroma(&isp,w,h,pu); });
    denoise.push_back([&] { return raw10_full_chroma(&isp,w,h,pv); });
    if (!parallel(demosaic) || !parallel(denoise) || !parallel(sharpen)) return -EINVAL;
    return 0;
}
}
