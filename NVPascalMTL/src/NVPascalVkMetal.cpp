#include "NVPascalVkMetal.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fstream>
#include <libgen.h>
#include <os/log.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace {

constexpr size_t kBufferSlabBytes = 4ULL * 1024ULL * 1024ULL;

static std::string nvCacheBaseDir() {
    if (const char *home = getenv("HOME");
        home && home[0] != '\0' &&
        std::strcmp(home, "/var/empty") != 0 &&
        std::strncmp(home, "/var/empty/", 11) != 0) {
        return std::string(home) + "/Library/Caches/NVMTLDriver";
    }
    if (const char *tmp = getenv("TMPDIR"); tmp && tmp[0] != '\0') {
        return std::string(tmp) + "/NVMTLDriver";
    }
    return {};
}

static void nvEnsureDirRecursive(const std::string &dir) {
    if (dir.empty()) return;
    std::string cur;
    cur.reserve(dir.size());
    for (size_t i = 0; i < dir.size(); ++i) {
        cur.push_back(dir[i]);
        if (dir[i] == '/' && cur.size() > 1) {
            (void)mkdir(cur.c_str(), 0755);
        }
    }
    (void)mkdir(dir.c_str(), 0755);
}

struct NvFnv128 {
    uint64_t h1 {0xcbf29ce484222325ULL};
    uint64_t h2 {0x84222325cbf29ce4ULL};
    void update(const void *data, size_t len) {
        const auto *p = static_cast<const uint8_t *>(data);
        for (size_t i = 0; i < len; ++i) {
            h1 ^= static_cast<uint64_t>(p[i]);
            h1 *= 0x100000001b3ULL;
            h2 ^= static_cast<uint64_t>(p[i]) ^ 0x9eU;
            h2 *= 0x100000001f7ULL;
        }
    }
    template <typename T>
    void updateVal(const T &v) {
        update(&v, sizeof(T));
    }
    void updateStr(const std::string &s) {
        uint64_t n = static_cast<uint64_t>(s.size());
        updateVal(n);
        if (!s.empty()) update(s.data(), s.size());
    }
    std::string hex() const {
        char buf[33];
        std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                      static_cast<unsigned long long>(h1),
                      static_cast<unsigned long long>(h2));
        return std::string(buf, 32);
    }
};

static std::string nvSpirvDiskCachePath(NvAirStage targetStage,
                                        const std::string &name,
                                        const std::vector<uint8_t> &bitcode,
                                        const std::vector<NvAirFuncConstValue> &funcConsts,
                                        std::string *outDir = nullptr) {
    if (const char *dis = getenv("NVMTL_NO_SPIRV_CACHE"); dis && dis[0] == '1') {
        return {};
    }
    std::string base = nvCacheBaseDir();
    if (base.empty()) return {};
    std::string dir = base + "/spirv_v1";
    if (outDir) *outDir = dir;

    NvFnv128 h;
    static const char kVerTag[] = "nvair_v22x_1";
    h.update(kVerTag, sizeof(kVerTag) - 1);
    uint32_t st = static_cast<uint32_t>(targetStage);
    h.updateVal(st);
    h.updateStr(name);
    uint64_t bcSz = static_cast<uint64_t>(bitcode.size());
    h.updateVal(bcSz);
    if (!bitcode.empty()) h.update(bitcode.data(), bitcode.size());

    std::vector<size_t> order(funcConsts.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        const auto &fa = funcConsts[a];
        const auto &fb = funcConsts[b];
        if (fa.byName != fb.byName) return fa.byName < fb.byName;
        if (fa.index != fb.index) return fa.index < fb.index;
        return fa.name < fb.name;
    });
    uint64_t fcCount = static_cast<uint64_t>(order.size());
    h.updateVal(fcCount);
    for (size_t idx : order) {
        const auto &fc = funcConsts[idx];
        uint8_t bn = fc.byName ? 1U : 0U;
        h.updateVal(bn);
        h.updateVal(fc.index);
        h.updateStr(fc.name);
        h.updateVal(fc.dataType);
        uint64_t bsz = static_cast<uint64_t>(fc.bytes.size());
        h.updateVal(bsz);
        if (!fc.bytes.empty()) h.update(fc.bytes.data(), fc.bytes.size());
    }
    return dir + "/" + h.hex() + ".spv";
}

static bool nvLoadSpirvDiskCache(const std::string &path, std::vector<uint32_t> &outSpirv) {
    if (path.empty()) return false;
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.good()) return false;
    std::streamsize sz = ifs.tellg();
    constexpr std::streamsize kMaxSpvBytes = 16 * 1024 * 1024;
    if (sz < 20 || (sz % 4) != 0 || sz > kMaxSpvBytes) return false;
    std::vector<uint32_t> words(static_cast<size_t>(sz / 4));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char *>(words.data()), sz)) return false;
    if (words[0] != 0x07230203U) return false; // spv::MagicNumber
    outSpirv = std::move(words);
    return true;
}

static void nvCleanupStaleTmpFiles(const std::string &dir) {
    if (dir.empty()) return;
    DIR *dp = opendir(dir.c_str());
    if (!dp) return;
    const time_t now = std::time(nullptr);
    while (struct dirent *de = readdir(dp)) {
        const char *n = de->d_name;
        const char *marker = std::strstr(n, ".tmp.");
        if (!marker) continue;
        const char *pidStr = marker + 5;
        char *endPtr = nullptr;
        long pidVal = std::strtol(pidStr, &endPtr, 10);
        const bool deadPid = (endPtr != pidStr && pidVal > 0 &&
                              kill(static_cast<pid_t>(pidVal), 0) != 0 && errno == ESRCH);
        std::string full = dir + "/" + n;
        struct stat st {};
        if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (deadPid || (now > st.st_mtime + 60)) {
            (void)unlink(full.c_str());
        }
    }
    closedir(dp);
}

static void nvPruneSpirvDiskCache(const std::string &dir) {
    if (dir.empty()) return;
    nvCleanupStaleTmpFiles(dir);
    DIR *dp = opendir(dir.c_str());
    if (!dp) return;
    struct Entry {
        std::string path;
        time_t      mtime;
        size_t      size;
    };
    std::vector<Entry> entries;
    size_t totalBytes = 0;
    while (struct dirent *de = readdir(dp)) {
        const char *n = de->d_name;
        size_t nlen = std::strlen(n);
        if (nlen < 5 || std::strcmp(n + nlen - 4, ".spv") != 0) continue;
        std::string full = dir + "/" + n;
        struct stat st {};
        if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        size_t fsz = (st.st_size > 0) ? static_cast<size_t>(st.st_size) : 0U;
        totalBytes += fsz;
        entries.push_back({std::move(full), st.st_mtime, fsz});
    }
    closedir(dp);
    constexpr size_t kMaxFiles = 512U;
    constexpr size_t kMaxBytes = 64ULL * 1024ULL * 1024ULL;
    if (entries.size() <= kMaxFiles && totalBytes <= kMaxBytes) return;
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
        return a.mtime < b.mtime;
    });
    size_t count = entries.size();
    for (const auto &e : entries) {
        if (count <= kMaxFiles && totalBytes <= kMaxBytes) break;
        if (unlink(e.path.c_str()) == 0) {
            --count;
            totalBytes = (totalBytes > e.size) ? (totalBytes - e.size) : 0U;
        }
    }
}

static void nvSaveSpirvDiskCache(const std::string &dir,
                                 const std::string &path,
                                 const std::vector<uint32_t> &spirv) {
    if (dir.empty() || path.empty() || spirv.size() < 5 || spirv[0] != 0x07230203U) return;
    nvEnsureDirRecursive(dir);
    uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    std::string tmpPath = path + ".tmp." + std::to_string(getpid()) + "." + std::to_string(tid);
    size_t nbytes = spirv.size() * sizeof(uint32_t);
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs.good()) return;
        ofs.write(reinterpret_cast<const char *>(spirv.data()), static_cast<std::streamsize>(nbytes));
        if (!ofs.good()) {
            unlink(tmpPath.c_str());
            return;
        }
    }
    if (rename(tmpPath.c_str(), path.c_str()) != 0) {
        unlink(tmpPath.c_str());
        return;
    }
    static std::atomic<uint32_t> sSpvWrites {0U};
    if ((sSpvWrites.fetch_add(1U, std::memory_order_relaxed) % 32U) == 31U) {
        static std::mutex sPruneMu;
        std::unique_lock<std::mutex> lk(sPruneMu, std::try_to_lock);
        if (lk.owns_lock()) {
            nvPruneSpirvDiskCache(dir);
        }
    }
}

static uint32_t vkFormatBytesPerPixel(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SRGB:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8_SINT:
    case VK_FORMAT_S8_UINT:
        return 1U;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SRGB:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_SINT:
        return 2U;
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32_SFLOAT:
        return 4U;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32_SFLOAT:
        return 8U;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT:
        return 16U;
    default:
        return 4U;
    }
}

static bool vkFormatSupportsStorageImage(VkFormat fmt) {
    switch (fmt) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8_SINT:
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        return true;
    default:
        return false;
    }
}

static bool vkFormatHasDepth(VkFormat fmt) {
    return fmt == VK_FORMAT_D32_SFLOAT || fmt == VK_FORMAT_D24_UNORM_S8_UINT ||
           fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || fmt == VK_FORMAT_D16_UNORM;
}

static bool vkFormatHasStencil(VkFormat fmt) {
    return fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT ||
           fmt == VK_FORMAT_S8_UINT;
}

static bool vkFormatIsDepthStencil(VkFormat fmt) {
    return vkFormatHasDepth(fmt) || vkFormatHasStencil(fmt);
}

static VkSampleCountFlagBits vkSampleCountFlag(uint32_t samples) {
    if (samples >= 8U) return VK_SAMPLE_COUNT_8_BIT;
    if (samples >= 4U) return VK_SAMPLE_COUNT_4_BIT;
    if (samples >= 2U) return VK_SAMPLE_COUNT_2_BIT;
    return VK_SAMPLE_COUNT_1_BIT;
}

} // namespace

#define NVMTL_LOAD_SYM(api, handle, sym)                                    \
    do {                                                                    \
        (api).sym = reinterpret_cast<PFN_##sym>(dlsym((handle), #sym));     \
        if (!(api).sym) {                                                   \
            if (errOut) *errOut = std::string("Missing Vulkan symbol: ") + #sym; \
            dlclose(handle);                                                \
            return nullptr;                                                 \
        }                                                                   \
    } while (0)

#define NVMTL_LOAD_INST(api, inst, sym)                                     \
    do {                                                                    \
        (api).sym = reinterpret_cast<PFN_##sym>(                            \
            (api).vkGetInstanceProcAddr((inst), #sym));                     \
        if (!(api).sym) {                                                   \
            if (errOut) *errOut = std::string("Missing instance proc: ") + #sym; \
            return nullptr;                                                 \
        }                                                                   \
    } while (0)

struct NvMtlBufferSlab {
    struct Range {
        size_t offset {0};
        size_t size {0};
    };
    uint32_t           memTypeIndex {0};
    size_t             totalSize {0};
    VkDeviceMemory     memory {VK_NULL_HANDLE};
    void              *mapped {nullptr};
    std::vector<Range> freeRanges;
};

NvMtlBuffer::~NvMtlBuffer() {
    if (!dev_) return;
    const auto &v = dev_->vk();
    if (slab_) {
        if (buffer_ != VK_NULL_HANDLE) v.vkDestroyBuffer(dev_->vkDevice(), buffer_, nullptr);
        dev_->freeToSlab(slab_, slabOffset_, slabAllocSize_);
        mapped_ = nullptr;
        slab_.reset();
        return;
    }
    if (mapped_ && memory_ != VK_NULL_HANDLE) {
        v.vkUnmapMemory(dev_->vkDevice(), memory_);
        mapped_ = nullptr;
    }
    if (buffer_ != VK_NULL_HANDLE) v.vkDestroyBuffer(dev_->vkDevice(), buffer_, nullptr);
    if (memory_ != VK_NULL_HANDLE) v.vkFreeMemory(dev_->vkDevice(), memory_, nullptr);
}

NvMtlTexture::~NvMtlTexture() {
    if (!dev_) return;
    const auto &v = dev_->vk();
    VkDevice d = dev_->vkDevice();
    if (view_ != VK_NULL_HANDLE) v.vkDestroyImageView(d, view_, nullptr);
    if (!isView_) {
        if (image_ != VK_NULL_HANDLE) v.vkDestroyImage(d, image_, nullptr);
        if (memory_ != VK_NULL_HANDLE) v.vkFreeMemory(d, memory_, nullptr);
    }
    parentTex_.reset();
}

bool NvMtlTexture::syncFromIOSurfaceIfNeeded(NvMtlCommandBuffer &cb) {
    if (!dev_) return false;
    if (ioSurfaceId_ != 0U) {
        auto latest = cb.findLatestIOSurfaceWrite(ioSurfaceId_, ioPlane_);
        if (latest && latest.get() != this &&
            latest->width() == width_ && latest->height() == height_ &&
            latest->vkFormat() == format_) {
            cb.keepTransientTexture(latest);
            cb.keepTransientTexture(shared_from_this());
            cb.transitionImage(latest, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            cb.transitionImage(shared_from_this(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageCopy reg {};
            reg.srcSubresource = {latest->aspectMask(), 0, 0, 1};
            reg.dstSubresource = {aspectMask_, 0, 0, 1};
            reg.extent         = {width_, height_, 1};
            dev_->vk().vkCmdCopyImage(cb.cmdBuf_, latest->vkImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                      image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
            cb.transitionImage(shared_from_this(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            std::lock_guard<std::mutex> lk(ioSyncMu_);
            haveIoSeed_    = true;
            ioLoadPending_ = false;
            hasGpuData_    = true;
            if (ioSeedFn_) lastIoSeed_ = ioSeedFn_();
            cb.recorded_ = true;
            return true;
        }
    }
    if (!needsIoUpload()) return false;
    std::shared_ptr<NvMtlBuffer> srcBuf;
    uint32_t rowPixels = width_;
    uint32_t bpp = vkFormatBytesPerPixel(format_);
    {
        std::lock_guard<std::mutex> lk(ioSyncMu_);
        if (ioZeroCopy_) {
            srcBuf = ioStaging_;
            if (ioRowBytes_ >= width_ * bpp && (ioRowBytes_ % bpp) == 0U) {
                rowPixels = ioRowBytes_ / bpp;
            }
            if (ioSeedFn_) lastIoSeed_ = ioSeedFn_();
        } else {
            if (!ioUploadStaging_) {
                ioUploadStaging_ = dev_->newBuffer(ioStaging_->length());
                if (!ioUploadStaging_) return false;
            }
            uint32_t seed = 0U;
            if (!ioLoadCb_(*ioUploadStaging_, &seed)) {
                return false;
            }
            lastIoSeed_ = seed;
            srcBuf = ioUploadStaging_;
        }
        haveIoSeed_    = true;
        ioLoadPending_ = false;
        hasGpuData_    = true;
    }
    cb.keepTransientBuffer(srcBuf);
    cb.transitionImage(shared_from_this(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy reg {};
    reg.bufferOffset     = 0;
    reg.bufferRowLength  = rowPixels;
    reg.imageSubresource = {aspectMask_, 0, 0, 1};
    reg.imageOffset      = {0, 0, 0};
    reg.imageExtent      = {width_, height_, 1};
    dev_->vk().vkCmdCopyBufferToImage(cb.cmdBuf_, srcBuf->vkBuffer(), image_,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    cb.transitionImage(shared_from_this(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    cb.recorded_ = true;
    return true;
}

bool NvMtlFunction::compileForStage(NvAirStage targetStage,
                                    std::vector<uint32_t> &outSpirv,
                                    std::string *errOut) const {
    if (hasStitchGraph_) {
        NvAirStitchGraphSpec spec = stitchGraph_;
        spec.outputStage = targetStage;
        return nvTranslateStitchedGraphToSpirv(spec, outSpirv, errOut);
    }
    if (!bitcode_.empty()) {
        std::string cacheDir;
        std::string cachePath = nvSpirvDiskCachePath(targetStage, name_, bitcode_, funcConsts_, &cacheDir);
        if (!cachePath.empty() && nvLoadSpirvDiskCache(cachePath, outSpirv)) {
            return true;
        }
        NvAirEntryOptions opts;
        opts.entryName  = name_;
        opts.stage      = targetStage;
        opts.funcConsts = funcConsts_;
        if (!nvTranslateAirBitcodeToSpirv(bitcode_.data(), bitcode_.size(), opts, outSpirv, errOut)) {
            return false;
        }
        if (!cachePath.empty()) {
            nvSaveSpirvDiskCache(cacheDir, cachePath, outSpirv);
        }
        return true;
    }
    if (!spirv_.empty()) {
        outSpirv = spirv_;
        return true;
    }
    if (errOut) *errOut = "Function has no AIR bitcode or SPIR-V";
    return false;
}

std::shared_ptr<NvMtlLibrary> NvMtlLibrary::createFromMetallib(const uint8_t *data,
                                                               size_t size,
                                                               std::string *errOut) {
    NvMetallibArchive archive;
    if (!nvParseMetallib(data, size, archive, errOut, false)) {
        return nullptr;
    }
    auto lib = std::make_shared<NvMtlLibrary>();
    if (archive.sliceOffset + archive.sliceSize <= size && archive.sliceSize > 0U) {
        lib->rawSlice_.assign(data + archive.sliceOffset,
                              data + archive.sliceOffset + archive.sliceSize);
    }
    lib->entries_ = std::move(archive.functions);
    if (lib->entries_.empty()) {
        if (errOut && errOut->empty()) *errOut = "No functions found in metallib";
        return nullptr;
    }
    return lib;
}

std::shared_ptr<NvMtlLibrary> NvMtlLibrary::createFromEntries(std::vector<NvMetallibFunction> entries,
                                                              std::string *errOut) {
    if (entries.empty()) {
        if (errOut) *errOut = "No functions found in compiled library";
        return nullptr;
    }
    auto lib = std::make_shared<NvMtlLibrary>();
    lib->entries_ = std::move(entries);
    return lib;
}

std::shared_ptr<NvMtlLibrary> NvMtlLibrary::createFromSpirv(const std::string &entryName,
                                                            NvAirStage stage,
                                                            std::vector<uint32_t> spirv) {
    auto lib = std::make_shared<NvMtlLibrary>();
    auto fn  = std::make_shared<NvMtlFunction>();
    fn->name_  = entryName;
    fn->stage_ = stage;
    fn->spirv_ = std::move(spirv);
    lib->functions_.push_back(std::move(fn));
    return lib;
}

std::shared_ptr<NvMtlLibrary> NvMtlLibrary::createFromStitchedGraphs(std::vector<NvAirStitchGraphSpec> graphs,
                                                                     std::string *errOut) {
    if (graphs.empty()) {
        if (errOut) *errOut = "No stitched graphs provided";
        return nullptr;
    }
    auto lib = std::make_shared<NvMtlLibrary>();
    for (auto &g : graphs) {
        std::vector<uint32_t> spv;
        std::string localErr;
        if (!nvTranslateStitchedGraphToSpirv(g, spv, &localErr)) {
            if (errOut) *errOut = localErr;
            return nullptr;
        }
        auto fn = std::make_shared<NvMtlFunction>();
        fn->name_           = g.outputFnName;
        fn->stage_          = g.outputStage;
        fn->hasStitchGraph_ = true;
        fn->stitchGraph_    = std::move(g);
        fn->spirv_          = std::move(spv);
        lib->functions_.push_back(std::move(fn));
    }
    return lib;
}

std::vector<std::string> NvMtlLibrary::functionNames() const {
    std::vector<std::string> names;
    names.reserve(entries_.size() + functions_.size());
    for (const auto &e : entries_) names.push_back(e.name);
    for (const auto &f : functions_) {
        bool dup = false;
        for (const auto &n : names) {
            if (n == f->name()) { dup = true; break; }
        }
        if (!dup) names.push_back(f->name());
    }
    return names;
}

std::shared_ptr<NvMtlFunction> NvMtlLibrary::functionWithName(const std::string &name,
                                                              const std::vector<NvAirFuncConstValue> &funcConsts,
                                                              std::string *errOut) {
    if (funcConsts.empty()) {
        for (const auto &fn : functions_) {
            if (fn->name() == name) return fn;
        }
    } else {
        // Stitched graphs / prebuilt SPIR-V functions matched by name
        for (const auto &fn : functions_) {
            if (fn->name() == name && fn->hasStitchGraph()) {
                auto clone = std::make_shared<NvMtlFunction>(*fn);
                clone->stitchGraph_.funcConsts = funcConsts;
                std::vector<uint32_t> spv;
                if (!clone->compileForStage(clone->stage_, spv, errOut)) return nullptr;
                clone->spirv_ = std::move(spv);
                return clone;
            }
        }
    }
    for (const auto &e : entries_) {
        if (e.name != name) continue;
        auto fn = std::make_shared<NvMtlFunction>();
        fn->name_       = e.name;
        fn->stage_      = (e.stage == NvAirStage::Unknown) ? NvAirStage::Compute : e.stage;
        fn->funcConsts_ = funcConsts;
        if (!e.bitcode.empty()) {
            fn->bitcode_ = e.bitcode;
        } else {
            if (e.bitcodeOffset + e.bitcodeSize > rawSlice_.size() || e.bitcodeSize < 4U) {
                if (errOut) *errOut = "Invalid function bitcode slice";
                return nullptr;
            }
            fn->bitcode_.assign(rawSlice_.data() + e.bitcodeOffset,
                                rawSlice_.data() + e.bitcodeOffset + e.bitcodeSize);
        }

        std::vector<uint32_t> spv;
        std::string localErr;
        if (!fn->compileForStage(fn->stage_, spv, &localErr)) {
            if (fn->stage_ == NvAirStage::Visible || fn->stage_ == NvAirStage::Stitchable) {
                // Visible/stitchable functions remain valid inputs for MTLStitchedLibraryDescriptor even if standalone lowering isn't needed yet.
                if (funcConsts.empty()) functions_.push_back(fn);
                return fn;
            }
            if (errOut) *errOut = localErr;
            return nullptr;
        }
        fn->spirv_ = std::move(spv);
        if (funcConsts.empty()) functions_.push_back(fn);
        return fn;
    }
    return nullptr;
}

NvMtlComputePipeline::~NvMtlComputePipeline() {
    if (!dev_) return;
    const auto &v = dev_->vk();
    VkDevice d = dev_->vkDevice();
    for (const auto &kv : variants_) {
        if (kv.second != VK_NULL_HANDLE) v.vkDestroyPipeline(d, kv.second, nullptr);
    }
    variants_.clear();
    if (pipeline_ != VK_NULL_HANDLE) v.vkDestroyPipeline(d, pipeline_, nullptr);
    if (pipeLayout_ != VK_NULL_HANDLE) v.vkDestroyPipelineLayout(d, pipeLayout_, nullptr);
    if (dsl_ != VK_NULL_HANDLE) v.vkDestroyDescriptorSetLayout(d, dsl_, nullptr);
    if (shaderMod_ != VK_NULL_HANDLE) v.vkDestroyShaderModule(d, shaderMod_, nullptr);
}

VkPipeline NvMtlComputePipeline::pipelineForLocalSize(uint32_t tx, uint32_t ty, uint32_t tz) {
    tx = (tx == 0U) ? 64U : tx;
    ty = (ty == 0U) ? 1U : ty;
    tz = (tz == 0U) ? 1U : tz;
    if (tx == 64U && ty == 1U && tz == 1U) {
        return pipeline_;
    }
    const uint64_t key = (static_cast<uint64_t>(tx) & 0xFFFFFULL) |
                         ((static_cast<uint64_t>(ty) & 0xFFFFFULL) << 20) |
                         ((static_cast<uint64_t>(tz) & 0xFFFFFULL) << 40);
    std::lock_guard<std::mutex> lk(variantMu_);
    for (const auto &kv : variants_) {
        if (kv.first == key) return kv.second;
    }
    if (!dev_ || shaderMod_ == VK_NULL_HANDLE || pipeLayout_ == VK_NULL_HANDLE) {
        return pipeline_;
    }
    uint32_t specData[3] = { tx, ty, tz };
    VkSpecializationMapEntry specEntries[3] = {
        { 0U, 0U, sizeof(uint32_t) },
        { 1U, sizeof(uint32_t), sizeof(uint32_t) },
        { 2U, 2U * sizeof(uint32_t), sizeof(uint32_t) },
    };
    VkSpecializationInfo specInfo { 3U, specEntries, sizeof(specData), specData };
    VkComputePipelineCreateInfo cpci {};
    cpci.sType                     = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType               = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage               = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module              = shaderMod_;
    cpci.stage.pName               = entryName_.c_str();
    cpci.stage.pSpecializationInfo = &specInfo;
    cpci.layout                    = pipeLayout_;
    VkPipeline vp = VK_NULL_HANDLE;
    if (dev_->vk().vkCreateComputePipelines(dev_->vkDevice(), dev_->vkPipelineCache(), 1, &cpci, nullptr, &vp) != VK_SUCCESS) {
        return pipeline_;
    }
    variants_.push_back({key, vp});
    return vp;
}

NvMtlRenderPipeline::~NvMtlRenderPipeline() {
    if (!dev_) return;
    const auto &v = dev_->vk();
    VkDevice d = dev_->vkDevice();
    for (const auto &vr : variants_) {
        if (vr.pipe != VK_NULL_HANDLE) v.vkDestroyPipeline(d, vr.pipe, nullptr);
    }
    if (pipeline_ != VK_NULL_HANDLE) v.vkDestroyPipeline(d, pipeline_, nullptr);
    if (pipeLayout_ != VK_NULL_HANDLE) v.vkDestroyPipelineLayout(d, pipeLayout_, nullptr);
    if (dsl_ != VK_NULL_HANDLE) v.vkDestroyDescriptorSetLayout(d, dsl_, nullptr);
    if (renderPass_ != VK_NULL_HANDLE) v.vkDestroyRenderPass(d, renderPass_, nullptr);
    if (renderPassLoad_ != VK_NULL_HANDLE) v.vkDestroyRenderPass(d, renderPassLoad_, nullptr);
    if (vertMod_ != VK_NULL_HANDLE) v.vkDestroyShaderModule(d, vertMod_, nullptr);
    if (fragMod_ != VK_NULL_HANDLE) v.vkDestroyShaderModule(d, fragMod_, nullptr);
}

static uint64_t hashDsConfig(const NvMtlDepthStencilStateDesc &ds, uint32_t fRef, uint32_t bRef) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t x) { h ^= x; h *= 1099511628211ULL; };
    mix(ds.depthTestEnable ? 1ULL : 0ULL);
    mix(ds.depthWriteEnable ? 1ULL : 0ULL);
    mix(static_cast<uint64_t>(ds.depthCompareOp));
    mix(ds.stencilTestEnable ? 1ULL : 0ULL);
    mix(static_cast<uint64_t>(ds.frontStencil.compareOp));
    mix(static_cast<uint64_t>(ds.frontStencil.failOp));
    mix(static_cast<uint64_t>(ds.frontStencil.passOp));
    mix(static_cast<uint64_t>(ds.frontStencil.depthFailOp));
    mix(fRef);
    mix(bRef);
    return h;
}

VkPipeline NvMtlRenderPipeline::pipelineForDepthStencil(const NvMtlDepthStencilStateDesc &ds,
                                                        uint32_t frontRef,
                                                        uint32_t backRef) {
    if (!dev_ || vertMod_ == VK_NULL_HANDLE || fragMod_ == VK_NULL_HANDLE) return pipeline_;
    if (!ds.depthTestEnable && !ds.depthWriteEnable && !ds.stencilTestEnable) {
        return pipeline_;
    }
    uint64_t key = hashDsConfig(ds, frontRef, backRef);
    std::lock_guard<std::mutex> lk(variantMutex_);
    for (const auto &v : variants_) {
        if (v.key == key) return v.pipe;
    }

    VkPipelineShaderStageCreateInfo stages[2] {};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                 VK_SHADER_STAGE_VERTEX_BIT, vertMod_, vertEntry_.empty() ? "main" : vertEntry_.c_str(), nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                 VK_SHADER_STAGE_FRAGMENT_BIT, fragMod_, fragEntry_.empty() ? "main" : fragEntry_.c_str(), nullptr};

    VkPipelineVertexInputStateCreateInfo vi {
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0,
        static_cast<uint32_t>(desc_.vertexBindings.size()),
        desc_.vertexBindings.empty() ? nullptr : desc_.vertexBindings.data(),
        static_cast<uint32_t>(desc_.vertexAttributes.size()),
        desc_.vertexAttributes.empty() ? nullptr : desc_.vertexAttributes.data()};
    VkPipelineInputAssemblyStateCreateInfo ia {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                              desc_.topology, VK_FALSE};
    VkPipelineViewportStateCreateInfo vps {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynStates};
    VkPipelineRasterizationStateCreateInfo rs {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, nullptr, 0,
                                               VK_FALSE, VK_FALSE, VK_POLYGON_MODE_FILL, desc_.cullMode,
                                               desc_.frontFace, VK_FALSE, 0.0f, 0.0f, 0.0f, 1.0f};
    VkPipelineMultisampleStateCreateInfo ms {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0,
                                           vkSampleCountFlag(desc_.sampleCount), VK_FALSE, 0.0f, nullptr, VK_FALSE, VK_FALSE};

    VkPipelineDepthStencilStateCreateInfo dsi {};
    dsi.sType                 = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dsi.depthTestEnable       = ds.depthTestEnable ? VK_TRUE : VK_FALSE;
    dsi.depthWriteEnable      = ds.depthWriteEnable ? VK_TRUE : VK_FALSE;
    dsi.depthCompareOp        = ds.depthCompareOp;
    dsi.stencilTestEnable     = ds.stencilTestEnable ? VK_TRUE : VK_FALSE;
    dsi.front                 = ds.frontStencil;
    dsi.front.reference       = frontRef;
    dsi.back                  = ds.backStencil;
    dsi.back.reference        = backRef;

    VkPipelineColorBlendAttachmentState cba {desc_.blendEnable ? VK_TRUE : VK_FALSE,
                                             desc_.srcColorBlendFactor, desc_.dstColorBlendFactor, desc_.colorBlendOp,
                                             desc_.srcAlphaBlendFactor, desc_.dstAlphaBlendFactor, desc_.alphaBlendOp,
                                             desc_.colorWriteMask};
    VkPipelineColorBlendStateCreateInfo cb {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0,
                                          VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba, {0, 0, 0, 0}};

    VkGraphicsPipelineCreateInfo gpci {};
    gpci.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount          = 2;
    gpci.pStages             = stages;
    gpci.pVertexInputState   = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState      = &vps;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState   = &ms;
    gpci.pDepthStencilState  = hasDepthStencil() ? &dsi : nullptr;
    gpci.pColorBlendState    = &cb;
    gpci.pDynamicState       = &dyn;
    gpci.layout              = pipeLayout_;
    gpci.renderPass          = renderPass_;
    VkPipeline vp = VK_NULL_HANDLE;
    if (dev_->vk().vkCreateGraphicsPipelines(dev_->vkDevice(), dev_->vkPipelineCache(), 1, &gpci, nullptr, &vp) != VK_SUCCESS) {
        return pipeline_;
    }
    variants_.push_back({key, vp});
    return vp;
}

NvMtlSampler::~NvMtlSampler() {
    if (!dev_) return;
    if (sampler_ != VK_NULL_HANDLE && dev_->vk().vkDestroySampler) {
        dev_->vk().vkDestroySampler(dev_->vkDevice(), sampler_, nullptr);
    }
}

NvMtlCommandBuffer::~NvMtlCommandBuffer() {
    if (!dev_) return;
    if (submitted_ && !completed_) {
        waitUntilCompleted(3000000000ULL);
    } else if (!submitted_) {
        for (const auto &tex : flushTextures_) {
            if (tex) tex->cancelPendingFlush();
        }
        flushTextures_.clear();
    }
    const auto &v = dev_->vk();
    VkDevice d = dev_->vkDevice();
    if (submitFence_ != VK_NULL_HANDLE) {
        v.vkDestroyFence(d, submitFence_, nullptr);
        submitFence_ = VK_NULL_HANDLE;
    }
    for (VkFramebuffer fb : tempFramebuffers_) {
        if (fb != VK_NULL_HANDLE) v.vkDestroyFramebuffer(d, fb, nullptr);
    }
    for (VkDescriptorPool dp : descPools_) {
        if (dp != VK_NULL_HANDLE) v.vkDestroyDescriptorPool(d, dp, nullptr);
    }
    if (cmdPool_ != VK_NULL_HANDLE) v.vkDestroyCommandPool(d, cmdPool_, nullptr);
}

void NvMtlCommandBuffer::transitionImage(const std::shared_ptr<NvMtlTexture> &tex, VkImageLayout newLayout) {
    if (!dev_ || !tex || tex->vkImage() == VK_NULL_HANDLE || cmdBuf_ == VK_NULL_HANDLE) return;
    VkImageLayout oldLayout = tex->currentLayout();
    if (oldLayout == newLayout) return;

    auto accessAndStage = [](VkImageLayout l, VkAccessFlags &acc, VkPipelineStageFlags &stg) {
        switch (l) {
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            acc = VK_ACCESS_TRANSFER_WRITE_BIT; stg = VK_PIPELINE_STAGE_TRANSFER_BIT; break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            acc = VK_ACCESS_TRANSFER_READ_BIT; stg = VK_PIPELINE_STAGE_TRANSFER_BIT; break;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            acc = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            stg = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; break;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            acc = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            stg = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT; break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            acc = VK_ACCESS_SHADER_READ_BIT;
            stg = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            break;
        case VK_IMAGE_LAYOUT_GENERAL:
            acc = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            stg = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            break;
        default:
            acc = 0; stg = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; break;
        }
    };

    VkAccessFlags srcAcc = 0, dstAcc = 0;
    VkPipelineStageFlags srcStg = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkPipelineStageFlags dstStg = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    accessAndStage(oldLayout, srcAcc, srcStg);
    accessAndStage(newLayout, dstAcc, dstStg);

    VkImageMemoryBarrier bar {};
    bar.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.srcAccessMask       = srcAcc;
    bar.dstAccessMask       = dstAcc;
    bar.oldLayout           = oldLayout;
    bar.newLayout           = newLayout;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image               = tex->vkImage();
    uint32_t mips   = tex->isView() ? 1U : std::max<uint32_t>(1U, tex->mipLevels());
    uint32_t layers = tex->isView() ? 1U : std::max<uint32_t>(1U, tex->arrayLayers());
    if (tex->isView() && tex->baseMipLevel() == 0U && tex->baseArrayLayer() == 0U) {
        mips   = std::max<uint32_t>(1U, tex->mipLevels());
        layers = std::max<uint32_t>(1U, tex->arrayLayers());
    }
    bar.subresourceRange    = {tex->aspectMask(), tex->isView() ? tex->baseMipLevel() : 0U, mips,
                               tex->isView() ? tex->baseArrayLayer() : 0U, layers};
    dev_->vk().vkCmdPipelineBarrier(cmdBuf_, srcStg, dstStg, 0, 0, nullptr, 0, nullptr, 1, &bar);
    tex->setCurrentLayout(newLayout);
}

void NvMtlCommandBuffer::bindShaderDescriptors(VkPipelineBindPoint bp,
                                                const std::shared_ptr<NvMtlRenderPipeline> *renderPipe,
                                                const std::shared_ptr<NvMtlComputePipeline> *computePipe,
                                                const NvMtlStageResources &res) {
    const auto &schema = renderPipe ? (*renderPipe)->schema() : (*computePipe)->schema();
    VkDescriptorSetLayout dsl = renderPipe ? (*renderPipe)->descriptorSetLayout() : (*computePipe)->descriptorSetLayout();
    VkPipelineLayout layout   = renderPipe ? (*renderPipe)->pipelineLayout() : (*computePipe)->pipelineLayout();
    if (schema.empty() || dsl == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) return;

    const auto &v = dev_->vk();
    VkDevice d = dev_->vkDevice();

    uint32_t ssboCnt = 0, imgCnt = 0, smpCnt = 0, storImgCnt = 0;
    for (const auto &e : schema) {
        if (e.vkType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) ++ssboCnt;
        else if (e.vkType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) ++imgCnt;
        else if (e.vkType == VK_DESCRIPTOR_TYPE_SAMPLER) ++smpCnt;
        else if (e.vkType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) ++storImgCnt;
    }
    std::vector<VkDescriptorPoolSize> pSizes;
    if (ssboCnt)    pSizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, ssboCnt});
    if (imgCnt)     pSizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, imgCnt});
    if (smpCnt)     pSizes.push_back({VK_DESCRIPTOR_TYPE_SAMPLER, smpCnt});
    if (storImgCnt) pSizes.push_back({VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, storImgCnt});

    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkDescriptorPoolCreateInfo dpci {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1,
                                     static_cast<uint32_t>(pSizes.size()), pSizes.data()};
    if (v.vkCreateDescriptorPool(d, &dpci, nullptr, &dp) != VK_SUCCESS) return;
    descPools_.push_back(dp);

    VkDescriptorSetAllocateInfo dsai {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl};
    VkDescriptorSet dset = VK_NULL_HANDLE;
    if (v.vkAllocateDescriptorSets(d, &dsai, &dset) != VK_SUCCESS) return;

    std::vector<VkDescriptorBufferInfo> dbis(schema.size());
    std::vector<VkDescriptorImageInfo>  diis(schema.size());
    std::vector<VkWriteDescriptorSet>   writes;
    writes.reserve(schema.size());

    for (size_t i = 0; i < schema.size(); ++i) {
        const auto &e = schema[i];
        VkWriteDescriptorSet w {};
        w.sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet          = dset;
        w.dstBinding      = e.binding;
        w.descriptorCount = 1;
        w.descriptorType  = e.vkType;

        if (e.vkType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            const NvMtlBufferSlot *slot = nullptr;
            if (e.binding < 128U && e.binding < res.primaryBuffers.size() && res.primaryBuffers[e.binding].buffer) {
                slot = &res.primaryBuffers[e.binding];
            } else if (e.binding >= 128U && (e.binding - 128U) < res.secondaryBuffers.size() &&
                       res.secondaryBuffers[e.binding - 128U].buffer) {
                slot = &res.secondaryBuffers[e.binding - 128U];
            }
            if (slot && slot->buffer && slot->offset < slot->buffer->length()) {
                size_t len = slot->buffer->length() - slot->offset;
                dbis[i] = {slot->buffer->vkBuffer(), slot->offset, len};
                keepTransientBuffer(slot->buffer);
            } else {
                auto db = dev_->dummyBuffer();
                dbis[i] = {db ? db->vkBuffer() : VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
            }
            w.pBufferInfo = &dbis[i];
            writes.push_back(w);
        } else if (e.vkType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || e.vkType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            uint32_t idx = (e.binding >= 512U) ? (e.binding - 512U) : ((e.binding >= 256U) ? (e.binding - 256U) : e.binding);
            bool isStorage = (e.vkType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
            std::shared_ptr<NvMtlTexture> tex = (idx < res.sampledTextures.size()) ? res.sampledTextures[idx] : nullptr;
            if (!tex) {
                tex = isStorage ? dev_->dummyStorageTexture() : dev_->dummySampledTexture();
            } else {
                keepTransientTexture(tex);
            }
            VkImageLayout lay = isStorage
                                    ? VK_IMAGE_LAYOUT_GENERAL
                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            diis[i] = {VK_NULL_HANDLE, tex ? tex->vkImageView() : VK_NULL_HANDLE, lay};
            w.pImageInfo = &diis[i];
            writes.push_back(w);
        } else if (e.vkType == VK_DESCRIPTOR_TYPE_SAMPLER) {
            uint32_t idx = (e.binding >= 384U) ? (e.binding - 384U) : e.binding;
            std::shared_ptr<NvMtlSampler> smp = (idx < res.samplers.size()) ? res.samplers[idx] : nullptr;
            if (!smp) {
                smp = dev_->dummySampler();
            } else {
                keepTransientSampler(smp);
            }
            diis[i] = {smp ? smp->vkSampler() : VK_NULL_HANDLE, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
            w.pImageInfo = &diis[i];
            writes.push_back(w);
        }
    }

    if (!writes.empty()) {
        v.vkUpdateDescriptorSets(d, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }
    v.vkCmdBindDescriptorSets(cmdBuf_, bp, layout, 0, 1, &dset, 0, nullptr);
}

void NvMtlCommandBuffer::encodeComputeDispatch(const std::shared_ptr<NvMtlComputePipeline> &pipe,
                                                const std::vector<std::shared_ptr<NvMtlBuffer>> &buffers,
                                                uint32_t groupsX,
                                                uint32_t groupsY,
                                                uint32_t groupsZ) {
    NvMtlStageResources res;
    res.primaryBuffers.reserve(buffers.size());
    for (const auto &b : buffers) res.primaryBuffers.push_back({b, 0});
    encodeComputeDispatchEx(pipe, res, groupsX, groupsY, groupsZ);
}

void NvMtlCommandBuffer::encodeComputeDispatchEx(const std::shared_ptr<NvMtlComputePipeline> &pipe,
                                                  const NvMtlStageResources &res,
                                                  uint32_t groupsX,
                                                  uint32_t groupsY,
                                                  uint32_t groupsZ,
                                                  uint32_t localX,
                                                  uint32_t localY,
                                                  uint32_t localZ) {
    if (!dev_ || !pipe || cmdBuf_ == VK_NULL_HANDLE) return;
    const auto &v = dev_->vk();

    for (const auto &e : pipe->schema()) {
        if (e.vkType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || e.vkType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            uint32_t idx = (e.binding >= 512U) ? (e.binding - 512U) : ((e.binding >= 256U) ? (e.binding - 256U) : e.binding);
            if (idx < res.sampledTextures.size() && res.sampledTextures[idx]) {
                const auto &tex = res.sampledTextures[idx];
                tex->syncFromIOSurfaceIfNeeded(*this);
                transitionImage(tex,
                                (e.vkType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                                    ? VK_IMAGE_LAYOUT_GENERAL
                                    : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
    }

    keepTransientComputePipeline(pipe);
    bindShaderDescriptors(VK_PIPELINE_BIND_POINT_COMPUTE, nullptr, &pipe, res);
    VkPipeline vkPipe = pipe->pipelineForLocalSize(localX, localY, localZ);
    v.vkCmdBindPipeline(cmdBuf_, VK_PIPELINE_BIND_POINT_COMPUTE, vkPipe);
    v.vkCmdDispatch(cmdBuf_, groupsX, groupsY, groupsZ);

    for (const auto &e : pipe->schema()) {
        if (e.vkType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            uint32_t idx = (e.binding >= 512U) ? (e.binding - 512U) : ((e.binding >= 256U) ? (e.binding - 256U) : e.binding);
            if (idx < res.sampledTextures.size() && res.sampledTextures[idx]) {
                const auto &tex = res.sampledTextures[idx];
                VkImageMemoryBarrier imgBar {};
                imgBar.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                imgBar.srcAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
                imgBar.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                imgBar.oldLayout           = VK_IMAGE_LAYOUT_GENERAL;
                imgBar.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
                imgBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                imgBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                imgBar.image               = tex->vkImage();
                uint32_t mips   = tex->isView() ? 1U : std::max<uint32_t>(1U, tex->mipLevels());
                uint32_t layers = tex->isView() ? 1U : std::max<uint32_t>(1U, tex->arrayLayers());
                imgBar.subresourceRange    = {tex->aspectMask(), tex->isView() ? tex->baseMipLevel() : 0U, mips,
                                              tex->isView() ? tex->baseArrayLayer() : 0U, layers};
                v.vkCmdPipelineBarrier(cmdBuf_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                       0, 0, nullptr, 0, nullptr, 1, &imgBar);
                tex->markGpuUpdated();
                tex->setFullDirtyRect();
                recordIOSurfaceWrite(tex);
                if (tex->ioStaging()) {
                    encodeBlitTextureToBuffer(tex, tex->ioStaging(), 0);
                    enqueueFlushTexture(tex);
                }
            }
        }
    }

    for (const auto &slot : res.primaryBuffers) {
        if (!slot.buffer) continue;
        VkBufferMemoryBarrier b {};
        b.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        b.srcAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
        b.dstAccessMask       = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.buffer              = slot.buffer->vkBuffer();
        b.offset              = 0;
        b.size                = VK_WHOLE_SIZE;
        v.vkCmdPipelineBarrier(cmdBuf_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, 0, nullptr, 1, &b, 0, nullptr);
    }
    recorded_ = true;
}

bool NvMtlCommandBuffer::beginRenderPass(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                                         const std::shared_ptr<NvMtlTexture> &colorTex,
                                         bool loadExisting,
                                         const float clearRgba[4],
                                         const VkViewport *viewport,
                                         const VkRect2D *scissor,
                                         const NvMtlStageResources *preTransitionRes,
                                         const std::shared_ptr<NvMtlTexture> &depthTex,
                                         const std::shared_ptr<NvMtlTexture> &resolveTex,
                                         float clearDepth,
                                         uint32_t clearStencil) {
    if (!dev_ || !pipe || !colorTex || cmdBuf_ == VK_NULL_HANDLE) return false;
    if (renderPassActive_) return true;

    if (preTransitionRes) {
        for (const auto &tex : preTransitionRes->sampledTextures) {
            if (tex) {
                keepTransientTexture(tex);
                tex->syncFromIOSurfaceIfNeeded(*this);
                transitionImage(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
    }
    keepTransientRenderPipeline(pipe);
    keepTransientTexture(colorTex);
    if (loadExisting) {
        colorTex->syncFromIOSurfaceIfNeeded(*this);
        transitionImage(colorTex, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    } else {
        colorTex->markGpuUpdated();
        colorTex->setFullDirtyRect();
    }
    if (scissor) {
        colorTex->accumulateDirtyRect(static_cast<uint32_t>(std::max(0, scissor->offset.x)),
                                      static_cast<uint32_t>(std::max(0, scissor->offset.y)),
                                      scissor->extent.width,
                                      scissor->extent.height);
    } else if (loadExisting) {
        colorTex->setFullDirtyRect();
    }
    activeColorTex_   = colorTex;
    activeDepthTex_   = depthTex;
    activeResolveTex_ = resolveTex;
    if (depthTex) keepTransientTexture(depthTex);
    if (resolveTex) keepTransientTexture(resolveTex);

    const auto &v = dev_->vk();
    VkRenderPass rp = loadExisting ? pipe->renderPassLoad() : pipe->renderPass();
    if (rp == VK_NULL_HANDLE) return false;
    if (colorTex->vkImageView() == VK_NULL_HANDLE) return false;
    if (pipe->hasDepthStencil() && (!depthTex || depthTex->vkImageView() == VK_NULL_HANDLE)) return false;
    if (pipe->hasResolve() && (!resolveTex || resolveTex->vkImageView() == VK_NULL_HANDLE)) return false;
    VkImageView atts[3] {};
    uint32_t attCount = 0;
    atts[attCount++] = colorTex->vkImageView();
    if (pipe->hasDepthStencil()) {
        atts[attCount++] = depthTex->vkImageView();
    }
    if (pipe->hasResolve()) {
        atts[attCount++] = resolveTex->vkImageView();
    }
    VkFramebufferCreateInfo fbci {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0,
                                  rp, attCount, atts, colorTex->width(), colorTex->height(), 1};
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (v.vkCreateFramebuffer(dev_->vkDevice(), &fbci, nullptr, &fb) != VK_SUCCESS) return false;
    tempFramebuffers_.push_back(fb);

    VkClearValue cvs[3] {};
    if (clearRgba) {
        cvs[0].color.float32[0] = clearRgba[0];
        cvs[0].color.float32[1] = clearRgba[1];
        cvs[0].color.float32[2] = clearRgba[2];
        cvs[0].color.float32[3] = clearRgba[3];
    }
    cvs[1].depthStencil.depth   = clearDepth;
    cvs[1].depthStencil.stencil = clearStencil;

    VkRenderPassBeginInfo rpbi {};
    rpbi.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpbi.renderPass      = rp;
    rpbi.framebuffer     = fb;
    rpbi.renderArea      = {{0, 0}, {colorTex->width(), colorTex->height()}};
    rpbi.clearValueCount = loadExisting ? 0U : (pipe->hasDepthStencil() && depthTex ? 2U : 1U);
    rpbi.pClearValues    = loadExisting ? nullptr : cvs;

    VkViewport defaultVp {0.0f, 0.0f, static_cast<float>(colorTex->width()),
                          static_cast<float>(colorTex->height()), 0.0f, 1.0f};
    VkRect2D defaultSc {{0, 0}, {colorTex->width(), colorTex->height()}};

    const VkViewport *useVp = viewport ? viewport : (hasLastVp_ ? &lastVp_ : &defaultVp);
    const VkRect2D   *useSc = scissor  ? scissor  : (hasLastSc_ ? &lastSc_ : &defaultSc);
    if (viewport) { lastVp_ = *viewport; hasLastVp_ = true; }
    if (scissor)  { lastSc_ = *scissor;  hasLastSc_ = true; }

    v.vkCmdBeginRenderPass(cmdBuf_, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    if (v.vkCmdSetViewport) v.vkCmdSetViewport(cmdBuf_, 0, 1, useVp);
    if (v.vkCmdSetScissor)  v.vkCmdSetScissor(cmdBuf_, 0, 1, useSc);
    colorTex->setCurrentLayout(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    renderPassActive_ = true;
    recorded_         = true;
    return true;
}

void NvMtlCommandBuffer::setViewportDynamic(const VkViewport &vp) {
    lastVp_ = vp;
    hasLastVp_ = true;
    if (dev_ && renderPassActive_ && dev_->vk().vkCmdSetViewport) {
        dev_->vk().vkCmdSetViewport(cmdBuf_, 0, 1, &vp);
    }
}

void NvMtlCommandBuffer::setScissorDynamic(const VkRect2D &sc) {
    lastSc_ = sc;
    hasLastSc_ = true;
    if (activeColorTex_) {
        activeColorTex_->accumulateDirtyRect(static_cast<uint32_t>(std::max(0, sc.offset.x)),
                                             static_cast<uint32_t>(std::max(0, sc.offset.y)),
                                             sc.extent.width, sc.extent.height);
    }
    if (dev_ && renderPassActive_ && dev_->vk().vkCmdSetScissor) {
        dev_->vk().vkCmdSetScissor(cmdBuf_, 0, 1, &sc);
    }
}

void NvMtlCommandBuffer::enqueueFlushTexture(const std::shared_ptr<NvMtlTexture> &tex) {
    if (!tex) return;
    for (const auto &existing : flushTextures_) {
        if (existing == tex) return;
    }
    tex->markPendingFlush();
    flushTextures_.push_back(tex);
}

void NvMtlCommandBuffer::recordIOSurfaceWrite(const std::shared_ptr<NvMtlTexture> &tex) {
    if (!tex || tex->ioSurfaceId() == 0U) return;
    uint64_t key = (static_cast<uint64_t>(tex->ioSurfaceId()) << 32) | static_cast<uint64_t>(tex->ioPlane());
    latestIoWrite_[key] = tex;
}

std::shared_ptr<NvMtlTexture> NvMtlCommandBuffer::findLatestIOSurfaceWrite(uint32_t surfId, uint32_t plane) const {
    if (surfId == 0U) return nullptr;
    uint64_t key = (static_cast<uint64_t>(surfId) << 32) | static_cast<uint64_t>(plane);
    auto it = latestIoWrite_.find(key);
    return (it != latestIoWrite_.end()) ? it->second : nullptr;
}

void NvMtlCommandBuffer::preparePassResources(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                                              const std::shared_ptr<NvMtlTexture> &colorTex,
                                              const NvMtlStageResources &res) {
    if (!dev_ || !renderPassActive_ || !colorTex) return;
    bool needSuspend = false;
    for (const auto &tex : res.sampledTextures) {
        if (tex && (tex->needsIoUpload() || tex->currentLayout() != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)) {
            needSuspend = true;
            break;
        }
    }
    if (!needSuspend) return;
    dev_->vk().vkCmdEndRenderPass(cmdBuf_);
    renderPassActive_ = false;
    colorTex->setCurrentLayout(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    beginRenderPass(pipe, colorTex, true, nullptr, hasLastVp_ ? &lastVp_ : nullptr,
                    hasLastSc_ ? &lastSc_ : nullptr, &res);
}

void NvMtlCommandBuffer::bindVertexBuffersInPass(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                                                 const NvMtlStageResources &res) {
    const auto &v = dev_->vk();
    const auto &vbSlots = pipe->vertexBufferSlots();
    if (vbSlots.empty() || !v.vkCmdBindVertexBuffers) return;
    for (uint32_t slotIdx : vbSlots) {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceSize off = 0;
        if (slotIdx < res.primaryBuffers.size() && res.primaryBuffers[slotIdx].buffer &&
            res.primaryBuffers[slotIdx].offset < res.primaryBuffers[slotIdx].buffer->length()) {
            buf = res.primaryBuffers[slotIdx].buffer->vkBuffer();
            off = res.primaryBuffers[slotIdx].offset;
            keepTransientBuffer(res.primaryBuffers[slotIdx].buffer);
        } else if (auto db = dev_->dummyBuffer()) {
            buf = db->vkBuffer();
            off = 0;
        }
        if (buf != VK_NULL_HANDLE) {
            v.vkCmdBindVertexBuffers(cmdBuf_, slotIdx, 1, &buf, &off);
        }
    }
}

void NvMtlCommandBuffer::drawPrimitivesInPass(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                                              const NvMtlStageResources &res,
                                              uint32_t vertexCount,
                                              uint32_t firstVertex,
                                              uint32_t instanceCount,
                                              uint32_t firstInstance,
                                              const NvMtlDepthStencilStateDesc *dsState,
                                              uint32_t stencilFrontRef,
                                              uint32_t stencilBackRef) {
    if (!dev_ || !pipe || !renderPassActive_) return;
    preparePassResources(pipe, activeColorTex_, res);
    if (!renderPassActive_) return;
    const auto &v = dev_->vk();
    keepTransientRenderPipeline(pipe);
    bindShaderDescriptors(VK_PIPELINE_BIND_POINT_GRAPHICS, &pipe, nullptr, res);
    VkPipeline vkPipe = dsState ? pipe->pipelineForDepthStencil(*dsState, stencilFrontRef, stencilBackRef)
                                : pipe->pipeline();
    v.vkCmdBindPipeline(cmdBuf_, VK_PIPELINE_BIND_POINT_GRAPHICS, vkPipe);
    bindVertexBuffersInPass(pipe, res);
    v.vkCmdDraw(cmdBuf_, vertexCount, instanceCount, firstVertex, firstInstance);
    recorded_ = true;
}

void NvMtlCommandBuffer::drawIndexedPrimitivesInPass(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                                                     const NvMtlStageResources &res,
                                                     const std::shared_ptr<NvMtlBuffer> &indexBuffer,
                                                     size_t indexOffset,
                                                     VkIndexType indexType,
                                                     uint32_t indexCount,
                                                     int32_t baseVertex,
                                                     uint32_t instanceCount,
                                                     uint32_t firstInstance,
                                                     const NvMtlDepthStencilStateDesc *dsState,
                                                     uint32_t stencilFrontRef,
                                                     uint32_t stencilBackRef) {
    if (!dev_ || !pipe || !indexBuffer || !renderPassActive_) return;
    preparePassResources(pipe, activeColorTex_, res);
    if (!renderPassActive_) return;
    const auto &v = dev_->vk();
    keepTransientRenderPipeline(pipe);
    keepTransientBuffer(indexBuffer);
    bindShaderDescriptors(VK_PIPELINE_BIND_POINT_GRAPHICS, &pipe, nullptr, res);
    VkPipeline vkPipe = dsState ? pipe->pipelineForDepthStencil(*dsState, stencilFrontRef, stencilBackRef)
                                : pipe->pipeline();
    v.vkCmdBindPipeline(cmdBuf_, VK_PIPELINE_BIND_POINT_GRAPHICS, vkPipe);
    bindVertexBuffersInPass(pipe, res);
    v.vkCmdBindIndexBuffer(cmdBuf_, indexBuffer->vkBuffer(), indexOffset, indexType);
    v.vkCmdDrawIndexed(cmdBuf_, indexCount, instanceCount, 0, baseVertex, firstInstance);
    recorded_ = true;
}

void NvMtlCommandBuffer::endActiveRenderPass(const std::shared_ptr<NvMtlTexture> &colorTex) {
    if (!dev_ || !renderPassActive_) return;
    dev_->vk().vkCmdEndRenderPass(cmdBuf_);
    renderPassActive_ = false;
    auto resTex = activeResolveTex_;
    activeColorTex_.reset();
    activeDepthTex_.reset();
    activeResolveTex_.reset();
    hasLastVp_ = false;
    hasLastSc_ = false;
    auto flushOutTex = resTex ? resTex : colorTex;
    if (flushOutTex) {
        flushOutTex->setCurrentLayout(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        flushOutTex->markGpuUpdated();
        recordIOSurfaceWrite(flushOutTex);
        if (flushOutTex->ioStaging()) {
            uint32_t rx = 0, ry = 0, rw = flushOutTex->width(), rh = flushOutTex->height();
            if (colorTex) colorTex->getDirtyRectOrFull(rx, ry, rw, rh);
            if (flushOutTex != colorTex) flushOutTex->accumulateDirtyRect(rx, ry, rw, rh);
            uint32_t bpp = vkFormatBytesPerPixel(flushOutTex->vkFormat());
            uint32_t rowBytes = flushOutTex->ioRowBytes() ? flushOutTex->ioRowBytes() : (flushOutTex->width() * bpp);
            size_t dstOff = (flushOutTex->isIoZeroCopy() || flushOutTex->ioRowBytes())
                                ? (static_cast<size_t>(ry) * rowBytes + static_cast<size_t>(rx) * bpp)
                                : 0U;
            encodeBlitTextureToBuffer(flushOutTex, flushOutTex->ioStaging(), dstOff, rx, ry, rw, rh);
            enqueueFlushTexture(flushOutTex);
        }
    }
}

bool NvMtlCommandBuffer::encodeRenderPassAndDraw(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                                                  const std::shared_ptr<NvMtlTexture> &colorTex,
                                                  const float clearRgba[4],
                                                  uint32_t vertexCount,
                                                  const VkViewport *viewport,
                                                  const VkRect2D *scissor) {
    if (!beginRenderPass(pipe, colorTex, false, clearRgba, viewport, scissor, nullptr)) return false;
    NvMtlStageResources emptyRes;
    drawPrimitivesInPass(pipe, emptyRes, vertexCount, 0, 1, 0);
    endActiveRenderPass(colorTex);
    return true;
}

void NvMtlCommandBuffer::encodeBlitCopyBuffer(const std::shared_ptr<NvMtlBuffer> &src,
                                               size_t srcOff,
                                               const std::shared_ptr<NvMtlBuffer> &dst,
                                               size_t dstOff,
                                               size_t size) {
    if (!dev_ || !src || !dst || cmdBuf_ == VK_NULL_HANDLE) return;
    const auto &v = dev_->vk();
    VkBufferCopy region {srcOff, dstOff, size};
    v.vkCmdCopyBuffer(cmdBuf_, src->vkBuffer(), dst->vkBuffer(), 1, &region);

    VkBufferMemoryBarrier b {};
    b.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    b.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask       = VK_ACCESS_HOST_READ_BIT;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.buffer              = dst->vkBuffer();
    b.offset              = dstOff;
    b.size                = size;
    v.vkCmdPipelineBarrier(cmdBuf_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 0, nullptr, 1, &b, 0, nullptr);
    recorded_ = true;
}

void NvMtlCommandBuffer::encodeBlitTextureToBuffer(const std::shared_ptr<NvMtlTexture> &srcTex,
                                                    const std::shared_ptr<NvMtlBuffer> &dstBuf,
                                                    size_t dstOffset,
                                                    uint32_t srcX,
                                                    uint32_t srcY,
                                                    uint32_t width,
                                                    uint32_t height,
                                                    uint32_t mipLevel,
                                                    uint32_t arrayLayer,
                                                    uint32_t dstRowLengthPixels) {
    if (!dev_ || !srcTex || !dstBuf || cmdBuf_ == VK_NULL_HANDLE) return;
    if (dstBuf != srcTex->ioStaging()) {
        srcTex->syncFromIOSurfaceIfNeeded(*this);
    }
    keepTransientTexture(srcTex);
    keepTransientBuffer(dstBuf);
    transitionImage(srcTex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const auto &v = dev_->vk();
    uint32_t effMip = std::min(srcTex->baseMipLevel() + mipLevel,
                               srcTex->baseMipLevel() + std::max<uint32_t>(1U, srcTex->mipLevels()) - 1U);
    uint32_t effLayer = std::min(srcTex->baseArrayLayer() + arrayLayer,
                                 srcTex->baseArrayLayer() + std::max<uint32_t>(1U, srcTex->arrayLayers()) - 1U);
    uint32_t mipW = std::max<uint32_t>(1U, srcTex->width() >> mipLevel);
    uint32_t mipH = std::max<uint32_t>(1U, srcTex->height() >> mipLevel);
    uint32_t w = width ? width : mipW;
    uint32_t h = height ? height : mipH;
    uint32_t rowPixels = (dstRowLengthPixels > 0U) ? dstRowLengthPixels : mipW;
    if (dstBuf == srcTex->ioStaging() && srcTex->ioRowBytes() > 0U && mipLevel == 0U) {
        uint32_t bpp = vkFormatBytesPerPixel(srcTex->vkFormat());
        if (bpp > 0U && (srcTex->ioRowBytes() % bpp) == 0U) {
            rowPixels = srcTex->ioRowBytes() / bpp;
        }
    }
    VkBufferImageCopy reg {};
    reg.bufferOffset     = dstOffset;
    reg.bufferRowLength  = rowPixels;
    reg.imageSubresource = {srcTex->aspectMask(), effMip, effLayer, 1};
    reg.imageOffset      = {static_cast<int32_t>(srcX), static_cast<int32_t>(srcY), 0};
    reg.imageExtent      = {w, h, 1};
    v.vkCmdCopyImageToBuffer(cmdBuf_, srcTex->vkImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             dstBuf->vkBuffer(), 1, &reg);

    VkBufferMemoryBarrier b {};
    b.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
    b.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask       = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.buffer              = dstBuf->vkBuffer();
    b.offset              = dstOffset;
    b.size                = VK_WHOLE_SIZE;
    v.vkCmdPipelineBarrier(cmdBuf_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_HOST_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, nullptr, 1, &b, 0, nullptr);
    recorded_ = true;
}

void NvMtlCommandBuffer::encodeBlitBufferToTexture(const std::shared_ptr<NvMtlBuffer> &srcBuf,
                                                    size_t srcOffset,
                                                    uint32_t srcRowLengthPixels,
                                                    const std::shared_ptr<NvMtlTexture> &dstTex,
                                                    uint32_t dstX,
                                                    uint32_t dstY,
                                                    uint32_t width,
                                                    uint32_t height,
                                                    uint32_t mipLevel,
                                                    uint32_t arrayLayer) {
    if (!dev_ || !srcBuf || !dstTex || cmdBuf_ == VK_NULL_HANDLE) return;
    uint32_t effMip = std::min(dstTex->baseMipLevel() + mipLevel,
                               dstTex->baseMipLevel() + std::max<uint32_t>(1U, dstTex->mipLevels()) - 1U);
    uint32_t effLayer = std::min(dstTex->baseArrayLayer() + arrayLayer,
                                 dstTex->baseArrayLayer() + std::max<uint32_t>(1U, dstTex->arrayLayers()) - 1U);
    uint32_t mipW = std::max<uint32_t>(1U, dstTex->width() >> mipLevel);
    uint32_t mipH = std::max<uint32_t>(1U, dstTex->height() >> mipLevel);
    uint32_t w = width ? width : mipW;
    uint32_t h = height ? height : mipH;
    if (mipLevel == 0U && arrayLayer == 0U && dstTex->ioStaging() &&
        (dstX != 0U || dstY != 0U || w < dstTex->width() || h < dstTex->height())) {
        dstTex->syncFromIOSurfaceIfNeeded(*this);
    }
    keepTransientBuffer(srcBuf);
    keepTransientTexture(dstTex);
    transitionImage(dstTex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy reg {};
    reg.bufferOffset      = srcOffset;
    reg.bufferRowLength   = srcRowLengthPixels;
    reg.imageSubresource  = {dstTex->aspectMask(), effMip, effLayer, 1};
    reg.imageOffset       = {static_cast<int32_t>(dstX), static_cast<int32_t>(dstY), 0};
    reg.imageExtent       = {w, h, 1};
    dev_->vk().vkCmdCopyBufferToImage(cmdBuf_, srcBuf->vkBuffer(), dstTex->vkImage(),
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    transitionImage(dstTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    dstTex->markGpuUpdated();
    if (mipLevel == 0U && arrayLayer == 0U) {
        recordIOSurfaceWrite(dstTex);
    }
    if (mipLevel == 0U && arrayLayer == 0U && dstTex->ioStaging()) {
        dstTex->accumulateDirtyRect(dstX, dstY, w, h);
        uint32_t bpp = vkFormatBytesPerPixel(dstTex->vkFormat());
        uint32_t rb = dstTex->ioRowBytes() ? dstTex->ioRowBytes() : (dstTex->width() * bpp);
        size_t dstOff = static_cast<size_t>(dstY) * rb + static_cast<size_t>(dstX) * bpp;
        encodeBlitTextureToBuffer(dstTex, dstTex->ioStaging(), dstOff, dstX, dstY, w, h, 0, 0);
        enqueueFlushTexture(dstTex);
    }
    recorded_ = true;
}

void NvMtlCommandBuffer::encodeBlitTextureToTexture(const std::shared_ptr<NvMtlTexture> &srcTex,
                                                     uint32_t srcX,
                                                     uint32_t srcY,
                                                     const std::shared_ptr<NvMtlTexture> &dstTex,
                                                     uint32_t dstX,
                                                     uint32_t dstY,
                                                     uint32_t width,
                                                     uint32_t height,
                                                     uint32_t srcMipLevel,
                                                     uint32_t srcArrayLayer,
                                                     uint32_t dstMipLevel,
                                                     uint32_t dstArrayLayer) {
    if (!dev_ || !srcTex || !dstTex || cmdBuf_ == VK_NULL_HANDLE) return;
    uint32_t sEffMip = std::min(srcTex->baseMipLevel() + srcMipLevel,
                                srcTex->baseMipLevel() + std::max<uint32_t>(1U, srcTex->mipLevels()) - 1U);
    uint32_t sEffLayer = std::min(srcTex->baseArrayLayer() + srcArrayLayer,
                                  srcTex->baseArrayLayer() + std::max<uint32_t>(1U, srcTex->arrayLayers()) - 1U);
    uint32_t dEffMip = std::min(dstTex->baseMipLevel() + dstMipLevel,
                                dstTex->baseMipLevel() + std::max<uint32_t>(1U, dstTex->mipLevels()) - 1U);
    uint32_t dEffLayer = std::min(dstTex->baseArrayLayer() + dstArrayLayer,
                                  dstTex->baseArrayLayer() + std::max<uint32_t>(1U, dstTex->arrayLayers()) - 1U);
    uint32_t srcMipW = std::max<uint32_t>(1U, srcTex->width() >> srcMipLevel);
    uint32_t srcMipH = std::max<uint32_t>(1U, srcTex->height() >> srcMipLevel);
    uint32_t w = width ? width : srcMipW;
    uint32_t h = height ? height : srcMipH;
    srcTex->syncFromIOSurfaceIfNeeded(*this);
    if (dstMipLevel == 0U && dstArrayLayer == 0U && dstTex->ioStaging() &&
        (dstX != 0U || dstY != 0U || w < dstTex->width() || h < dstTex->height())) {
        dstTex->syncFromIOSurfaceIfNeeded(*this);
    }
    keepTransientTexture(srcTex);
    keepTransientTexture(dstTex);
    transitionImage(srcTex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transitionImage(dstTex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy reg {};
    reg.srcSubresource = {srcTex->aspectMask(), sEffMip, sEffLayer, 1};
    reg.srcOffset      = {static_cast<int32_t>(srcX), static_cast<int32_t>(srcY), 0};
    reg.dstSubresource = {dstTex->aspectMask(), dEffMip, dEffLayer, 1};
    reg.dstOffset      = {static_cast<int32_t>(dstX), static_cast<int32_t>(dstY), 0};
    reg.extent         = {w, h, 1};
    dev_->vk().vkCmdCopyImage(cmdBuf_, srcTex->vkImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              dstTex->vkImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    transitionImage(dstTex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    dstTex->markGpuUpdated();
    if (dstMipLevel == 0U && dstArrayLayer == 0U) {
        recordIOSurfaceWrite(dstTex);
    }
    if (dstMipLevel == 0U && dstArrayLayer == 0U && dstTex->ioStaging()) {
        dstTex->accumulateDirtyRect(dstX, dstY, w, h);
        uint32_t bpp = vkFormatBytesPerPixel(dstTex->vkFormat());
        uint32_t rb = dstTex->ioRowBytes() ? dstTex->ioRowBytes() : (dstTex->width() * bpp);
        size_t dstOff = static_cast<size_t>(dstY) * rb + static_cast<size_t>(dstX) * bpp;
        encodeBlitTextureToBuffer(dstTex, dstTex->ioStaging(), dstOff, dstX, dstY, w, h, 0, 0);
        enqueueFlushTexture(dstTex);
    }
    recorded_ = true;
}

void NvMtlCommandBuffer::encodeGenerateMipmaps(const std::shared_ptr<NvMtlTexture> &tex) {
    if (!dev_ || !tex || cmdBuf_ == VK_NULL_HANDLE || tex->vkImage() == VK_NULL_HANDLE) return;
    const auto &v = dev_->vk();
    if (!v.vkCmdBlitImage || tex->isDepthStencil()) return;
    uint32_t levels = tex->mipLevels();
    uint32_t layers = std::max<uint32_t>(1U, tex->arrayLayers());
    uint32_t baseMip = tex->baseMipLevel();
    uint32_t baseLayer = tex->baseArrayLayer();
    if (levels <= 1U) return;

    keepTransientTexture(tex);
    transitionImage(tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    int32_t mipW = static_cast<int32_t>(std::max<uint32_t>(1U, tex->width()));
    int32_t mipH = static_cast<int32_t>(std::max<uint32_t>(1U, tex->height()));

    for (uint32_t i = 1U; i < levels; ++i) {
        VkImageMemoryBarrier toSrc {};
        toSrc.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSrc.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
        toSrc.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        toSrc.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toSrc.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrc.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.image               = tex->vkImage();
        toSrc.subresourceRange    = {tex->aspectMask(), baseMip + i - 1U, 1U, baseLayer, layers};
        v.vkCmdPipelineBarrier(cmdBuf_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, 0, nullptr, 0, nullptr, 1, &toSrc);

        int32_t nextW = (mipW > 1) ? (mipW / 2) : 1;
        int32_t nextH = (mipH > 1) ? (mipH / 2) : 1;

        VkImageBlit blit {};
        blit.srcSubresource = {tex->aspectMask(), baseMip + i - 1U, baseLayer, layers};
        blit.srcOffsets[0]  = {0, 0, 0};
        blit.srcOffsets[1]  = {mipW, mipH, 1};
        blit.dstSubresource = {tex->aspectMask(), baseMip + i, baseLayer, layers};
        blit.dstOffsets[0]  = {0, 0, 0};
        blit.dstOffsets[1]  = {nextW, nextH, 1};
        v.vkCmdBlitImage(cmdBuf_,
                         tex->vkImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         tex->vkImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         1, &blit, VK_FILTER_LINEAR);

        VkImageMemoryBarrier toShader {};
        toShader.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toShader.srcAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        toShader.dstAccessMask       = VK_ACCESS_SHADER_READ_BIT;
        toShader.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toShader.newLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toShader.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toShader.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toShader.image               = tex->vkImage();
        toShader.subresourceRange    = {tex->aspectMask(), baseMip + i - 1U, 1U, baseLayer, layers};
        v.vkCmdPipelineBarrier(cmdBuf_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                   VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                               0, 0, nullptr, 0, nullptr, 1, &toShader);

        mipW = nextW;
        mipH = nextH;
    }

    VkImageMemoryBarrier lastBar {};
    lastBar.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    lastBar.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
    lastBar.dstAccessMask       = VK_ACCESS_SHADER_READ_BIT;
    lastBar.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    lastBar.newLayout           = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    lastBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    lastBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    lastBar.image               = tex->vkImage();
    lastBar.subresourceRange    = {tex->aspectMask(), baseMip + levels - 1U, 1U, baseLayer, layers};
    v.vkCmdPipelineBarrier(cmdBuf_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                               VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                           0, 0, nullptr, 0, nullptr, 1, &lastBar);
    tex->setCurrentLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    recorded_ = true;
}

bool NvMtlCommandBuffer::submitAsync() {
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (submitted_) return submitOk_;
    if (!dev_ || cmdBuf_ == VK_NULL_HANDLE) return false;
    submitted_ = true;
    if (!recorded_) {
        submitOk_  = true;
        completed_ = true;
        return true;
    }
    const auto &v = dev_->vk();
    VkDevice d = dev_->vkDevice();
    if (v.vkEndCommandBuffer(cmdBuf_) != VK_SUCCESS) {
        os_log(OS_LOG_DEFAULT, "NVPascalMTL: vkEndCommandBuffer failed");
        submitOk_  = false;
        completed_ = true;
        return false;
    }
    VkFenceCreateInfo fci {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    VkResult fenceRes = v.vkCreateFence(d, &fci, nullptr, &submitFence_);
    if (fenceRes != VK_SUCCESS) {
        os_log(OS_LOG_DEFAULT, "NVPascalMTL: vkCreateFence failed res=%d", (int)fenceRes);
        submitFence_ = VK_NULL_HANDLE;
        submitOk_    = false;
        completed_   = true;
        return false;
    }
    VkSubmitInfo si {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmdBuf_, 0, nullptr};
    VkResult res = VK_ERROR_DEVICE_LOST;
    {
        std::lock_guard<std::mutex> qlk(dev_->queueSubmitMutex());
        res = v.vkQueueSubmit(dev_->vkQueue(), 1, &si, submitFence_);
    }
    if (res != VK_SUCCESS) {
        os_log(OS_LOG_DEFAULT, "NVPascalMTL: vkQueueSubmit failed res=%d", (int)res);
        v.vkDestroyFence(d, submitFence_, nullptr);
        submitFence_ = VK_NULL_HANDLE;
        submitOk_    = false;
        completed_   = true;
        return false;
    }
    submitOk_ = true;
    return true;
}

bool NvMtlCommandBuffer::waitUntilCompleted(uint64_t timeoutNs) {
    std::lock_guard<std::mutex> lk(stateMutex_);
    if (completed_) return submitOk_;
    if (!submitted_) {
        if (!recorded_) {
            submitted_ = true;
            completed_ = true;
            submitOk_  = true;
            return true;
        }
        return false;
    }
    if (!dev_ || submitFence_ == VK_NULL_HANDLE) {
        completed_ = true;
        return submitOk_;
    }
    const auto &v = dev_->vk();
    VkDevice d = dev_->vkDevice();
    VkResult res = v.vkWaitForFences(d, 1, &submitFence_, VK_TRUE, timeoutNs);
    if (res != VK_SUCCESS) {
        os_log(OS_LOG_DEFAULT, "NVPascalMTL: vkWaitForFences failed res=%d timeoutNs=%llu",
               (int)res, (unsigned long long)timeoutNs);
    }
    v.vkDestroyFence(d, submitFence_, nullptr);
    submitFence_ = VK_NULL_HANDLE;
    completed_   = true;
    submitOk_    = (res == VK_SUCCESS);
    if (submitOk_) {
        for (const auto &tex : flushTextures_) {
            if (tex) tex->flushIOSurface();
        }
    } else {
        for (const auto &tex : flushTextures_) {
            if (tex) tex->cancelPendingFlush();
        }
    }
    flushTextures_.clear();
    return submitOk_;
}

bool NvMtlCommandBuffer::commitAndWait(uint64_t timeoutNs) {
    if (!submitAsync()) return false;
    return waitUntilCompleted(timeoutNs);
}

std::shared_ptr<NvMtlCommandBuffer> NvMtlCommandQueue::createCommandBuffer() {
    if (!dev_) return nullptr;
    const auto &v = dev_->vk();
    VkDevice d = dev_->vkDevice();

    auto cb = std::make_shared<NvMtlCommandBuffer>();
    cb->dev_ = dev_;

    VkCommandPoolCreateInfo pci {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, dev_->queueFamilyIndex()};
    if (v.vkCreateCommandPool(d, &pci, nullptr, &cb->cmdPool_) != VK_SUCCESS) return nullptr;

    VkCommandBufferAllocateInfo ai {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
                                    cb->cmdPool_, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    if (v.vkAllocateCommandBuffers(d, &ai, &cb->cmdBuf_) != VK_SUCCESS) return nullptr;

    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                 VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    if (v.vkBeginCommandBuffer(cb->cmdBuf_, &bi) != VK_SUCCESS) return nullptr;
    return cb;
}

void NvMtlDevice::loadPipelineCache() {
    if (!api_.vkCreatePipelineCache || device_ == VK_NULL_HANDLE) return;
    std::string dir;
    if (const char *home = getenv("HOME");
        home && home[0] != '\0' &&
        std::strcmp(home, "/var/empty") != 0 &&
        std::strncmp(home, "/var/empty/", 11) != 0) {
        dir = std::string(home) + "/Library/Caches/NVMTLDriver";
    } else if (const char *tmp = getenv("TMPDIR"); tmp && tmp[0] != '\0') {
        dir = std::string(tmp) + "/NVMTLDriver";
    }
    std::vector<uint8_t> initData;
    if (!dir.empty()) {
        pipelineCachePath_ = dir + "/pipeline_cache.bin";
        std::ifstream ifs(pipelineCachePath_, std::ios::binary | std::ios::ate);
        if (ifs.good()) {
            std::streamsize sz = ifs.tellg();
            constexpr std::streamsize kMaxCacheBytes = 64 * 1024 * 1024;
            if (sz > 0 && sz <= kMaxCacheBytes) {
                initData.resize(static_cast<size_t>(sz));
                ifs.seekg(0, std::ios::beg);
                if (!ifs.read(reinterpret_cast<char *>(initData.data()), sz)) {
                    initData.clear();
                }
            }
        }
    }
    VkPipelineCacheCreateInfo pcci {};
    pcci.sType           = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    pcci.initialDataSize = initData.size();
    pcci.pInitialData    = initData.empty() ? nullptr : initData.data();
    if (api_.vkCreatePipelineCache(device_, &pcci, nullptr, &pipelineCache_) != VK_SUCCESS && !initData.empty()) {
        pcci.initialDataSize = 0;
        pcci.pInitialData    = nullptr;
        (void)api_.vkCreatePipelineCache(device_, &pcci, nullptr, &pipelineCache_);
    }
}

void NvMtlDevice::savePipelineCache() {
    static std::mutex sCacheWriteMu;
    std::lock_guard<std::mutex> cacheLk(sCacheWriteMu);
    if (!api_.vkGetPipelineCacheData || device_ == VK_NULL_HANDLE ||
        pipelineCache_ == VK_NULL_HANDLE || pipelineCachePath_.empty()) {
        return;
    }
    size_t sz = 0;
    if (api_.vkGetPipelineCacheData(device_, pipelineCache_, &sz, nullptr) != VK_SUCCESS || sz == 0) {
        return;
    }
    constexpr size_t kMaxCacheBytes = 64ULL * 1024ULL * 1024ULL;
    if (sz > kMaxCacheBytes) return;
    std::vector<uint8_t> data(sz);
    if (api_.vkGetPipelineCacheData(device_, pipelineCache_, &sz, data.data()) != VK_SUCCESS || sz == 0) {
        return;
    }
    // Best-effort mkdir -p for parent directory; ignore sandbox EPERM/EACCES.
    std::string dir = pipelineCachePath_;
    size_t slash = dir.rfind('/');
    if (slash != std::string::npos) {
        dir = dir.substr(0, slash);
        std::string cur;
        for (size_t i = 0; i < dir.size(); ++i) {
            cur.push_back(dir[i]);
            if (dir[i] == '/' && cur.size() > 1) {
                (void)mkdir(cur.c_str(), 0755);
            }
        }
        (void)mkdir(dir.c_str(), 0755);
    }
    uint64_t tid = 0;
    pthread_threadid_np(nullptr, &tid);
    std::string tmpPath = pipelineCachePath_ + ".tmp." + std::to_string(getpid()) + "." + std::to_string(tid);
    {
        std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
        if (!ofs.good()) return;
        ofs.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(sz));
        if (!ofs.good()) {
            unlink(tmpPath.c_str());
            return;
        }
    }
    if (rename(tmpPath.c_str(), pipelineCachePath_.c_str()) != 0) {
        unlink(tmpPath.c_str());
        return;
    }
    nvCleanupStaleTmpFiles(dir);
}

struct LazyCacheSaveCtx {
    std::weak_ptr<NvMtlDevice> dev;
};

void NvMtlDevice::notePipelineCreated() {
    uint32_t count = newPipelinesSinceSave_.fetch_add(1U, std::memory_order_relaxed) + 1U;
    if (count < 8U) return;
    if (cacheSaveScheduled_.exchange(true, std::memory_order_acq_rel)) return;
    newPipelinesSinceSave_.store(0U, std::memory_order_relaxed);
    auto *ctx = new LazyCacheSaveCtx{shared_from_this()};
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ctx, [](void *p) {
        std::unique_ptr<LazyCacheSaveCtx> c(static_cast<LazyCacheSaveCtx *>(p));
        auto dev = c->dev.lock();
        if (!dev) return;
        dev->cacheSaveScheduled_.store(false, std::memory_order_release);
        dev->savePipelineCache();
    });
}

NvMtlDevice::~NvMtlDevice() {
    {
        std::lock_guard<std::mutex> dlk(dummyMutex_);
        dummyBuf_.reset();
        dummySampledTex_.reset();
        dummyStorageTex_.reset();
        dummySmp_.reset();
    }
    {
        std::lock_guard<std::mutex> lk(slabMutex_);
        for (const auto &s : slabs_) {
            if (s && s->memory != VK_NULL_HANDLE) {
                if (s->mapped && api_.vkUnmapMemory) api_.vkUnmapMemory(device_, s->memory);
                if (api_.vkFreeMemory) api_.vkFreeMemory(device_, s->memory, nullptr);
            }
        }
        slabs_.clear();
    }
    if (pipelineCache_ != VK_NULL_HANDLE) {
        savePipelineCache();
        if (api_.vkDestroyPipelineCache) {
            api_.vkDestroyPipelineCache(device_, pipelineCache_, nullptr);
        }
        pipelineCache_ = VK_NULL_HANDLE;
    }
    if (device_ != VK_NULL_HANDLE && api_.vkDestroyDevice) api_.vkDestroyDevice(device_, nullptr);
    if (instance_ != VK_NULL_HANDLE && api_.vkDestroyInstance) api_.vkDestroyInstance(instance_, nullptr);
    if (api_.handle) dlclose(api_.handle);
}

std::shared_ptr<NvMtlDevice> NvMtlDevice::createDefault(const char *vulkanLibOverride,
                                                        std::string *errOut) {
    std::string bundleDir;
    Dl_info dl {};
    if (dladdr(reinterpret_cast<const void *>(&NvMtlDevice::createDefault), &dl) != 0 && dl.dli_fname) {
        std::string fullPath(dl.dli_fname);
        size_t slash = fullPath.rfind('/');
        if (slash != std::string::npos) {
            bundleDir = fullPath.substr(0, slash);
        }
    }
    if (!bundleDir.empty()) {
        std::string icdPath = bundleDir + "/../Resources/nouveau_icd.x86_64.json";
        if (access(icdPath.c_str(), R_OK) != 0) {
            icdPath = bundleDir + "/nouveau_icd.x86_64.json";
        }
        if (access(icdPath.c_str(), R_OK) == 0) {
            if (!getenv("VK_DRIVER_FILES")) {
                setenv("VK_DRIVER_FILES", icdPath.c_str(), 0);
            }
            if (!getenv("VK_ICD_FILENAMES")) {
                setenv("VK_ICD_FILENAMES", icdPath.c_str(), 0);
            }
        }
        std::string drmPath = bundleDir + "/libdrm.2.dylib";
        dlopen(drmPath.c_str(), RTLD_NOW | RTLD_GLOBAL);
    }

    auto tryOpen = [&](bool directIcd, std::string *attemptErr) -> std::shared_ptr<NvMtlDevice> {
        void *h = nullptr;
        if (directIcd) {
            if (bundleDir.empty()) {
                if (attemptErr) *attemptErr = "Bundle dir unavailable for direct ICD";
                return nullptr;
            }
            std::string icdLib = bundleDir + "/libvulkan_nouveau.dylib";
            h = dlopen(icdLib.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!h) {
                const char *de = dlerror();
                if (attemptErr) *attemptErr = std::string("Unable to dlopen libvulkan_nouveau.dylib: ") + (de ? de : "unknown");
                return nullptr;
            }
        } else {
            std::string localVk = bundleDir.empty() ? std::string() : (bundleDir + "/libvulkan.1.dylib");
            const char *candidates[] = {
                vulkanLibOverride,
                localVk.empty() ? nullptr : localVk.c_str(),
                "@loader_path/libvulkan.1.dylib",
                "@executable_path/../lib/libvulkan.1.dylib",
                "libvulkan.1.dylib",
            };
            for (const char *c : candidates) {
                if (!c) continue;
                h = dlopen(c, RTLD_NOW | RTLD_LOCAL);
                if (h) break;
            }
            if (!h) {
                if (attemptErr) *attemptErr = "Unable to dlopen libvulkan.1.dylib";
                return nullptr;
            }
        }

        auto dev = std::make_shared<NvMtlDevice>();
        dev->api_.handle = h;
        if (directIcd) {
            dev->api_.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                dlsym(h, "vk_icdGetInstanceProcAddr"));
            if (!dev->api_.vkGetInstanceProcAddr) {
                if (attemptErr) *attemptErr = "Missing vk_icdGetInstanceProcAddr in libvulkan_nouveau.dylib";
                return nullptr;
            }
            dev->api_.vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
                dev->api_.vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
            if (!dev->api_.vkCreateInstance) {
                if (attemptErr) *attemptErr = "Missing vkCreateInstance from vk_icdGetInstanceProcAddr";
                return nullptr;
            }
        } else {
            dev->api_.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                dlsym(h, "vkGetInstanceProcAddr"));
            dev->api_.vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
                dlsym(h, "vkCreateInstance"));
            if (!dev->api_.vkGetInstanceProcAddr || !dev->api_.vkCreateInstance) {
                if (attemptErr) *attemptErr = "Missing Vulkan loader symbols";
                return nullptr;
            }
        }

        VkApplicationInfo app {VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "NVMTLDriver", 1, "NVPascalMTL", 1, VK_API_VERSION_1_3};
        VkInstanceCreateInfo ici {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
        if (dev->api_.vkCreateInstance(&ici, nullptr, &dev->instance_) != VK_SUCCESS) {
            if (attemptErr) *attemptErr = directIcd ? "direct vkCreateInstance failed" : "vkCreateInstance failed";
            return nullptr;
        }

        std::string *errOut = attemptErr;
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyInstance);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkEnumeratePhysicalDevices);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkGetPhysicalDeviceProperties);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkGetPhysicalDeviceMemoryProperties);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkGetPhysicalDeviceQueueFamilyProperties);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateDevice);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyDevice);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkGetDeviceQueue);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateBuffer);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyBuffer);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkGetBufferMemoryRequirements);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateImage);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyImage);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkGetImageMemoryRequirements);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateImageView);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyImageView);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateSampler);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroySampler);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkAllocateMemory);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkFreeMemory);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkBindBufferMemory);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkBindImageMemory);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkMapMemory);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkUnmapMemory);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateShaderModule);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyShaderModule);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateDescriptorSetLayout);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyDescriptorSetLayout);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreatePipelineLayout);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyPipelineLayout);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateRenderPass);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyRenderPass);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateFramebuffer);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyFramebuffer);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateComputePipelines);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateGraphicsPipelines);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyPipeline);
        dev->api_.vkCreatePipelineCache = reinterpret_cast<PFN_vkCreatePipelineCache>(
            dev->api_.vkGetInstanceProcAddr(dev->instance_, "vkCreatePipelineCache"));
        dev->api_.vkDestroyPipelineCache = reinterpret_cast<PFN_vkDestroyPipelineCache>(
            dev->api_.vkGetInstanceProcAddr(dev->instance_, "vkDestroyPipelineCache"));
        dev->api_.vkGetPipelineCacheData = reinterpret_cast<PFN_vkGetPipelineCacheData>(
            dev->api_.vkGetInstanceProcAddr(dev->instance_, "vkGetPipelineCacheData"));
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateDescriptorPool);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyDescriptorPool);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkAllocateDescriptorSets);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkUpdateDescriptorSets);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateCommandPool);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyCommandPool);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkAllocateCommandBuffers);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkBeginCommandBuffer);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkEndCommandBuffer);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdBeginRenderPass);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdEndRenderPass);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdBindPipeline);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdBindDescriptorSets);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdBindVertexBuffers);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdBindIndexBuffer);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdDispatch);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdDraw);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdDrawIndexed);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdSetViewport);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdSetScissor);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdCopyBuffer);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdCopyBufferToImage);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdCopyImage);
        dev->api_.vkCmdBlitImage = reinterpret_cast<PFN_vkCmdBlitImage>(
            dev->api_.vkGetInstanceProcAddr(dev->instance_, "vkCmdBlitImage"));
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdCopyImageToBuffer);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCmdPipelineBarrier);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkCreateFence);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkDestroyFence);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkQueueSubmit);
        NVMTL_LOAD_INST(dev->api_, dev->instance_, vkWaitForFences);

        uint32_t physCount = 0;
        if (dev->api_.vkEnumeratePhysicalDevices(dev->instance_, &physCount, nullptr) != VK_SUCCESS || physCount == 0) {
            if (attemptErr) *attemptErr = directIcd ? "direct: No Vulkan physical devices" : "No Vulkan physical devices";
            return nullptr;
        }
        return dev;
    };

    const bool preferDirect = (!vulkanLibOverride && getenv("NVMTL_DIRECT_ICD") != nullptr);
    std::shared_ptr<NvMtlDevice> dev;
    if (preferDirect) {
        dev = tryOpen(true, errOut);
        if (!dev) return nullptr;
    } else {
        std::string loaderErr;
        dev = tryOpen(false, &loaderErr);
        if (!dev && !vulkanLibOverride) {
            std::string directErr;
            dev = tryOpen(true, &directErr);
            if (!dev && errOut) {
                *errOut = loaderErr + " | fallback: " + directErr;
            }
        } else if (!dev && errOut) {
            *errOut = loaderErr;
        }
        if (!dev) return nullptr;
    }

    uint32_t physCount = 0;
    dev->api_.vkEnumeratePhysicalDevices(dev->instance_, &physCount, nullptr);
    std::vector<VkPhysicalDevice> phys(physCount);
    dev->api_.vkEnumeratePhysicalDevices(dev->instance_, &physCount, phys.data());
    dev->phys_ = phys[0];

    VkPhysicalDeviceProperties props {};
    dev->api_.vkGetPhysicalDeviceProperties(dev->phys_, &props);
    dev->devName_  = props.deviceName;
    dev->vendorId_ = props.vendorID;
    dev->deviceId_ = props.deviceID;
    dev->api_.vkGetPhysicalDeviceMemoryProperties(dev->phys_, &dev->memProps_);

    uint32_t qfCount = 0;
    dev->api_.vkGetPhysicalDeviceQueueFamilyProperties(dev->phys_, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qfCount);
    dev->api_.vkGetPhysicalDeviceQueueFamilyProperties(dev->phys_, &qfCount, qfs.data());
    dev->qfIdx_ = UINT32_MAX;
    for (uint32_t i = 0; i < qfCount; ++i) {
        if ((qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            dev->qfIdx_ = i;
            break;
        }
    }
    if (dev->qfIdx_ == UINT32_MAX) {
        if (errOut) *errOut = "No graphics+compute queue family";
        return nullptr;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, dev->qfIdx_, 1, &prio};

    std::vector<const char *> enabledExts;
    auto pfnEnumExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        dev->api_.vkGetInstanceProcAddr(dev->instance_, "vkEnumerateDeviceExtensionProperties"));
    if (pfnEnumExts) {
        uint32_t extCnt = 0;
        if (pfnEnumExts(dev->phys_, nullptr, &extCnt, nullptr) == VK_SUCCESS && extCnt > 0) {
            std::vector<VkExtensionProperties> extProps(extCnt);
            if (pfnEnumExts(dev->phys_, nullptr, &extCnt, extProps.data()) == VK_SUCCESS) {
                bool hasExtMem = false, hasExtMemFd = false;
                for (const auto &ep : extProps) {
                    if (std::strcmp(ep.extensionName, VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME) == 0) hasExtMem = true;
                    if (std::strcmp(ep.extensionName, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) == 0) hasExtMemFd = true;
                }
                if (hasExtMem && hasExtMemFd) {
                    enabledExts.push_back(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
                    enabledExts.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
                    dev->hasExtMemFd_ = true;
                }
            }
        }
    }

    VkPhysicalDeviceFeatures availFeatures {};
    VkPhysicalDeviceFeatures enabledFeatures {};
    auto pfnGetFeats = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(
        dev->api_.vkGetInstanceProcAddr(dev->instance_, "vkGetPhysicalDeviceFeatures"));
    if (pfnGetFeats) {
        pfnGetFeats(dev->phys_, &availFeatures);
        enabledFeatures.shaderStorageImageExtendedFormats    = availFeatures.shaderStorageImageExtendedFormats;
        enabledFeatures.shaderStorageImageReadWithoutFormat  = availFeatures.shaderStorageImageReadWithoutFormat;
        enabledFeatures.shaderStorageImageWriteWithoutFormat = availFeatures.shaderStorageImageWriteWithoutFormat;
    }

    VkDeviceCreateInfo dci {
        VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &dqci, 0, nullptr,
        static_cast<uint32_t>(enabledExts.size()), enabledExts.empty() ? nullptr : enabledExts.data(),
        pfnGetFeats ? &enabledFeatures : nullptr};
    if (dev->api_.vkCreateDevice(dev->phys_, &dci, nullptr, &dev->device_) != VK_SUCCESS) {
        if (dev->hasExtMemFd_) {
            // Retry without optional external memory extensions
            dev->hasExtMemFd_ = false;
            dci.enabledExtensionCount   = 0;
            dci.ppEnabledExtensionNames = nullptr;
            if (dev->api_.vkCreateDevice(dev->phys_, &dci, nullptr, &dev->device_) != VK_SUCCESS) {
                if (errOut) *errOut = "vkCreateDevice failed";
                return nullptr;
            }
        } else {
            if (errOut) *errOut = "vkCreateDevice failed";
            return nullptr;
        }
    }
    dev->api_.vkGetDeviceQueue(dev->device_, dev->qfIdx_, 0, &dev->queue_);
    dev->loadPipelineCache();
    return dev;
}

uint32_t NvMtlDevice::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags req) const {
    for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) && ((memProps_.memoryTypes[i].propertyFlags & req) == req)) {
            return i;
        }
    }
    return UINT32_MAX;
}

std::shared_ptr<NvMtlCommandQueue> NvMtlDevice::newCommandQueue() {
    auto q = std::make_shared<NvMtlCommandQueue>();
    q->dev_ = shared_from_this();
    return q;
}

bool NvMtlDevice::allocFromSlab(uint32_t memTypeIndex,
                                size_t align,
                                size_t allocSize,
                                std::shared_ptr<NvMtlBufferSlab> &slabOut,
                                size_t &offsetOut) {
    std::lock_guard<std::mutex> lk(slabMutex_);
    auto tryAllocInSlab = [&](const std::shared_ptr<NvMtlBufferSlab> &s) -> bool {
        if (!s || s->memTypeIndex != memTypeIndex) return false;
        for (size_t i = 0; i < s->freeRanges.size(); ++i) {
            auto r = s->freeRanges[i];
            size_t alignedOff = (r.offset + align - 1U) & ~(align - 1U);
            size_t pad = alignedOff - r.offset;
            if (r.size >= pad + allocSize) {
                s->freeRanges.erase(s->freeRanges.begin() + static_cast<ptrdiff_t>(i));
                if (pad > 0U) {
                    s->freeRanges.insert(s->freeRanges.begin() + static_cast<ptrdiff_t>(i),
                                         NvMtlBufferSlab::Range{r.offset, pad});
                    ++i;
                }
                size_t tailOff = alignedOff + allocSize;
                size_t tailSz  = (r.offset + r.size) - tailOff;
                if (tailSz > 0U) {
                    s->freeRanges.insert(s->freeRanges.begin() + static_cast<ptrdiff_t>(i),
                                         NvMtlBufferSlab::Range{tailOff, tailSz});
                }
                slabOut   = s;
                offsetOut = alignedOff;
                return true;
            }
        }
        return false;
    };

    for (const auto &s : slabs_) {
        if (tryAllocInSlab(s)) return true;
    }

    constexpr size_t kSlabBytes = kBufferSlabBytes;
    auto slab = std::make_shared<NvMtlBufferSlab>();
    slab->memTypeIndex = memTypeIndex;
    slab->totalSize    = std::max<size_t>(kSlabBytes, allocSize);
    VkMemoryAllocateInfo mai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, slab->totalSize, memTypeIndex};
    if (api_.vkAllocateMemory(device_, &mai, nullptr, &slab->memory) != VK_SUCCESS) return false;
    if (api_.vkMapMemory(device_, slab->memory, 0, slab->totalSize, 0, &slab->mapped) != VK_SUCCESS) {
        api_.vkFreeMemory(device_, slab->memory, nullptr);
        return false;
    }
    slab->freeRanges.push_back(NvMtlBufferSlab::Range{0, slab->totalSize});
    slabs_.push_back(slab);
    return tryAllocInSlab(slab);
}

void NvMtlDevice::freeToSlab(const std::shared_ptr<NvMtlBufferSlab> &slab, size_t offset, size_t allocSize) {
    if (!slab || allocSize == 0U) return;
    std::shared_ptr<NvMtlBufferSlab> toFree;
    {
        std::lock_guard<std::mutex> lk(slabMutex_);
        auto &fr = slab->freeRanges;
        size_t pos = 0;
        while (pos < fr.size() && fr[pos].offset < offset) ++pos;
        fr.insert(fr.begin() + static_cast<ptrdiff_t>(pos), NvMtlBufferSlab::Range{offset, allocSize});
        if (pos + 1 < fr.size() && fr[pos].offset + fr[pos].size == fr[pos + 1].offset) {
            fr[pos].size += fr[pos + 1].size;
            fr.erase(fr.begin() + static_cast<ptrdiff_t>(pos + 1));
        }
        if (pos > 0 && fr[pos - 1].offset + fr[pos - 1].size == fr[pos].offset) {
            fr[pos - 1].size += fr[pos].size;
            fr.erase(fr.begin() + static_cast<ptrdiff_t>(pos));
        }
        if (fr.size() == 1U && fr[0].offset == 0U && fr[0].size == slab->totalSize) {
            bool reclaim = (slab->totalSize > kBufferSlabBytes);
            if (!reclaim) {
                for (const auto &other : slabs_) {
                    if (other && other != slab && other->memTypeIndex == slab->memTypeIndex &&
                        other->freeRanges.size() == 1U && other->freeRanges[0].offset == 0U &&
                        other->freeRanges[0].size == other->totalSize) {
                        reclaim = true;
                        break;
                    }
                }
            }
            if (reclaim) {
                auto it = std::find(slabs_.begin(), slabs_.end(), slab);
                if (it != slabs_.end()) {
                    toFree = *it;
                    slabs_.erase(it);
                }
            }
        }
    }
    if (toFree && toFree->memory != VK_NULL_HANDLE) {
        if (toFree->mapped && api_.vkUnmapMemory) api_.vkUnmapMemory(device_, toFree->memory);
        if (api_.vkFreeMemory) api_.vkFreeMemory(device_, toFree->memory, nullptr);
        toFree->mapped = nullptr;
        toFree->memory = VK_NULL_HANDLE;
    }
}

std::shared_ptr<NvMtlBuffer> NvMtlDevice::dummyBuffer() {
    std::lock_guard<std::mutex> lk(dummyMutex_);
    if (!dummyBuf_) {
        dummyBuf_ = newBuffer(65536U);
        if (dummyBuf_ && dummyBuf_->contents()) {
            std::memset(dummyBuf_->contents(), 0, 65536U);
        }
    }
    return dummyBuf_;
}

std::shared_ptr<NvMtlTexture> NvMtlDevice::dummySampledTexture() {
    std::lock_guard<std::mutex> lk(dummyMutex_);
    if (!dummySampledTex_) {
        auto tex = newTexture2D(1U, 1U, VK_FORMAT_R8G8B8A8_UNORM, false);
        if (tex) {
            auto q = newCommandQueue();
            auto cb = q ? q->createCommandBuffer() : nullptr;
            if (cb) {
                cb->transitionImage(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                cb->recorded_ = true;
                cb->commitAndWait(2000000000ULL);
            }
            dummySampledTex_ = std::move(tex);
        }
    }
    return dummySampledTex_;
}

std::shared_ptr<NvMtlTexture> NvMtlDevice::dummyStorageTexture() {
    std::lock_guard<std::mutex> lk(dummyMutex_);
    if (!dummyStorageTex_) {
        auto tex = newTexture2D(1U, 1U, VK_FORMAT_R8G8B8A8_UNORM, true);
        if (tex) {
            auto q = newCommandQueue();
            auto cb = q ? q->createCommandBuffer() : nullptr;
            if (cb) {
                cb->transitionImage(tex, VK_IMAGE_LAYOUT_GENERAL);
                cb->recorded_ = true;
                cb->commitAndWait(2000000000ULL);
            }
            dummyStorageTex_ = std::move(tex);
        }
    }
    return dummyStorageTex_;
}

std::shared_ptr<NvMtlSampler> NvMtlDevice::dummySampler() {
    std::lock_guard<std::mutex> lk(dummyMutex_);
    if (!dummySmp_) {
        dummySmp_ = newSampler(VK_FILTER_NEAREST, VK_FILTER_NEAREST, VK_SAMPLER_MIPMAP_MODE_NEAREST,
                               VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                               VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    }
    return dummySmp_;
}

std::shared_ptr<NvMtlBuffer> NvMtlDevice::newBuffer(size_t size) {
    size_t createSize = (size == 0U) ? 16U : size;
    auto buf = std::make_shared<NvMtlBuffer>();
    buf->dev_  = shared_from_this();
    buf->size_ = size;

    VkBufferCreateInfo bci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, createSize,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    if (api_.vkCreateBuffer(device_, &bci, nullptr, &buf->buffer_) != VK_SUCCESS) return nullptr;

    VkMemoryRequirements mr {};
    api_.vkGetBufferMemoryRequirements(device_, buf->buffer_, &mr);
    uint32_t idx = findMemoryType(mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (idx == UINT32_MAX) {
        api_.vkDestroyBuffer(device_, buf->buffer_, nullptr);
        buf->buffer_ = VK_NULL_HANDLE;
        return nullptr;
    }

    size_t align = std::max<size_t>(mr.alignment, 256U);
    size_t alignedSize = (mr.size + align - 1U) & ~(align - 1U);
    if (alignedSize <= (1ULL << 20)) {
        std::shared_ptr<NvMtlBufferSlab> slab;
        size_t offset = 0;
        if (allocFromSlab(idx, align, alignedSize, slab, offset)) {
            if (api_.vkBindBufferMemory(device_, buf->buffer_, slab->memory, offset) == VK_SUCCESS) {
                buf->slab_          = slab;
                buf->memory_        = slab->memory;
                buf->mapped_        = static_cast<uint8_t *>(slab->mapped) + offset;
                buf->slabOffset_    = offset;
                buf->slabAllocSize_ = alignedSize;
                return buf;
            }
            freeToSlab(slab, offset, alignedSize);
        }
    }

    VkMemoryAllocateInfo mai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, idx};
    if (api_.vkAllocateMemory(device_, &mai, nullptr, &buf->memory_) != VK_SUCCESS) {
        api_.vkDestroyBuffer(device_, buf->buffer_, nullptr);
        buf->buffer_ = VK_NULL_HANDLE;
        return nullptr;
    }
    if (api_.vkBindBufferMemory(device_, buf->buffer_, buf->memory_, 0) != VK_SUCCESS ||
        api_.vkMapMemory(device_, buf->memory_, 0, createSize, 0, &buf->mapped_) != VK_SUCCESS) {
        api_.vkDestroyBuffer(device_, buf->buffer_, nullptr);
        api_.vkFreeMemory(device_, buf->memory_, nullptr);
        buf->buffer_ = VK_NULL_HANDLE;
        buf->memory_ = VK_NULL_HANDLE;
        return nullptr;
    }
    return buf;
}

std::shared_ptr<NvMtlBuffer> NvMtlDevice::importIOSurfaceBuffer(uint32_t surfaceId,
                                                                  size_t minBytes,
                                                                  uint32_t *outRowBytes) {
    if (!hasExtMemFd_ || surfaceId == 0U) return nullptr;
    using PfnImportIOSurf = int (*)(uint32_t, uint64_t *, uint32_t *, int *);
    auto pfnImport = reinterpret_cast<PfnImportIOSurf>(dlsym(RTLD_DEFAULT, "nvp_drm_import_iosurface_fd"));
    if (!pfnImport) return nullptr;

    uint64_t actualSz = 0;
    uint32_t rowBytes = 0;
    int primeFd = -1;
    if (pfnImport(surfaceId, &actualSz, &rowBytes, &primeFd) != 0 || primeFd < 0) {
        return nullptr;
    }
    if (actualSz < minBytes) {
        close(primeFd);
        return nullptr;
    }

    auto buf = std::make_shared<NvMtlBuffer>();
    buf->dev_  = shared_from_this();
    buf->size_ = static_cast<size_t>(actualSz);

    VkExternalMemoryBufferCreateInfo embci {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT};
    VkBufferCreateInfo bci {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &embci, 0, actualSz,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                            VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    if (api_.vkCreateBuffer(device_, &bci, nullptr, &buf->buffer_) != VK_SUCCESS) {
        close(primeFd);
        return nullptr;
    }

    VkMemoryRequirements mr {};
    api_.vkGetBufferMemoryRequirements(device_, buf->buffer_, &mr);
    uint32_t idx = findMemoryType(mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (idx == UINT32_MAX) idx = findMemoryType(mr.memoryTypeBits, 0);
    if (idx == UINT32_MAX) {
        close(primeFd);
        api_.vkDestroyBuffer(device_, buf->buffer_, nullptr);
        buf->buffer_ = VK_NULL_HANDLE;
        return nullptr;
    }

    VkImportMemoryFdInfoKHR imfi {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr,
                                  VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT, primeFd};
    VkMemoryAllocateInfo mai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imfi,
                              std::max<VkDeviceSize>(mr.size, actualSz), idx};
    if (api_.vkAllocateMemory(device_, &mai, nullptr, &buf->memory_) != VK_SUCCESS) {
        close(primeFd);
        api_.vkDestroyBuffer(device_, buf->buffer_, nullptr);
        buf->buffer_ = VK_NULL_HANDLE;
        return nullptr;
    }
    // Vulkan owns primeFd after successful vkAllocateMemory(VkImportMemoryFdInfoKHR).
    if (api_.vkBindBufferMemory(device_, buf->buffer_, buf->memory_, 0) != VK_SUCCESS) {
        api_.vkDestroyBuffer(device_, buf->buffer_, nullptr);
        api_.vkFreeMemory(device_, buf->memory_, nullptr);
        buf->buffer_ = VK_NULL_HANDLE;
        buf->memory_ = VK_NULL_HANDLE;
        return nullptr;
    }
    if (api_.vkMapMemory(device_, buf->memory_, 0, actualSz, 0, &buf->mapped_) != VK_SUCCESS) {
        buf->mapped_ = nullptr; // Zero-copy GPU DMA still works even without host pointer mapping.
    }
    if (outRowBytes) *outRowBytes = rowBytes;
    return buf;
}

static uint32_t calcMaxMipLevels(uint32_t w, uint32_t h) {
    uint32_t m = std::max(w, h);
    uint32_t levels = 1U;
    while (m > 1U) { m >>= 1U; ++levels; }
    return levels;
}

std::shared_ptr<NvMtlTexture> NvMtlDevice::newTexture2D(uint32_t width, uint32_t height,
                                                        VkFormat format, bool allowStorage,
                                                        uint32_t sampleCount,
                                                        uint32_t mipLevels,
                                                        uint32_t arrayLayers,
                                                        bool isCube) {
    uint32_t maxMips = calcMaxMipLevels(std::max<uint32_t>(1U, width), std::max<uint32_t>(1U, height));
    uint32_t clampedMips = std::max<uint32_t>(1U, std::min(mipLevels ? mipLevels : 1U, maxMips));
    uint32_t clampedLayers = std::max<uint32_t>(1U, arrayLayers ? arrayLayers : 1U);
    if (isCube && clampedLayers < 6U) clampedLayers = 6U;
    if (isCube && (clampedLayers % 6U) != 0U) clampedLayers = ((clampedLayers + 5U) / 6U) * 6U;
    if (sampleCount > 1U) {
        clampedMips = 1U;
        isCube = false;
    }

    auto tex = std::make_shared<NvMtlTexture>();
    tex->dev_            = shared_from_this();
    tex->width_          = width;
    tex->height_         = height;
    tex->format_         = format;
    tex->sampleCount_    = sampleCount ? sampleCount : 1U;
    tex->mipLevels_      = clampedMips;
    tex->arrayLayers_    = clampedLayers;
    tex->isCube_         = isCube;
    tex->isView_         = false;
    tex->isDepthStencil_ = vkFormatIsDepthStencil(format);
    if (tex->isDepthStencil_) {
        VkImageAspectFlags asp = 0;
        if (vkFormatHasDepth(format)) asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if (vkFormatHasStencil(format)) asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
        tex->aspectMask_ = asp ? asp : VK_IMAGE_ASPECT_DEPTH_BIT;
    } else {
        tex->aspectMask_ = VK_IMAGE_ASPECT_COLOR_BIT;
    }

    VkImageUsageFlags usage = tex->isDepthStencil_
                                  ? (VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     VK_IMAGE_USAGE_SAMPLED_BIT)
                                  : (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     VK_IMAGE_USAGE_SAMPLED_BIT);
    if (!tex->isDepthStencil_ && allowStorage && vkFormatSupportsStorageImage(format)) {
        usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    }

    VkImageCreateFlags createFlags = 0;
    if (!tex->isDepthStencil_ && tex->sampleCount_ == 1U) {
        createFlags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }
    if (isCube && clampedLayers >= 6U) {
        createFlags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }

    VkImageCreateInfo ici {};
    ici.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.flags         = createFlags;
    ici.imageType     = VK_IMAGE_TYPE_2D;
    ici.format        = format;
    ici.extent        = {width, height, 1};
    ici.mipLevels     = clampedMips;
    ici.arrayLayers   = clampedLayers;
    ici.samples       = vkSampleCountFlag(tex->sampleCount_);
    ici.tiling        = VK_IMAGE_TILING_OPTIMAL;
    ici.usage         = usage;
    ici.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (api_.vkCreateImage(device_, &ici, nullptr, &tex->image_) != VK_SUCCESS) return nullptr;

    VkMemoryRequirements mr {};
    api_.vkGetImageMemoryRequirements(device_, tex->image_, &mr);
    uint32_t idx = findMemoryType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (idx == UINT32_MAX) idx = findMemoryType(mr.memoryTypeBits, 0);
    if (idx == UINT32_MAX) return nullptr;

    VkMemoryAllocateInfo mai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, idx};
    if (api_.vkAllocateMemory(device_, &mai, nullptr, &tex->memory_) != VK_SUCCESS) return nullptr;
    if (api_.vkBindImageMemory(device_, tex->image_, tex->memory_, 0) != VK_SUCCESS) return nullptr;

    VkImageViewType viewType = VK_IMAGE_VIEW_TYPE_2D;
    if (isCube && clampedLayers == 6U) viewType = VK_IMAGE_VIEW_TYPE_CUBE;
    else if (isCube && clampedLayers > 6U) viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    else if (clampedLayers > 1U) viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    tex->viewType_ = viewType;

    VkImageViewCreateInfo ivci {};
    ivci.sType            = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image            = tex->image_;
    ivci.viewType         = viewType;
    ivci.format           = format;
    ivci.subresourceRange = {tex->aspectMask_, 0, clampedMips, 0, clampedLayers};
    if (api_.vkCreateImageView(device_, &ivci, nullptr, &tex->view_) != VK_SUCCESS) return nullptr;
    return tex;
}

std::shared_ptr<NvMtlTexture> NvMtlDevice::newTextureView(const std::shared_ptr<NvMtlTexture> &parent,
                                                          VkFormat format,
                                                          VkImageViewType viewType,
                                                          uint32_t baseMip,
                                                          uint32_t levelCount,
                                                          uint32_t baseLayer,
                                                          uint32_t layerCount) {
    if (!parent || parent->vkImage() == VK_NULL_HANDLE) return nullptr;
    auto root = parent->parentTex_ ? parent->parentTex_ : parent;
    uint32_t effBaseMip   = parent->baseMipLevel() + baseMip;
    uint32_t effBaseLayer = parent->baseArrayLayer() + baseLayer;
    if (effBaseMip >= root->mipLevels() || effBaseLayer >= root->arrayLayers()) return nullptr;
    uint32_t maxLevels = root->mipLevels() - effBaseMip;
    uint32_t maxLayers = root->arrayLayers() - effBaseLayer;
    uint32_t effLevels = levelCount ? std::min(levelCount, maxLevels) : maxLevels;
    uint32_t effLayers = layerCount ? std::min(layerCount, maxLayers) : maxLayers;
    if (effLevels == 0U || effLayers == 0U) return nullptr;

    VkFormat effFormat = (format == VK_FORMAT_UNDEFINED) ? root->vkFormat() : format;
    VkImageView view = VK_NULL_HANDLE;
    VkImageViewCreateInfo ivci {};
    ivci.sType            = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image            = root->vkImage();
    ivci.viewType         = viewType;
    ivci.format           = effFormat;
    ivci.subresourceRange = {root->aspectMask(), effBaseMip, effLevels, effBaseLayer, effLayers};
    if (api_.vkCreateImageView(device_, &ivci, nullptr, &view) != VK_SUCCESS) {
        return nullptr;
    }

    auto tex = std::make_shared<NvMtlTexture>();
    tex->dev_            = shared_from_this();
    tex->parentTex_      = root;
    tex->image_          = root->vkImage();
    tex->view_           = view;
    tex->format_         = effFormat;
    tex->aspectMask_     = root->aspectMask();
    tex->isDepthStencil_ = root->isDepthStencil();
    tex->sampleCount_    = root->sampleCount();
    tex->width_          = std::max<uint32_t>(1U, root->width() >> effBaseMip);
    tex->height_         = std::max<uint32_t>(1U, root->height() >> effBaseMip);
    tex->mipLevels_      = effLevels;
    tex->arrayLayers_    = effLayers;
    tex->baseMipLevel_   = effBaseMip;
    tex->baseArrayLayer_ = effBaseLayer;
    tex->isCube_         = (viewType == VK_IMAGE_VIEW_TYPE_CUBE || viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY);
    tex->isView_         = true;
    tex->viewType_       = viewType;
    return tex;
}

std::shared_ptr<NvMtlSampler> NvMtlDevice::newSampler(VkFilter magFilter,
                                                      VkFilter minFilter,
                                                      VkSamplerMipmapMode mipMode,
                                                      VkSamplerAddressMode addrU,
                                                      VkSamplerAddressMode addrV,
                                                      VkSamplerAddressMode addrW,
                                                      bool unnormalized) {
    auto smp = std::make_shared<NvMtlSampler>();
    smp->dev_ = shared_from_this();
    VkSamplerCreateInfo sci {};
    sci.sType        = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    if (unnormalized) {
        sci.magFilter               = magFilter;
        sci.minFilter               = magFilter;
        sci.mipmapMode              = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU            = (addrU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) ? addrU : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV            = (addrV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) ? addrV : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW            = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.minLod                  = 0.0f;
        sci.maxLod                  = 0.0f;
        sci.unnormalizedCoordinates = VK_TRUE;
    } else {
        sci.magFilter    = magFilter;
        sci.minFilter    = minFilter;
        sci.mipmapMode   = mipMode;
        sci.addressModeU = addrU;
        sci.addressModeV = addrV;
        sci.addressModeW = addrW;
        sci.maxLod       = 16.0f;
    }
    if (api_.vkCreateSampler(device_, &sci, nullptr, &smp->sampler_) != VK_SUCCESS) return nullptr;
    return smp;
}

static VkDescriptorType toVkDescType(NvSpvDescKind k) {
    switch (k) {
    case NvSpvDescKind::SampledImage:  return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    case NvSpvDescKind::Sampler:       return VK_DESCRIPTOR_TYPE_SAMPLER;
    case NvSpvDescKind::StorageImage:  return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    case NvSpvDescKind::StorageBuffer:
    default:                           return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    }
}

std::shared_ptr<NvMtlComputePipeline> NvMtlDevice::newComputePipeline(const std::shared_ptr<NvMtlFunction> &fn,
                                                                      std::string *errOut) {
    if (!fn) return nullptr;
    std::vector<uint32_t> localSpv;
    const std::vector<uint32_t> *spvPtr = &fn->spirv();
    if (fn->hasStitchGraph() || spvPtr->empty()) {
        if (!fn->compileForStage(NvAirStage::Compute, localSpv, errOut)) {
            os_log_error(OS_LOG_DEFAULT,
                         "NVPascalMTL: newComputePipeline FAILED fn=%{public}s stage=compile err=%{public}s",
                         fn->name().c_str(),
                         (errOut && !errOut->empty()) ? errOut->c_str() : "compileForStage failed");
            return nullptr;
        }
        spvPtr = &localSpv;
    }
    const std::vector<uint32_t> &spv = *spvPtr;
    if (spv.empty()) return nullptr;
    auto pipe = std::make_shared<NvMtlComputePipeline>();
    pipe->dev_ = shared_from_this();
    pipe->entryName_ = fn->name();

    VkShaderModuleCreateInfo smci {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                   spv.size() * sizeof(uint32_t), spv.data()};
    if (api_.vkCreateShaderModule(device_, &smci, nullptr, &pipe->shaderMod_) != VK_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT,
                     "NVPascalMTL: newComputePipeline FAILED fn=%{public}s stage=vkCreateShaderModule err=failed",
                     fn->name().c_str());
        if (errOut) *errOut = "vkCreateShaderModule failed";
        return nullptr;
    }

    std::vector<NvSpvBinding> reflected;
    nvReflectSpirvBindings(spv, reflected);
    std::vector<VkDescriptorSetLayoutBinding> vkBinds;
    std::unordered_map<uint32_t, bool> seenBindings;
    for (const auto &r : reflected) {
        if (seenBindings.count(r.binding)) {
            if (errOut) *errOut = "Unsupported shader: duplicate descriptor binding";
            return nullptr;
        }
        seenBindings[r.binding] = true;
        VkDescriptorType dt = toVkDescType(r.kind);
        pipe->schema_.push_back({r.binding, dt, VK_SHADER_STAGE_COMPUTE_BIT});
        vkBinds.push_back({r.binding, dt, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
    }
    if (!vkBinds.empty()) {
        VkDescriptorSetLayoutCreateInfo dslci {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
                                               static_cast<uint32_t>(vkBinds.size()), vkBinds.data()};
        if (api_.vkCreateDescriptorSetLayout(device_, &dslci, nullptr, &pipe->dsl_) != VK_SUCCESS) return nullptr;
    }

    VkPipelineLayoutCreateInfo plci {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
                                     pipe->dsl_ ? 1U : 0U, pipe->dsl_ ? &pipe->dsl_ : nullptr, 0, nullptr};
    if (api_.vkCreatePipelineLayout(device_, &plci, nullptr, &pipe->pipeLayout_) != VK_SUCCESS) return nullptr;

    VkComputePipelineCreateInfo cpci {};
    cpci.sType        = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = pipe->shaderMod_;
    cpci.stage.pName  = fn->name().c_str();
    cpci.layout       = pipe->pipeLayout_;
    VkResult cRes = api_.vkCreateComputePipelines(device_, pipelineCache_, 1, &cpci, nullptr, &pipe->pipeline_);
    if (cRes != VK_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT,
                     "NVPascalMTL: newComputePipeline FAILED fn=%{public}s stage=vkCreateComputePipelines err=%d spvWords=%zu",
                     fn->name().c_str(), static_cast<int>(cRes), spv.size());
        if (errOut) *errOut = "vkCreateComputePipelines failed";
        return nullptr;
    }
    notePipelineCreated();
    return pipe;
}

std::shared_ptr<NvMtlRenderPipeline> NvMtlDevice::newRenderPipeline(const std::shared_ptr<NvMtlFunction> &vertFn,
                                                                    const std::shared_ptr<NvMtlFunction> &fragFn,
                                                                    VkFormat colorFormat,
                                                                    std::string *errOut) {
    NvMtlRenderPipelineDesc desc;
    desc.colorFormat = colorFormat;
    return newRenderPipelineEx(vertFn, fragFn, desc, errOut);
}

std::shared_ptr<NvMtlRenderPipeline> NvMtlDevice::newRenderPipelineEx(const std::shared_ptr<NvMtlFunction> &vertFn,
                                                                      const std::shared_ptr<NvMtlFunction> &fragFn,
                                                                      const NvMtlRenderPipelineDesc &desc,
                                                                      std::string *errOut) {
    if (!vertFn || !fragFn) return nullptr;
    std::vector<uint32_t> localVSpv, localFSpv;
    const std::vector<uint32_t> *vSpvPtr = &vertFn->spirv();
    if (vertFn->hasStitchGraph() || vSpvPtr->empty()) {
        if (!vertFn->compileForStage(NvAirStage::Vertex, localVSpv, errOut)) return nullptr;
        vSpvPtr = &localVSpv;
    }
    const std::vector<uint32_t> *fSpvPtr = &fragFn->spirv();
    if (fragFn->hasStitchGraph() || fSpvPtr->empty()) {
        if (!fragFn->compileForStage(NvAirStage::Fragment, localFSpv, errOut)) return nullptr;
        fSpvPtr = &localFSpv;
    }
    if (vSpvPtr->empty() || fSpvPtr->empty()) return nullptr;

    auto pipe = std::make_shared<NvMtlRenderPipeline>();
    pipe->dev_         = shared_from_this();
    pipe->desc_        = desc;
    pipe->vertEntry_   = vertFn->name();
    pipe->fragEntry_   = fragFn->name();
    pipe->colorFormat_ = desc.colorFormat;

    VkShaderModuleCreateInfo vsm {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                  vSpvPtr->size() * sizeof(uint32_t), vSpvPtr->data()};
    VkShaderModuleCreateInfo fsm {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                  fSpvPtr->size() * sizeof(uint32_t), fSpvPtr->data()};
    if (api_.vkCreateShaderModule(device_, &vsm, nullptr, &pipe->vertMod_) != VK_SUCCESS ||
        api_.vkCreateShaderModule(device_, &fsm, nullptr, &pipe->fragMod_) != VK_SUCCESS) {
        if (errOut) *errOut = "vkCreateShaderModule failed";
        return nullptr;
    }

    VkSampleCountFlagBits samples = vkSampleCountFlag(desc.sampleCount);
    bool hasDs      = (desc.depthStencilFormat != VK_FORMAT_UNDEFINED);
    bool hasResolve = (desc.sampleCount > 1U && desc.hasResolve);
    auto makeRP = [&](bool loadExisting, VkRenderPass *outRp) -> bool {
        std::vector<VkAttachmentDescription> atts;
        VkAttachmentDescription cAtt {};
        cAtt.format         = desc.colorFormat;
        cAtt.samples        = samples;
        cAtt.loadOp         = loadExisting ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        cAtt.storeOp        = hasResolve ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
        cAtt.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        cAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        cAtt.initialLayout  = loadExisting ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        cAtt.finalLayout    = hasResolve ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        atts.push_back(cAtt);

        VkAttachmentReference cref {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkAttachmentReference dref {};
        VkAttachmentReference rref {};
        if (hasDs) {
            VkAttachmentDescription dAtt {};
            dAtt.format         = desc.depthStencilFormat;
            dAtt.samples        = samples;
            dAtt.loadOp         = loadExisting ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            dAtt.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
            dAtt.stencilLoadOp  = vkFormatHasStencil(desc.depthStencilFormat)
                                      ? (loadExisting ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR)
                                      : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            dAtt.stencilStoreOp = vkFormatHasStencil(desc.depthStencilFormat)
                                      ? VK_ATTACHMENT_STORE_OP_STORE
                                      : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            dAtt.initialLayout  = loadExisting ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
            dAtt.finalLayout    = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            dref = {static_cast<uint32_t>(atts.size()), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
            atts.push_back(dAtt);
        }
        if (hasResolve) {
            VkAttachmentDescription rAtt {};
            rAtt.format         = desc.colorFormat;
            rAtt.samples        = VK_SAMPLE_COUNT_1_BIT;
            rAtt.loadOp         = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            rAtt.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;
            rAtt.stencilLoadOp  = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            rAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            rAtt.initialLayout  = VK_IMAGE_LAYOUT_UNDEFINED;
            rAtt.finalLayout    = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            rref = {static_cast<uint32_t>(atts.size()), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            atts.push_back(rAtt);
        }

        VkSubpassDescription sub {0, VK_PIPELINE_BIND_POINT_GRAPHICS, 0, nullptr, 1, &cref,
                                  hasResolve ? &rref : nullptr, hasDs ? &dref : nullptr, 0, nullptr};
        VkSubpassDependency dep {0, VK_SUBPASS_EXTERNAL,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0};
        VkRenderPassCreateInfo rpci {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0,
                                     static_cast<uint32_t>(atts.size()), atts.data(), 1, &sub, 1, &dep};
        return api_.vkCreateRenderPass(device_, &rpci, nullptr, outRp) == VK_SUCCESS;
    };
    if (!makeRP(false, &pipe->renderPass_) || !makeRP(true, &pipe->renderPassLoad_)) return nullptr;

    // Reflect descriptor bindings across vertex and fragment SPIR-V modules
    std::vector<NvSpvBinding> vBinds, fBinds;
    nvReflectSpirvBindings(*vSpvPtr, vBinds);
    nvReflectSpirvBindings(*fSpvPtr, fBinds);
    std::unordered_map<uint32_t, std::pair<VkDescriptorType, VkShaderStageFlags>> merged;
    for (const auto &r : vBinds) {
        merged[r.binding] = {toVkDescType(r.kind), VK_SHADER_STAGE_VERTEX_BIT};
    }
    for (const auto &r : fBinds) {
        if (merged.count(r.binding)) merged[r.binding].second |= VK_SHADER_STAGE_FRAGMENT_BIT;
        else merged[r.binding] = {toVkDescType(r.kind), VK_SHADER_STAGE_FRAGMENT_BIT};
    }
    std::vector<VkDescriptorSetLayoutBinding> vkBinds;
    for (const auto &kv : merged) {
        pipe->schema_.push_back({kv.first, kv.second.first, kv.second.second});
        vkBinds.push_back({kv.first, kv.second.first, 1, kv.second.second, nullptr});
    }
    std::sort(pipe->schema_.begin(), pipe->schema_.end(),
              [](const NvMtlDescSchemaEntry &a, const NvMtlDescSchemaEntry &b) { return a.binding < b.binding; });
    if (!vkBinds.empty()) {
        VkDescriptorSetLayoutCreateInfo dslci {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
                                               static_cast<uint32_t>(vkBinds.size()), vkBinds.data()};
        if (api_.vkCreateDescriptorSetLayout(device_, &dslci, nullptr, &pipe->dsl_) != VK_SUCCESS) return nullptr;
    }

    VkPipelineLayoutCreateInfo plci {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
                                     pipe->dsl_ ? 1U : 0U, pipe->dsl_ ? &pipe->dsl_ : nullptr, 0, nullptr};
    if (api_.vkCreatePipelineLayout(device_, &plci, nullptr, &pipe->pipeLayout_) != VK_SUCCESS) return nullptr;

    VkPipelineShaderStageCreateInfo stages[2] {};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                 VK_SHADER_STAGE_VERTEX_BIT, pipe->vertMod_, vertFn->name().c_str(), nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                 VK_SHADER_STAGE_FRAGMENT_BIT, pipe->fragMod_, fragFn->name().c_str(), nullptr};

    for (const auto &vb : desc.vertexBindings) pipe->vertexBufferSlots_.push_back(vb.binding);
    VkPipelineVertexInputStateCreateInfo vi {
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0,
        static_cast<uint32_t>(desc.vertexBindings.size()),
        desc.vertexBindings.empty() ? nullptr : desc.vertexBindings.data(),
        static_cast<uint32_t>(desc.vertexAttributes.size()),
        desc.vertexAttributes.empty() ? nullptr : desc.vertexAttributes.data()};
    VkPipelineInputAssemblyStateCreateInfo ia {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                              desc.topology, VK_FALSE};
    VkPipelineViewportStateCreateInfo vps {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynStates};
    VkPipelineRasterizationStateCreateInfo rs {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, nullptr, 0,
                                               VK_FALSE, VK_FALSE, VK_POLYGON_MODE_FILL, desc.cullMode,
                                               desc.frontFace, VK_FALSE, 0.0f, 0.0f, 0.0f, 1.0f};
    VkPipelineMultisampleStateCreateInfo ms {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0,
                                           vkSampleCountFlag(desc.sampleCount), VK_FALSE, 0.0f, nullptr, VK_FALSE, VK_FALSE};
    VkPipelineDepthStencilStateCreateInfo dsi {};
    dsi.sType          = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    dsi.depthTestEnable = VK_FALSE;
    dsi.depthWriteEnable = VK_FALSE;
    dsi.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkPipelineColorBlendAttachmentState cba {desc.blendEnable ? VK_TRUE : VK_FALSE,
                                             desc.srcColorBlendFactor, desc.dstColorBlendFactor, desc.colorBlendOp,
                                             desc.srcAlphaBlendFactor, desc.dstAlphaBlendFactor, desc.alphaBlendOp,
                                             desc.colorWriteMask};
    VkPipelineColorBlendStateCreateInfo cb {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0,
                                          VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba, {0, 0, 0, 0}};

    VkGraphicsPipelineCreateInfo gpci {};
    gpci.sType               = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount          = 2;
    gpci.pStages             = stages;
    gpci.pVertexInputState   = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState      = &vps;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState   = &ms;
    gpci.pDepthStencilState  = hasDs ? &dsi : nullptr;
    gpci.pColorBlendState    = &cb;
    gpci.pDynamicState       = &dyn;
    gpci.layout              = pipe->pipeLayout_;
    gpci.renderPass          = pipe->renderPass_;
    VkResult res = api_.vkCreateGraphicsPipelines(device_, pipelineCache_, 1, &gpci, nullptr, &pipe->pipeline_);
    if (res != VK_SUCCESS) {
        os_log_error(OS_LOG_DEFAULT,
                     "NVPascalMTL: vkCreateGraphicsPipelines FAILED res=%d vs=%{public}s fs=%{public}s vSpv=%zu fSpv=%zu fmt=%d ds=%d samp=%u resolve=%d topo=%d cull=%u ff=%d blend=%d vtx=%zu attr=%zu sch=%zu",
                     static_cast<int>(res),
                     vertFn->name().c_str(),
                     fragFn->name().c_str(),
                     vSpvPtr->size(),
                     fSpvPtr->size(),
                     static_cast<int>(desc.colorFormat),
                     static_cast<int>(desc.depthStencilFormat),
                     desc.sampleCount,
                     desc.hasResolve ? 1 : 0,
                     static_cast<int>(desc.topology),
                     static_cast<unsigned>(desc.cullMode),
                     static_cast<int>(desc.frontFace),
                     desc.blendEnable ? 1 : 0,
                     desc.vertexBindings.size(),
                     desc.vertexAttributes.size(),
                     pipe->schema_.size());
        for (const auto &vb : desc.vertexBindings) {
            os_log_error(OS_LOG_DEFAULT, "NVPascalMTL:   vb bind=%u stride=%u rate=%d",
                         vb.binding, vb.stride, static_cast<int>(vb.inputRate));
        }
        for (const auto &va : desc.vertexAttributes) {
            os_log_error(OS_LOG_DEFAULT, "NVPascalMTL:   va loc=%u bind=%u fmt=%d off=%u",
                         va.location, va.binding, static_cast<int>(va.format), va.offset);
        }
        for (const auto &sc : pipe->schema_) {
            os_log_error(OS_LOG_DEFAULT, "NVPascalMTL:   sc bind=%u type=%d stages=0x%x",
                         sc.binding, static_cast<int>(sc.vkType), static_cast<unsigned>(sc.stages));
        }
        std::fprintf(stderr,
                     "[NVPascalMTL] vkCreateGraphicsPipelines failed res=%d vs=%s fs=%s fmt=%d vtx=%zu attr=%zu\n",
                     static_cast<int>(res),
                     vertFn->name().c_str(),
                     fragFn->name().c_str(),
                     static_cast<int>(desc.colorFormat),
                     desc.vertexBindings.size(),
                     desc.vertexAttributes.size());
        if (errOut) *errOut = "vkCreateGraphicsPipelines failed";
        return nullptr;
    }
    notePipelineCreated();
    return pipe;
}
