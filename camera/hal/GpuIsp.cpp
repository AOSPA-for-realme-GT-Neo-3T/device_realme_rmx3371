// SPDX-License-Identifier: Apache-2.0
#define LOG_TAG "SpartanGpuIsp"
#include "GpuIsp.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#ifdef __ANDROID__
#include <log/log.h>
#else
#include <cstdio>
#define SPARTAN_LOG(level, ...) \
    (fprintf(stderr, level " " LOG_TAG ": " __VA_ARGS__), fputc('\n', stderr))
#define ALOGI(...) SPARTAN_LOG("I", __VA_ARGS__)
#define ALOGW(...) SPARTAN_LOG("W", __VA_ARGS__)
#define ALOGE(...) SPARTAN_LOG("E", __VA_ARGS__)
#endif

#include "gpu_isp_spv.h"

namespace camss {
namespace {

// Push constants; the layout of Params in gpu_isp.comp.
struct Params {
    int32_t pass, rawW, rawH, rawStride, diag, swapRB, identity, sat;
    int32_t ccm[9];
    int32_t thresh, gain, yPitch, cPitch;
    int32_t srcY, dstY, dstYOut, srcC, dstC, dstCOut;
};
static_assert(sizeof(Params) == 108, "push constant layout");

constexpr uint64_t kWaitNs = 2000000000ull;
constexpr size_t kMaxImports = 8;

size_t alignUp(size_t v, size_t a) { return (v + a - 1) / a * a; }

// A zeroed Vulkan info struct of type s.
template <typename T>
T vk(VkStructureType s) {
    T t{};
    t.sType = s;
    return t;
}

double msSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t)
            .count();
}

#define VK_OR_FAIL(call)                                       \
    do {                                                       \
        const VkResult r_ = (call);                            \
        if (r_ != VK_SUCCESS) {                                \
            ALOGE("%s failed: %d", #call, static_cast<int>(r_)); \
            return false;                                      \
        }                                                      \
    } while (0)

}  // namespace

struct GpuIsp::Impl {
    struct Buffer {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        uint8_t* map = nullptr;
        bool coherent = true;
    };
    struct Import {
        dev_t dev = 0;
        ino_t ino = 0;
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        size_t size = 0;
        uint64_t used = 0;
    };

    bool tried = false, ok = false;
    std::string name;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    bool dmabuf = false, foreign = false, importWarned = false;
    PFN_vkGetMemoryFdPropertiesKHR getFdProps = nullptr;
    VkPhysicalDeviceMemoryProperties memProps{};
    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    // Per-pass GPU timestamps, when profiling.
    VkQueryPool queries = VK_NULL_HANDLE;
    double tsPeriodNs = 0.0;
    uint64_t tsMask = 0;
    bool profile = false;
    Buffer work, out, lut, staging;
    std::vector<Import> imports;
    uint64_t useCount = 0;
    uint8_t lutBytes[3072]{};
    bool lutValid = false;
    Timing timing;

    ~Impl();
    bool init();
    int memoryType(uint32_t bits, VkMemoryPropertyFlags need, VkMemoryPropertyFlags want) const;
    bool makeBuffer(Buffer& b, VkDeviceSize size, VkMemoryPropertyFlags need,
                    VkMemoryPropertyFlags want);
    void freeBuffer(Buffer& b);
    VkBuffer importRaw(int fd, size_t len);
    void freeImport(Import& i);
    void releaseImports();
    bool run(const GpuFrame& f);
};

GpuIsp::Impl::~Impl() {
    if (dev) {
        vkDeviceWaitIdle(dev);
        releaseImports();
        freeBuffer(work);
        freeBuffer(out);
        freeBuffer(lut);
        freeBuffer(staging);
        if (fence) vkDestroyFence(dev, fence, nullptr);
        if (queries) vkDestroyQueryPool(dev, queries, nullptr);
        if (cmdPool) vkDestroyCommandPool(dev, cmdPool, nullptr);
        if (pool) vkDestroyDescriptorPool(dev, pool, nullptr);
        if (pipeline) vkDestroyPipeline(dev, pipeline, nullptr);
        if (shader) vkDestroyShaderModule(dev, shader, nullptr);
        if (layout) vkDestroyPipelineLayout(dev, layout, nullptr);
        if (setLayout) vkDestroyDescriptorSetLayout(dev, setLayout, nullptr);
        vkDestroyDevice(dev, nullptr);
    }
    if (instance) vkDestroyInstance(instance, nullptr);
}

bool GpuIsp::Impl::init() {
    auto app = vk<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
    app.pApplicationName = "spartan-camera-isp";
    app.apiVersion = VK_API_VERSION_1_1;
    auto ici = vk<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
    ici.pApplicationInfo = &app;
    VK_OR_FAIL(vkCreateInstance(&ici, nullptr, &instance));

    uint32_t n = 0;
    VK_OR_FAIL(vkEnumeratePhysicalDevices(instance, &n, nullptr));
    std::vector<VkPhysicalDevice> devices(n);
    VK_OR_FAIL(vkEnumeratePhysicalDevices(instance, &n, devices.data()));
    // A real GPU first; a CPU implementation only when it is all there is (host tests).
    int bestScore = -1;
    for (VkPhysicalDevice d : devices) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(d, &props);
        if (props.apiVersion < VK_API_VERSION_1_1) continue;
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, qs.data());
        int fam = -1;
        for (uint32_t i = 0; i < qn && fam < 0; ++i)
            if (qs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) fam = static_cast<int>(i);
        if (fam < 0) continue;
        const int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU   ? 3
                          : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2
                                                                                     : 1;
        if (score > bestScore) {
            bestScore = score;
            phys = d;
            family = static_cast<uint32_t>(fam);
            name = props.deviceName;
            const uint32_t bits = qs[static_cast<size_t>(fam)].timestampValidBits;
            tsMask = bits >= 64 ? ~0ull : bits ? (1ull << bits) - 1 : 0;
            tsPeriodNs = props.limits.timestampPeriod;
        }
    }
    if (!phys) {
        ALOGW("No Vulkan 1.1 device with a compute queue");
        return false;
    }

    uint32_t en = 0;
    VK_OR_FAIL(vkEnumerateDeviceExtensionProperties(phys, nullptr, &en, nullptr));
    std::vector<VkExtensionProperties> exts(en);
    VK_OR_FAIL(vkEnumerateDeviceExtensionProperties(phys, nullptr, &en, exts.data()));
    auto has = [&](const char* e) {
        for (const auto& x : exts)
            if (!strcmp(x.extensionName, e)) return true;
        return false;
    };
    std::vector<const char*> enable;
    if (has(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
        has(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
        enable.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        enable.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        dmabuf = true;
        if (has(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
            enable.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
            foreign = true;
        }
    }
    const float priority = 1.0f;
    auto qci = vk<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
    qci.queueFamilyIndex = family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    auto dci = vk<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(enable.size());
    dci.ppEnabledExtensionNames = enable.data();
    VK_OR_FAIL(vkCreateDevice(phys, &dci, nullptr, &dev));
    vkGetDeviceQueue(dev, family, 0, &queue);
    if (dmabuf) {
        getFdProps = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
                vkGetDeviceProcAddr(dev, "vkGetMemoryFdPropertiesKHR"));
        dmabuf = getFdProps != nullptr;
    }
    vkGetPhysicalDeviceMemoryProperties(phys, &memProps);

    // RAW, work (written), out, tone curve, work (read).
    VkDescriptorSetLayoutBinding bindings[5]{};
    for (uint32_t i = 0; i < 5; ++i) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    auto dl = vk<VkDescriptorSetLayoutCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
    dl.bindingCount = 5;
    dl.pBindings = bindings;
    VK_OR_FAIL(vkCreateDescriptorSetLayout(dev, &dl, nullptr, &setLayout));
    const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Params)};
    auto plc = vk<VkPipelineLayoutCreateInfo>(VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
    plc.setLayoutCount = 1;
    plc.pSetLayouts = &setLayout;
    plc.pushConstantRangeCount = 1;
    plc.pPushConstantRanges = &range;
    VK_OR_FAIL(vkCreatePipelineLayout(dev, &plc, nullptr, &layout));
    auto smc = vk<VkShaderModuleCreateInfo>(VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    smc.codeSize = sizeof(kGpuIspSpv);
    smc.pCode = kGpuIspSpv;
    VK_OR_FAIL(vkCreateShaderModule(dev, &smc, nullptr, &shader));
    auto cpc = vk<VkComputePipelineCreateInfo>(VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
    cpc.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpc.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpc.stage.module = shader;
    cpc.stage.pName = "main";
    cpc.layout = layout;
    VK_OR_FAIL(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpc, nullptr, &pipeline));
    const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5};
    auto dpc = vk<VkDescriptorPoolCreateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
    dpc.maxSets = 1;
    dpc.poolSizeCount = 1;
    dpc.pPoolSizes = &ps;
    VK_OR_FAIL(vkCreateDescriptorPool(dev, &dpc, nullptr, &pool));
    auto dsa = vk<VkDescriptorSetAllocateInfo>(VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
    dsa.descriptorPool = pool;
    dsa.descriptorSetCount = 1;
    dsa.pSetLayouts = &setLayout;
    VK_OR_FAIL(vkAllocateDescriptorSets(dev, &dsa, &set));
    auto cpi = vk<VkCommandPoolCreateInfo>(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = family;
    VK_OR_FAIL(vkCreateCommandPool(dev, &cpi, nullptr, &cmdPool));
    auto cba = vk<VkCommandBufferAllocateInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
    cba.commandPool = cmdPool;
    cba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cba.commandBufferCount = 1;
    VK_OR_FAIL(vkAllocateCommandBuffers(dev, &cba, &cmd));
    auto fci = vk<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    VK_OR_FAIL(vkCreateFence(dev, &fci, nullptr, &fence));
    if (tsMask) {
        auto qpc = vk<VkQueryPoolCreateInfo>(VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO);
        qpc.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qpc.queryCount = 5;
        if (vkCreateQueryPool(dev, &qpc, nullptr, &queries) != VK_SUCCESS) queries = VK_NULL_HANDLE;
    }
    ALOGI("GPU ISP on %s; RAW frames %s", name.c_str(),
          dmabuf ? "read in place (dma-buf import)" : "copied to the GPU");
    return true;
}

int GpuIsp::Impl::memoryType(uint32_t bits, VkMemoryPropertyFlags need,
                             VkMemoryPropertyFlags want) const {
    int fallback = -1;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if (!(bits & (1u << i))) continue;
        const VkMemoryPropertyFlags f = memProps.memoryTypes[i].propertyFlags;
        if ((f & need) != need) continue;
        if ((f & want) == want) return static_cast<int>(i);
        if (fallback < 0) fallback = static_cast<int>(i);
    }
    return fallback;
}

void GpuIsp::Impl::freeBuffer(Buffer& b) {
    if (b.map) vkUnmapMemory(dev, b.mem);
    if (b.buf) vkDestroyBuffer(dev, b.buf, nullptr);
    if (b.mem) vkFreeMemory(dev, b.mem, nullptr);
    b = Buffer{};
}

bool GpuIsp::Impl::makeBuffer(Buffer& b, VkDeviceSize size, VkMemoryPropertyFlags need,
                              VkMemoryPropertyFlags want) {
    freeBuffer(b);
    auto bci = vk<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_OR_FAIL(vkCreateBuffer(dev, &bci, nullptr, &b.buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, b.buf, &req);
    const int type = memoryType(req.memoryTypeBits, need, want);
    if (type < 0) {
        ALOGE("No memory type for a %llu-byte buffer", static_cast<unsigned long long>(size));
        freeBuffer(b);
        return false;
    }
    auto mai = vk<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = static_cast<uint32_t>(type);
    if (vkAllocateMemory(dev, &mai, nullptr, &b.mem) != VK_SUCCESS ||
        vkBindBufferMemory(dev, b.buf, b.mem, 0) != VK_SUCCESS) {
        ALOGE("Could not allocate a %llu-byte buffer", static_cast<unsigned long long>(size));
        freeBuffer(b);
        return false;
    }
    const VkMemoryPropertyFlags flags = memProps.memoryTypes[type].propertyFlags;
    b.coherent = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        void* m = nullptr;
        if (vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &m) != VK_SUCCESS) {
            freeBuffer(b);
            return false;
        }
        b.map = static_cast<uint8_t*>(m);
    }
    b.size = size;
    return true;
}

void GpuIsp::Impl::freeImport(Import& i) {
    if (i.buf) vkDestroyBuffer(dev, i.buf, nullptr);
    if (i.mem) vkFreeMemory(dev, i.mem, nullptr);
    i = Import{};
}

void GpuIsp::Impl::releaseImports() {
    for (auto& i : imports) freeImport(i);
    imports.clear();
}

// The RAW dma-buf as a storage buffer, imported once per dma-buf (by inode).
VkBuffer GpuIsp::Impl::importRaw(int fd, size_t len) {
    struct stat st {};
    if (fstat(fd, &st) != 0) return VK_NULL_HANDLE;
    for (auto& i : imports) {
        if (i.dev == st.st_dev && i.ino == st.st_ino && i.size >= len) {
            i.used = ++useCount;
            return i.buf;
        }
    }
    const off_t end = lseek(fd, 0, SEEK_END);
    if (end < 0 || static_cast<size_t>(end) < len) return VK_NULL_HANDLE;
    auto fp = vk<VkMemoryFdPropertiesKHR>(VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR);
    if (getFdProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    Import im;
    im.dev = st.st_dev;
    im.ino = st.st_ino;
    im.size = len;
    auto ebi = vk<VkExternalMemoryBufferCreateInfo>(VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO);
    ebi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    auto bci = vk<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
    bci.pNext = &ebi;
    bci.size = len;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(dev, &bci, nullptr, &im.buf) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, im.buf, &req);
    const int type = memoryType(req.memoryTypeBits & fp.memoryTypeBits, 0, 0);
    const int dupFd = type < 0 || req.size > static_cast<VkDeviceSize>(end)
                              ? -1
                              : fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) {
        freeImport(im);
        return VK_NULL_HANDLE;
    }
    auto imp = vk<VkImportMemoryFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR);
    imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    imp.fd = dupFd;  // owned by the driver once the import succeeds
    auto mai = vk<VkMemoryAllocateInfo>(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    mai.pNext = &imp;
    mai.allocationSize = static_cast<VkDeviceSize>(end);
    mai.memoryTypeIndex = static_cast<uint32_t>(type);
    if (vkAllocateMemory(dev, &mai, nullptr, &im.mem) != VK_SUCCESS) {
        close(dupFd);
        freeImport(im);
        return VK_NULL_HANDLE;
    }
    if (vkBindBufferMemory(dev, im.buf, im.mem, 0) != VK_SUCCESS) {
        freeImport(im);
        return VK_NULL_HANDLE;
    }
    if (imports.size() >= kMaxImports) {
        auto oldest = std::min_element(imports.begin(), imports.end(),
                                       [](const Import& a, const Import& b) { return a.used < b.used; });
        freeImport(*oldest);
        imports.erase(oldest);
    }
    im.used = ++useCount;
    imports.push_back(im);
    return im.buf;
}

bool GpuIsp::Impl::run(const GpuFrame& f) {
    const auto t0 = std::chrono::steady_clock::now();
    const raw10_isp& isp = *f.isp;
    const int W = static_cast<int>(f.width), H = static_cast<int>(f.height);
    const int cw = W / 4, ch = H / 4, yw = W / 2, yh = H / 2;
    const int groups = (cw + 3) / 4;  // one invocation: 4 chroma samples, 8 luma per row
    const size_t yPitch = alignUp(8 * static_cast<size_t>(groups), 16);
    const size_t cPitch = alignUp(4 * static_cast<size_t>(groups), 16);
    const size_t ySize = yPitch * static_cast<size_t>(yh), cSize = cPitch * static_cast<size_t>(ch);
    // work: Y0 | Y1 | Cb0 Cr0; out: Y | Cb Cr.
    const size_t workSize = 2 * ySize + 2 * cSize, outSize = ySize + 2 * cSize;
    if (work.size < workSize && !makeBuffer(work, workSize, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
        return false;
    if (out.size < outSize &&
        !makeBuffer(out, outSize, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
        return false;
    if (!lut.buf &&
        !makeBuffer(lut, sizeof(lutBytes), VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;

    uint8_t curve[3072];
    if (isp.curve) {
        memcpy(curve, isp.curve->red, 1024);
        memcpy(curve + 1024, isp.curve->green, 1024);
        memcpy(curve + 2048, isp.curve->blue, 1024);
    } else {
        for (int i = 0; i < 1024; ++i)
            curve[i] = curve[1024 + i] = curve[2048 + i] = static_cast<uint8_t>(i >> 2);
    }
    if (!lutValid || memcmp(curve, lutBytes, sizeof(curve))) {
        memcpy(lut.map, curve, sizeof(curve));
        if (!lut.coherent) {
            VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, lut.mem, 0,
                                  VK_WHOLE_SIZE};
            VK_OR_FAIL(vkFlushMappedMemoryRanges(dev, 1, &r));
        }
        memcpy(lutBytes, curve, sizeof(curve));
        lutValid = true;
    }

    // The RAW frame: in place when it comes as a dma-buf, else copied.
    const size_t rawLen = static_cast<size_t>(f.stride) * static_cast<size_t>(H);  // H % 4 == 0
    VkBuffer rawBuf = VK_NULL_HANDLE;
    if (f.dmabuf >= 0 && dmabuf) {
        rawBuf = importRaw(f.dmabuf, rawLen);
        if (!rawBuf && !importWarned) {
            importWarned = true;
            ALOGW("Could not import the RAW dma-buf; copying frames instead");
        }
    }
    const bool imported = rawBuf != VK_NULL_HANDLE;
    if (!imported) {
        if (!f.raw) return false;
        if (staging.size < rawLen &&
            !makeBuffer(staging, rawLen, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            return false;
        memcpy(staging.map, f.raw, rawLen);
        if (!staging.coherent) {
            VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, staging.mem, 0,
                                  VK_WHOLE_SIZE};
            VK_OR_FAIL(vkFlushMappedMemoryRanges(dev, 1, &r));
        }
        rawBuf = staging.buf;
    }

    const VkDescriptorBufferInfo infos[5] = {{rawBuf, 0, rawLen},
                                             {work.buf, 0, VK_WHOLE_SIZE},
                                             {out.buf, 0, VK_WHOLE_SIZE},
                                             {lut.buf, 0, VK_WHOLE_SIZE},
                                             {work.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet writes[5]{};
    for (uint32_t i = 0; i < 5; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(dev, 5, writes, 0, nullptr);

    Params pc{};
    pc.rawW = W;
    pc.rawH = H;
    pc.rawStride = static_cast<int32_t>(f.stride);
    pc.diag = f.bayer == RAW10_GBRG || f.bayer == RAW10_GRBG;
    pc.swapRB = f.bayer == RAW10_RGGB || f.bayer == RAW10_GRBG;
    const int16_t* m = isp.ccm_q8;
    pc.identity = m[0] == 256 && m[4] == 256 && m[8] == 256 && !m[1] && !m[2] && !m[3] &&
                  !m[5] && !m[6] && !m[7];
    pc.sat = isp.sat_q8 > 0 ? isp.sat_q8 : 256;
    for (int i = 0; i < 9; ++i) pc.ccm[i] = m[i];
    pc.thresh = isp.denoise_y_thresh > 0 ? (isp.denoise_y_thresh * 255 + 109) / 219 : 0;
    pc.gain = isp.sharpen_q8 > 0 ? isp.sharpen_q8 : 0;
    pc.yPitch = static_cast<int32_t>(yPitch);
    pc.cPitch = static_cast<int32_t>(cPitch);
    const bool smoothC = isp.denoise_uv, denoise = pc.thresh > 0, sharpen = pc.gain > 0;

    VK_OR_FAIL(vkResetCommandBuffer(cmd, 0));
    auto cbb = vk<VkCommandBufferBeginInfo>(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
    cbb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_OR_FAIL(vkBeginCommandBuffer(cmd, &cbb));
    const bool stamps = profile && queries;
    auto stamp = [&](uint32_t i) {
        if (stamps)
            vkCmdWriteTimestamp(cmd, i ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                       : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                queries, i);
    };
    if (stamps) vkCmdResetQueryPool(cmd, queries, 0, 5);
    const uint32_t outside = foreign ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
    auto own = vk<VkBufferMemoryBarrier>(VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
    own.buffer = rawBuf;
    own.offset = 0;
    own.size = VK_WHOLE_SIZE;
    if (imported) {
        // Acquire the frame the camera wrote.
        own.srcAccessMask = 0;
        own.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        own.srcQueueFamilyIndex = outside;
        own.dstQueueFamilyIndex = family;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &own, 0,
                             nullptr);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    stamp(0);
    auto barrier = [&] {
        auto mb = vk<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0,
                             nullptr);
    };
    auto dispatch = [&](int pass, int words, int rows, int planes) {
        pc.pass = pass;
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, static_cast<uint32_t>((words + 63) / 64), static_cast<uint32_t>(rows),
                      static_cast<uint32_t>(planes));
    };
    const int32_t workY0 = 0, workY1 = static_cast<int32_t>(ySize);
    const int32_t workC = static_cast<int32_t>(2 * ySize), outY = 0;
    const int32_t outC = static_cast<int32_t>(ySize);
    // 1. Demosaic, curve, CCM, YCbCr.
    pc.dstY = (denoise || sharpen) ? workY0 : outY;
    pc.dstYOut = !(denoise || sharpen);
    pc.dstC = smoothC ? workC : outC;
    pc.dstCOut = !smoothC;
    dispatch(0, groups, ch, 1);
    stamp(1);
    barrier();
    // 2. Chroma smoothing and luma denoise (independent).
    if (smoothC) {
        pc.srcC = workC;
        pc.dstC = outC;
        pc.dstCOut = 1;
        dispatch(1, (cw + 3) / 4, ch, 2);
    }
    stamp(2);
    if (denoise) {
        pc.srcY = workY0;
        pc.dstY = sharpen ? workY1 : outY;
        pc.dstYOut = !sharpen;
        dispatch(2, (yw + 3) / 4, yh, 1);
    }
    stamp(3);
    // 3. Sharpen.
    if (sharpen) {
        barrier();
        pc.srcY = denoise ? workY1 : workY0;
        pc.dstY = outY;
        pc.dstYOut = 1;
        dispatch(3, (yw + 3) / 4, yh, 1);
    }
    stamp(4);
    auto hb = vk<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
    hb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &hb, 0, nullptr, 0, nullptr);
    if (imported) {
        // Hand the buffer back to the camera.
        own.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        own.dstAccessMask = 0;
        own.srcQueueFamilyIndex = family;
        own.dstQueueFamilyIndex = outside;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 1, &own, 0,
                             nullptr);
    }
    VK_OR_FAIL(vkEndCommandBuffer(cmd));

    const auto t1 = std::chrono::steady_clock::now();
    auto si = vk<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    VK_OR_FAIL(vkQueueSubmit(queue, 1, &si, fence));
    // On a timeout the fence stays pending: the caller turns the GPU path off.
    VK_OR_FAIL(vkWaitForFences(dev, 1, &fence, VK_TRUE, kWaitNs));
    VK_OR_FAIL(vkResetFences(dev, 1, &fence));
    const double gpuMs = msSince(t1);
    if (stamps) {
        uint64_t ts[5]{};
        if (vkGetQueryPoolResults(dev, queries, 0, 5, sizeof(ts), ts, sizeof(ts[0]),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            for (int i = 0; i < 4; ++i)
                timing.passMs[i] += static_cast<double>((ts[i + 1] - ts[i]) & tsMask) *
                                    tsPeriodNs / 1e6;
        }
    }

    const auto t2 = std::chrono::steady_clock::now();
    if (!out.coherent) {
        VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, out.mem, 0,
                              VK_WHOLE_SIZE};
        VK_OR_FAIL(vkInvalidateMappedMemoryRanges(dev, 1, &r));
    }
    for (int r = 0; r < yh; ++r)
        memcpy(f.y + static_cast<size_t>(r) * f.yStride, out.map + static_cast<size_t>(r) * yPitch,
               static_cast<size_t>(yw));
    for (int r = 0; r < ch; ++r) {
        memcpy(f.cb + static_cast<size_t>(r) * f.cStride,
               out.map + ySize + static_cast<size_t>(r) * cPitch, static_cast<size_t>(cw));
        memcpy(f.cr + static_cast<size_t>(r) * f.cStride,
               out.map + ySize + cSize + static_cast<size_t>(r) * cPitch, static_cast<size_t>(cw));
    }
    timing.frames++;
    timing.gpuMs += gpuMs;
    timing.copyMs += msSince(t2);
    timing.totalMs += msSince(t0);
    timing.zeroCopy += imported;
    return true;
}

GpuIsp& GpuIsp::instance() {
    static GpuIsp* const isp = new GpuIsp();  // never destroyed: used until the process exits
    return *isp;
}

GpuIsp::GpuIsp() : impl(new Impl) {}
GpuIsp::~GpuIsp() = default;

bool GpuIsp::available() {
    std::lock_guard<std::mutex> l(lock);
    if (!impl->tried) {
        impl->tried = true;
        impl->ok = impl->init();
    }
    return impl->ok;
}

bool GpuIsp::convert(const GpuFrame& f) {
    const bool bayerOk = f.bayer == RAW10_BGGR || f.bayer == RAW10_GBRG ||
                         f.bayer == RAW10_RGGB || f.bayer == RAW10_GRBG;
    if (!f.isp || !f.y || !f.cb || !f.cr || !bayerOk || (f.width | f.height) % 4 ||
        f.width < 8 || f.height < 8 || f.width > 16384 || f.height > 16384 ||
        f.stride < f.width / 4 * 5 || f.stride > 65536 || f.stride % 4 ||
        f.len < static_cast<size_t>(f.stride) * f.height || f.yStride < f.width / 2 ||
        f.cStride < f.width / 4)
        return false;
    if (!available()) return false;
    std::lock_guard<std::mutex> l(lock);
    if (!impl->ok) return false;
    if (!impl->run(f)) {
        impl->ok = false;
        ALOGE("GPU ISP failed; the preview stays on the CPU");
        return false;
    }
    return true;
}

void GpuIsp::releaseImports() {
    std::lock_guard<std::mutex> l(lock);
    if (impl->dev) impl->releaseImports();
}

void GpuIsp::setProfiling(bool on) {
    std::lock_guard<std::mutex> l(lock);
    impl->profile = on;
}

void GpuIsp::disable() {
    std::lock_guard<std::mutex> l(lock);
    impl->tried = true;
    impl->ok = false;
}

std::string GpuIsp::describe() {
    std::lock_guard<std::mutex> l(lock);
    if (!impl->ok) return "off";
    return impl->name + (impl->dmabuf ? ", dma-buf import" : ", copy");
}

GpuIsp::Timing GpuIsp::takeTiming() {
    std::lock_guard<std::mutex> l(lock);
    const Timing t = impl->timing;
    impl->timing = Timing{};
    return t;
}

}  // namespace camss
