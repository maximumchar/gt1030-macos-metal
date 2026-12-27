#ifndef NV_PASCAL_VK_METAL_HPP
#define NV_PASCAL_VK_METAL_HPP

#include <vulkan/vulkan.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "NVPascalAir.hpp"

class NvMtlDevice;

struct NvMtlBufferSlab;

class NvMtlBuffer {
public:
    ~NvMtlBuffer();
    void *contents() const { return mapped_; }
    size_t length() const { return size_; }
    VkBuffer vkBuffer() const { return buffer_; }

private:
    friend class NvMtlDevice;
    std::shared_ptr<NvMtlDevice>     dev_;
    std::shared_ptr<NvMtlBufferSlab> slab_;
    VkBuffer                         buffer_ {VK_NULL_HANDLE};
    VkDeviceMemory                   memory_ {VK_NULL_HANDLE};
    void                            *mapped_ {nullptr};
    size_t                           size_ {0};
    size_t                           slabOffset_ {0};
    size_t                           slabAllocSize_ {0};
};

class NvMtlCommandBuffer;
class NvMtlTexture : public std::enable_shared_from_this<NvMtlTexture> {
public:
    ~NvMtlTexture();
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint32_t sampleCount() const { return sampleCount_; }
    uint32_t mipLevels() const { return mipLevels_; }
    uint32_t arrayLayers() const { return arrayLayers_; }
    uint32_t baseMipLevel() const { return baseMipLevel_; }
    uint32_t baseArrayLayer() const { return baseArrayLayer_; }
    bool isCube() const { return isCube_; }
    bool isView() const { return isView_; }
    VkImageViewType viewType() const { return viewType_; }
    bool isDepthStencil() const { return isDepthStencil_; }
    VkImageAspectFlags aspectMask() const { return aspectMask_; }
    VkFormat vkFormat() const { return format_; }
    VkImage vkImage() const { return image_; }
    VkImageView vkImageView() const { return view_; }
    VkImageLayout currentLayout() const { return parentTex_ ? parentTex_->currentLayout() : layout_; }
    void setCurrentLayout(VkImageLayout l) {
        if (parentTex_) parentTex_->setCurrentLayout(l);
        else layout_ = l;
    }

    using IoFlushRectFn = std::function<uint32_t(const NvMtlBuffer &, uint32_t, uint32_t, uint32_t, uint32_t)>;

    void setIOSurfaceSync(std::shared_ptr<NvMtlBuffer> staging,
                          std::function<uint32_t(const NvMtlBuffer &)> flushCb,
                          std::function<bool(const NvMtlBuffer &, uint32_t *)> loadCb = nullptr,
                          std::function<uint32_t()> seedFn = nullptr,
                          bool ioZeroCopy = false,
                          uint32_t ioRowBytes = 0,
                          IoFlushRectFn flushRectCb = nullptr) {
        ioStaging_      = std::move(staging);
        ioFlushCb_      = std::move(flushCb);
        ioFlushRectCb_  = std::move(flushRectCb);
        ioLoadCb_       = std::move(loadCb);
        ioSeedFn_       = std::move(seedFn);
        ioZeroCopy_     = ioZeroCopy;
        ioRowBytes_     = ioRowBytes;
        hasGpuData_     = false;
        ioLoadPending_  = (ioLoadCb_ != nullptr);
        haveIoSeed_     = false;
        lastIoSeed_     = 0;
        clearDirtyRect();
    }
    void setIOSurfaceIdentity(uint32_t surfId, uint32_t plane) {
        ioSurfaceId_ = surfId;
        ioPlane_     = plane;
    }
    uint32_t ioSurfaceId() const { return ioSurfaceId_; }
    uint32_t ioPlane() const { return ioPlane_; }
    const std::shared_ptr<NvMtlBuffer> &ioStaging() const { return ioStaging_; }
    bool isIoZeroCopy() const { return ioZeroCopy_; }
    uint32_t ioRowBytes() const { return ioRowBytes_; }
    void accumulateDirtyRect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
        if (w == 0U || h == 0U || width_ == 0U || height_ == 0U) return;
        uint32_t x0 = std::min(x, width_);
        uint32_t y0 = std::min(y, height_);
        uint32_t x1 = std::min(width_, x + w);
        uint32_t y1 = std::min(height_, y + h);
        if (x1 <= x0 || y1 <= y0) return;
        if (!hasDirtyRect_) {
            dirtyX_ = x0; dirtyY_ = y0; dirtyX1_ = x1; dirtyY1_ = y1;
            hasDirtyRect_ = true;
        } else {
            dirtyX_  = std::min(dirtyX_, x0);
            dirtyY_  = std::min(dirtyY_, y0);
            dirtyX1_ = std::max(dirtyX1_, x1);
            dirtyY1_ = std::max(dirtyY1_, y1);
        }
    }
    void setFullDirtyRect() {
        dirtyX_ = 0; dirtyY_ = 0; dirtyX1_ = width_; dirtyY1_ = height_;
        hasDirtyRect_ = (width_ > 0U && height_ > 0U);
    }
    void getDirtyRectOrFull(uint32_t &x, uint32_t &y, uint32_t &w, uint32_t &h) const {
        if (hasDirtyRect_ && dirtyX1_ > dirtyX_ && dirtyY1_ > dirtyY_) {
            x = dirtyX_; y = dirtyY_; w = dirtyX1_ - dirtyX_; h = dirtyY1_ - dirtyY_;
        } else {
            x = 0; y = 0; w = width_; h = height_;
        }
    }
    void clearDirtyRect() {
        hasDirtyRect_ = false;
        dirtyX_ = dirtyY_ = dirtyX1_ = dirtyY1_ = 0;
    }
    void markIoDirty() {
        ioLoadPending_ = true;
        haveIoSeed_    = false;
    }
    void setHasGpuData(bool v) {
        hasGpuData_ = v;
        if (v) ioLoadPending_ = false;
    }
    void markPendingFlush() {
        pendingGpuFlushes_.fetch_add(1U, std::memory_order_acq_rel);
    }
    void cancelPendingFlush() {
        uint32_t prev = pendingGpuFlushes_.load(std::memory_order_relaxed);
        while (prev > 0U && !pendingGpuFlushes_.compare_exchange_weak(prev, prev - 1U, std::memory_order_acq_rel)) {}
    }
    void markGpuUpdated() {
        std::lock_guard<std::mutex> lk(ioSyncMu_);
        hasGpuData_    = true;
        ioLoadPending_ = false;
        if (ioSeedFn_) {
            lastIoSeed_ = ioSeedFn_();
            haveIoSeed_ = true;
        }
    }
    bool hasGpuData() const { return hasGpuData_; }
    bool needsIoUpload() const {
        if (!ioStaging_ || (!ioZeroCopy_ && !ioLoadCb_)) return false;
        // Our own GPU write + async IOSurface flush is newer than CPU IOSurface bytes;
        // never clobber the GPU image with an in-flight/stale IOSurface readback.
        if (pendingGpuFlushes_.load(std::memory_order_acquire) > 0U) return false;
        std::lock_guard<std::mutex> lk(ioSyncMu_);
        if (!hasGpuData_ || ioLoadPending_ || !haveIoSeed_) return true;
        if (ioSeedFn_ && ioSeedFn_() != lastIoSeed_) return true;
        return false;
    }
    bool syncFromIOSurfaceIfNeeded(NvMtlCommandBuffer &cb);
    void flushIOSurface() {
        if (!ioStaging_) return;
        std::lock_guard<std::mutex> lk(ioSyncMu_);
        uint32_t postSeed = 0U;
        if (ioZeroCopy_) {
            // Backing memory already aliases IOSurface physical pages via GMMU.
            postSeed = ioSeedFn_ ? ioSeedFn_() : 0U;
        } else if (ioFlushRectCb_) {
            uint32_t rx = 0, ry = 0, rw = width_, rh = height_;
            getDirtyRectOrFull(rx, ry, rw, rh);
            postSeed = ioFlushRectCb_(*ioStaging_, rx, ry, rw, rh);
        } else if (ioFlushCb_) {
            postSeed = ioFlushCb_(*ioStaging_);
        }
        clearDirtyRect();
        if (postSeed != 0U) {
            lastIoSeed_ = postSeed;
            haveIoSeed_ = true;
        } else if (ioSeedFn_) {
            lastIoSeed_ = ioSeedFn_();
            haveIoSeed_ = true;
        }
        ioLoadPending_ = false;
        hasGpuData_    = true;
        uint32_t prev = pendingGpuFlushes_.load(std::memory_order_relaxed);
        if (prev > 0U) pendingGpuFlushes_.fetch_sub(1U, std::memory_order_acq_rel);
    }

private:
    friend class NvMtlDevice;
    friend class NvMtlCommandBuffer;
    std::shared_ptr<NvMtlDevice> dev_;
    VkImage            image_ {VK_NULL_HANDLE};
    VkDeviceMemory     memory_ {VK_NULL_HANDLE};
    VkImageView        view_ {VK_NULL_HANDLE};
    VkFormat           format_ {VK_FORMAT_R8G8B8A8_UNORM};
    VkImageLayout      layout_ {VK_IMAGE_LAYOUT_UNDEFINED};
    VkImageAspectFlags aspectMask_ {VK_IMAGE_ASPECT_COLOR_BIT};
    uint32_t           width_ {0};
    uint32_t           height_ {0};
    uint32_t           sampleCount_ {1};
    uint32_t           mipLevels_ {1};
    uint32_t           arrayLayers_ {1};
    uint32_t           baseMipLevel_ {0};
    uint32_t           baseArrayLayer_ {0};
    bool               isCube_ {false};
    bool               isView_ {false};
    VkImageViewType    viewType_ {VK_IMAGE_VIEW_TYPE_2D};
    std::shared_ptr<NvMtlTexture> parentTex_;
    bool               isDepthStencil_ {false};
    std::shared_ptr<NvMtlBuffer>                         ioStaging_;
    std::shared_ptr<NvMtlBuffer>                         ioUploadStaging_;
    std::function<uint32_t(const NvMtlBuffer &)>         ioFlushCb_;
    IoFlushRectFn                                        ioFlushRectCb_;
    std::function<bool(const NvMtlBuffer &, uint32_t *)> ioLoadCb_;
    std::function<uint32_t()>                            ioSeedFn_;
    bool                                                 ioZeroCopy_ {false};
    uint32_t                                             ioRowBytes_ {0};
    uint32_t                                             ioSurfaceId_ {0};
    uint32_t                                             ioPlane_ {0};
    bool                                                 hasDirtyRect_ {false};
    uint32_t                                             dirtyX_ {0};
    uint32_t                                             dirtyY_ {0};
    uint32_t                                             dirtyX1_ {0};
    uint32_t                                             dirtyY1_ {0};
    mutable std::mutex                                   ioSyncMu_;
    std::atomic<uint32_t>                                pendingGpuFlushes_ {0U};
    bool                                                 hasGpuData_ {false};
    bool                                                 ioLoadPending_ {false};
    bool                                                 haveIoSeed_ {false};
    uint32_t                                             lastIoSeed_ {0};
};

class NvMtlSampler {
public:
    ~NvMtlSampler();
    VkSampler vkSampler() const { return sampler_; }

private:
    friend class NvMtlDevice;
    std::shared_ptr<NvMtlDevice> dev_;
    VkSampler sampler_ {VK_NULL_HANDLE};
};

struct NvMtlDescSchemaEntry {
    uint32_t           binding {0};
    VkDescriptorType   vkType {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
    VkShaderStageFlags stages {0};
};

struct NvMtlBufferSlot {
    std::shared_ptr<NvMtlBuffer> buffer;
    size_t                       offset {0};
};

struct NvMtlStageResources {
    std::vector<NvMtlBufferSlot>               primaryBuffers;   // Compute or Vertex buffers -> bindings 0..7 (+ VertexInput)
    std::vector<NvMtlBufferSlot>               secondaryBuffers; // Fragment buffers -> bindings 8..15
    std::vector<std::shared_ptr<NvMtlTexture>> sampledTextures;  // bindings 16..23 & storage 32..39
    std::vector<std::shared_ptr<NvMtlSampler>> samplers;         // bindings 24..31
};

class NvMtlFunction {
public:
    const std::string &name() const { return name_; }
    NvAirStage stage() const { return stage_; }
    const std::vector<uint32_t> &spirv() const { return spirv_; }
    const std::vector<uint8_t> &bitcode() const { return bitcode_; }
    bool hasStitchGraph() const { return hasStitchGraph_; }
    bool compileForStage(NvAirStage targetStage, std::vector<uint32_t> &outSpirv, std::string *errOut = nullptr) const;

private:
    friend class NvMtlLibrary;
    std::string                      name_;
    NvAirStage                       stage_ {NvAirStage::Compute};
    std::vector<uint32_t>            spirv_;
    std::vector<uint8_t>             bitcode_;
    std::vector<NvAirFuncConstValue> funcConsts_;
    bool                             hasStitchGraph_ {false};
    NvAirStitchGraphSpec             stitchGraph_;
};

class NvMtlLibrary {
public:
    static std::shared_ptr<NvMtlLibrary> createFromMetallib(const uint8_t *data,
                                                            size_t size,
                                                            std::string *errOut = nullptr);
    static std::shared_ptr<NvMtlLibrary> createFromEntries(std::vector<NvMetallibFunction> entries,
                                                           std::string *errOut = nullptr);
    static std::shared_ptr<NvMtlLibrary> createFromSpirv(const std::string &entryName,
                                                         NvAirStage stage,
                                                         std::vector<uint32_t> spirv);
    static std::shared_ptr<NvMtlLibrary> createFromStitchedGraphs(std::vector<NvAirStitchGraphSpec> graphs,
                                                                  std::string *errOut = nullptr);

    std::shared_ptr<NvMtlFunction> functionWithName(const std::string &name,
                                                    const std::vector<NvAirFuncConstValue> &funcConsts = {},
                                                    std::string *errOut = nullptr);
    std::vector<std::string> functionNames() const;

private:
    std::vector<uint8_t>                        rawSlice_;
    std::vector<NvMetallibFunction>             entries_;
    std::vector<std::shared_ptr<NvMtlFunction>> functions_;
};

class NvMtlComputePipeline {
public:
    ~NvMtlComputePipeline();
    VkPipeline pipeline() const { return pipeline_; }
    VkPipeline pipelineForLocalSize(uint32_t tx, uint32_t ty, uint32_t tz);
    VkPipelineLayout pipelineLayout() const { return pipeLayout_; }
    VkDescriptorSetLayout descriptorSetLayout() const { return dsl_; }
    const std::vector<NvMtlDescSchemaEntry> &schema() const { return schema_; }

private:
    friend class NvMtlDevice;
    std::shared_ptr<NvMtlDevice>      dev_;
    std::string                       entryName_;
    VkShaderModule                    shaderMod_ {VK_NULL_HANDLE};
    VkDescriptorSetLayout             dsl_ {VK_NULL_HANDLE};
    VkPipelineLayout                  pipeLayout_ {VK_NULL_HANDLE};
    VkPipeline                        pipeline_ {VK_NULL_HANDLE};
    std::vector<NvMtlDescSchemaEntry> schema_;
    std::mutex                        variantMu_;
    std::vector<std::pair<uint64_t, VkPipeline>> variants_;
};

struct NvMtlDepthStencilStateDesc {
    bool             depthTestEnable {false};
    bool             depthWriteEnable {false};
    VkCompareOp      depthCompareOp {VK_COMPARE_OP_ALWAYS};
    bool             stencilTestEnable {false};
    VkStencilOpState frontStencil {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xFFFFFFFFU, 0xFFFFFFFFU, 0U};
    VkStencilOpState backStencil  {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xFFFFFFFFU, 0xFFFFFFFFU, 0U};
};

struct NvMtlRenderPipelineDesc {
    VkFormat                                       colorFormat {VK_FORMAT_R8G8B8A8_UNORM};
    VkFormat                                       depthStencilFormat {VK_FORMAT_UNDEFINED};
    uint32_t                                       sampleCount {1};
    bool                                           hasResolve {false};
    bool                                           blendEnable {false};
    VkBlendFactor                                  srcColorBlendFactor {VK_BLEND_FACTOR_ONE};
    VkBlendFactor                                  dstColorBlendFactor {VK_BLEND_FACTOR_ZERO};
    VkBlendOp                                      colorBlendOp {VK_BLEND_OP_ADD};
    VkBlendFactor                                  srcAlphaBlendFactor {VK_BLEND_FACTOR_ONE};
    VkBlendFactor                                  dstAlphaBlendFactor {VK_BLEND_FACTOR_ZERO};
    VkBlendOp                                      alphaBlendOp {VK_BLEND_OP_ADD};
    uint32_t                                       colorWriteMask {0xF};
    VkPrimitiveTopology                            topology {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkCullModeFlags                                cullMode {VK_CULL_MODE_NONE};
    VkFrontFace                                    frontFace {VK_FRONT_FACE_CLOCKWISE};
    std::vector<VkVertexInputBindingDescription>   vertexBindings;
    std::vector<VkVertexInputAttributeDescription> vertexAttributes;
};

class NvMtlRenderPipeline {
public:
    ~NvMtlRenderPipeline();
    VkRenderPass renderPass() const { return renderPass_; }
    VkRenderPass renderPassLoad() const { return renderPassLoad_; }
    VkPipeline pipeline() const { return pipeline_; }
    VkPipeline pipelineForDepthStencil(const NvMtlDepthStencilStateDesc &ds, uint32_t frontRef = 0, uint32_t backRef = 0);
    VkPipelineLayout pipelineLayout() const { return pipeLayout_; }
    VkDescriptorSetLayout descriptorSetLayout() const { return dsl_; }
    VkFormat colorFormat() const { return colorFormat_; }
    VkFormat depthStencilFormat() const { return desc_.depthStencilFormat; }
    bool hasDepthStencil() const { return desc_.depthStencilFormat != VK_FORMAT_UNDEFINED; }
    uint32_t sampleCount() const { return desc_.sampleCount; }
    bool hasResolve() const { return desc_.hasResolve; }
    const std::vector<NvMtlDescSchemaEntry> &schema() const { return schema_; }
    const std::vector<uint32_t> &vertexBufferSlots() const { return vertexBufferSlots_; }

private:
    friend class NvMtlDevice;
    std::shared_ptr<NvMtlDevice>      dev_;
    NvMtlRenderPipelineDesc           desc_;
    std::string                       vertEntry_;
    std::string                       fragEntry_;
    VkShaderModule                    vertMod_ {VK_NULL_HANDLE};
    VkShaderModule                    fragMod_ {VK_NULL_HANDLE};
    VkDescriptorSetLayout             dsl_ {VK_NULL_HANDLE};
    VkRenderPass                      renderPass_ {VK_NULL_HANDLE};
    VkRenderPass                      renderPassLoad_ {VK_NULL_HANDLE};
    VkPipelineLayout                  pipeLayout_ {VK_NULL_HANDLE};
    VkPipeline                        pipeline_ {VK_NULL_HANDLE};
    VkFormat                          colorFormat_ {VK_FORMAT_R8G8B8A8_UNORM};
    std::vector<NvMtlDescSchemaEntry> schema_;
    std::vector<uint32_t>             vertexBufferSlots_;
    std::mutex                        variantMutex_;
    struct DsVariant {
        uint64_t   key {0};
        VkPipeline pipe {VK_NULL_HANDLE};
    };
    std::vector<DsVariant>            variants_;
};

class NvMtlCommandQueue;

class NvMtlCommandBuffer {
public:
    ~NvMtlCommandBuffer();

    void keepTransientBuffer(std::shared_ptr<NvMtlBuffer> buf) {
        if (buf) transientBuffers_.push_back(std::move(buf));
    }
    void keepTransientTexture(std::shared_ptr<NvMtlTexture> tex) {
        if (tex) transientTextures_.push_back(std::move(tex));
    }
    void keepTransientSampler(std::shared_ptr<NvMtlSampler> smp) {
        if (smp) transientSamplers_.push_back(std::move(smp));
    }
    void keepTransientRenderPipeline(std::shared_ptr<NvMtlRenderPipeline> pipe) {
        if (pipe) transientRenderPipes_.push_back(std::move(pipe));
    }
    void keepTransientComputePipeline(std::shared_ptr<NvMtlComputePipeline> pipe) {
        if (pipe) transientComputePipes_.push_back(std::move(pipe));
    }

    void encodeComputeDispatch(const std::shared_ptr<NvMtlComputePipeline> &pipe,
                               const std::vector<std::shared_ptr<NvMtlBuffer>> &buffers,
                               uint32_t groupsX,
                               uint32_t groupsY,
                               uint32_t groupsZ);

    void encodeComputeDispatchEx(const std::shared_ptr<NvMtlComputePipeline> &pipe,
                                 const NvMtlStageResources &res,
                                 uint32_t groupsX,
                                 uint32_t groupsY,
                                 uint32_t groupsZ,
                                 uint32_t localX = 64U,
                                 uint32_t localY = 1U,
                                 uint32_t localZ = 1U);

    bool encodeRenderPassAndDraw(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                                 const std::shared_ptr<NvMtlTexture> &colorTex,
                                 const float clearRgba[4],
                                 uint32_t vertexCount,
                                 const VkViewport *viewport = nullptr,
                                 const VkRect2D *scissor = nullptr);

    bool beginRenderPass(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                         const std::shared_ptr<NvMtlTexture> &colorTex,
                         bool loadExisting,
                         const float clearRgba[4],
                         const VkViewport *viewport = nullptr,
                         const VkRect2D *scissor = nullptr,
                         const NvMtlStageResources *preTransitionRes = nullptr,
                         const std::shared_ptr<NvMtlTexture> &depthTex = nullptr,
                         const std::shared_ptr<NvMtlTexture> &resolveTex = nullptr,
                         float clearDepth = 1.0f,
                         uint32_t clearStencil = 0U);

    void drawPrimitivesInPass(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                              const NvMtlStageResources &res,
                              uint32_t vertexCount,
                              uint32_t firstVertex = 0,
                              uint32_t instanceCount = 1,
                              uint32_t firstInstance = 0,
                              const NvMtlDepthStencilStateDesc *dsState = nullptr,
                              uint32_t stencilFrontRef = 0,
                              uint32_t stencilBackRef = 0);

    void drawIndexedPrimitivesInPass(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                                     const NvMtlStageResources &res,
                                     const std::shared_ptr<NvMtlBuffer> &indexBuffer,
                                     size_t indexOffset,
                                     VkIndexType indexType,
                                     uint32_t indexCount,
                                     int32_t baseVertex = 0,
                                     uint32_t instanceCount = 1,
                                     uint32_t firstInstance = 0,
                                     const NvMtlDepthStencilStateDesc *dsState = nullptr,
                                     uint32_t stencilFrontRef = 0,
                                     uint32_t stencilBackRef = 0);

    void setViewportDynamic(const VkViewport &vp);
    void setScissorDynamic(const VkRect2D &sc);
    void endActiveRenderPass(const std::shared_ptr<NvMtlTexture> &colorTex);

    void encodeBlitCopyBuffer(const std::shared_ptr<NvMtlBuffer> &src,
                              size_t srcOff,
                              const std::shared_ptr<NvMtlBuffer> &dst,
                              size_t dstOff,
                              size_t size);

    void encodeBlitTextureToBuffer(const std::shared_ptr<NvMtlTexture> &srcTex,
                                   const std::shared_ptr<NvMtlBuffer> &dstBuf,
                                   size_t dstOffset,
                                   uint32_t srcX = 0,
                                   uint32_t srcY = 0,
                                   uint32_t width = 0,
                                   uint32_t height = 0,
                                   uint32_t mipLevel = 0,
                                   uint32_t arrayLayer = 0,
                                   uint32_t dstRowLengthPixels = 0);

    void encodeBlitBufferToTexture(const std::shared_ptr<NvMtlBuffer> &srcBuf,
                                   size_t srcOffset,
                                   uint32_t srcRowLengthPixels,
                                   const std::shared_ptr<NvMtlTexture> &dstTex,
                                   uint32_t dstX = 0,
                                   uint32_t dstY = 0,
                                   uint32_t width = 0,
                                   uint32_t height = 0,
                                   uint32_t mipLevel = 0,
                                   uint32_t arrayLayer = 0);

    void encodeBlitTextureToTexture(const std::shared_ptr<NvMtlTexture> &srcTex,
                                    uint32_t srcX,
                                    uint32_t srcY,
                                    const std::shared_ptr<NvMtlTexture> &dstTex,
                                    uint32_t dstX,
                                    uint32_t dstY,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t srcMipLevel = 0,
                                    uint32_t srcArrayLayer = 0,
                                    uint32_t dstMipLevel = 0,
                                    uint32_t dstArrayLayer = 0);

    void encodeGenerateMipmaps(const std::shared_ptr<NvMtlTexture> &tex);

    bool submitAsync();
    bool waitUntilCompleted(uint64_t timeoutNs = 5000000000ULL);
    bool commitAndWait(uint64_t timeoutNs = 3000000000ULL);

private:
    friend class NvMtlDevice;
    friend class NvMtlCommandQueue;
    friend class NvMtlTexture;
    void transitionImage(const std::shared_ptr<NvMtlTexture> &tex, VkImageLayout newLayout);
    void bindShaderDescriptors(VkPipelineBindPoint bp,
                               const std::shared_ptr<NvMtlRenderPipeline> *renderPipe,
                               const std::shared_ptr<NvMtlComputePipeline> *computePipe,
                               const NvMtlStageResources &res);
    void bindVertexBuffersInPass(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                                 const NvMtlStageResources &res);
    void preparePassResources(const std::shared_ptr<NvMtlRenderPipeline> &pipe,
                              const std::shared_ptr<NvMtlTexture> &colorTex,
                              const NvMtlStageResources &res);
    void enqueueFlushTexture(const std::shared_ptr<NvMtlTexture> &tex);
    void recordIOSurfaceWrite(const std::shared_ptr<NvMtlTexture> &tex);
    std::shared_ptr<NvMtlTexture> findLatestIOSurfaceWrite(uint32_t surfId, uint32_t plane) const;

    std::shared_ptr<NvMtlDevice>               dev_;
    VkCommandPool                              cmdPool_ {VK_NULL_HANDLE};
    VkCommandBuffer                            cmdBuf_ {VK_NULL_HANDLE};
    std::shared_ptr<NvMtlTexture>              activeColorTex_;
    std::shared_ptr<NvMtlTexture>              activeDepthTex_;
    std::shared_ptr<NvMtlTexture>              activeResolveTex_;
    std::vector<VkDescriptorPool>              descPools_;
    std::vector<VkFramebuffer>                 tempFramebuffers_;
    std::vector<std::shared_ptr<NvMtlBuffer>>          transientBuffers_;
    std::vector<std::shared_ptr<NvMtlTexture>>         transientTextures_;
    std::vector<std::shared_ptr<NvMtlSampler>>         transientSamplers_;
    std::vector<std::shared_ptr<NvMtlRenderPipeline>>  transientRenderPipes_;
    std::vector<std::shared_ptr<NvMtlComputePipeline>> transientComputePipes_;
    std::vector<std::shared_ptr<NvMtlTexture>>         flushTextures_;
    std::unordered_map<uint64_t, std::shared_ptr<NvMtlTexture>> latestIoWrite_;
    VkViewport                                 lastVp_ {};
    bool                                       hasLastVp_ {false};
    VkRect2D                                   lastSc_ {};
    bool                                       hasLastSc_ {false};
    bool                                       renderPassActive_ {false};
    bool                                       recorded_ {false};
    std::mutex                                 stateMutex_;
    VkFence                                    submitFence_ {VK_NULL_HANDLE};
    bool                                       submitted_ {false};
    bool                                       completed_ {false};
    bool                                       submitOk_ {false};
};

class NvMtlCommandQueue : public std::enable_shared_from_this<NvMtlCommandQueue> {
public:
    std::shared_ptr<NvMtlCommandBuffer> createCommandBuffer();

private:
    friend class NvMtlDevice;
    std::shared_ptr<NvMtlDevice> dev_;
};

class NvMtlDevice : public std::enable_shared_from_this<NvMtlDevice> {
public:
    ~NvMtlDevice();

    static std::shared_ptr<NvMtlDevice> createDefault(const char *vulkanLibOverride = nullptr,
                                                      std::string *errOut = nullptr);

    const std::string &name() const { return devName_; }
    uint32_t vendorId() const { return vendorId_; }
    uint32_t deviceId() const { return deviceId_; }

    std::shared_ptr<NvMtlCommandQueue> newCommandQueue();
    std::shared_ptr<NvMtlBuffer> newBuffer(size_t size);
    std::shared_ptr<NvMtlBuffer> importIOSurfaceBuffer(uint32_t surfaceId, size_t minBytes, uint32_t *outRowBytes = nullptr);
    std::shared_ptr<NvMtlTexture> newTexture2D(uint32_t width, uint32_t height,
                                               VkFormat format = VK_FORMAT_R8G8B8A8_UNORM,
                                               bool allowStorage = false,
                                               uint32_t sampleCount = 1,
                                               uint32_t mipLevels = 1,
                                               uint32_t arrayLayers = 1,
                                               bool isCube = false);
    std::shared_ptr<NvMtlTexture> newTextureView(const std::shared_ptr<NvMtlTexture> &parent,
                                                 VkFormat format,
                                                 VkImageViewType viewType,
                                                 uint32_t baseMip,
                                                 uint32_t levelCount,
                                                 uint32_t baseLayer,
                                                 uint32_t layerCount);
    std::shared_ptr<NvMtlSampler> newSampler(VkFilter magFilter,
                                             VkFilter minFilter,
                                             VkSamplerMipmapMode mipMode,
                                             VkSamplerAddressMode addrU,
                                             VkSamplerAddressMode addrV,
                                             VkSamplerAddressMode addrW,
                                             bool unnormalized = false);
    std::shared_ptr<NvMtlComputePipeline> newComputePipeline(const std::shared_ptr<NvMtlFunction> &fn,
                                                             std::string *errOut = nullptr);
    std::shared_ptr<NvMtlRenderPipeline> newRenderPipeline(const std::shared_ptr<NvMtlFunction> &vertFn,
                                                           const std::shared_ptr<NvMtlFunction> &fragFn,
                                                           VkFormat colorFormat = VK_FORMAT_R8G8B8A8_UNORM,
                                                           std::string *errOut = nullptr);
    std::shared_ptr<NvMtlRenderPipeline> newRenderPipelineEx(const std::shared_ptr<NvMtlFunction> &vertFn,
                                                             const std::shared_ptr<NvMtlFunction> &fragFn,
                                                             const NvMtlRenderPipelineDesc &desc,
                                                             std::string *errOut = nullptr);

    std::shared_ptr<NvMtlBuffer>  dummyBuffer();
    std::shared_ptr<NvMtlTexture> dummySampledTexture();
    std::shared_ptr<NvMtlTexture> dummyStorageTexture();
    std::shared_ptr<NvMtlSampler> dummySampler();

    VkDevice vkDevice() const { return device_; }
    VkQueue  vkQueue() const { return queue_; }
    uint32_t queueFamilyIndex() const { return qfIdx_; }
    VkPipelineCache vkPipelineCache() const { return pipelineCache_; }
    bool hasExternalMemoryFd() const { return hasExtMemFd_; }
    std::mutex &queueSubmitMutex() { return queueSubmitMutex_; }

    struct VkApi {
        void *handle {nullptr};
        PFN_vkGetInstanceProcAddr          vkGetInstanceProcAddr {nullptr};
        PFN_vkCreateInstance               vkCreateInstance {nullptr};
        PFN_vkDestroyInstance              vkDestroyInstance {nullptr};
        PFN_vkEnumeratePhysicalDevices     vkEnumeratePhysicalDevices {nullptr};
        PFN_vkGetPhysicalDeviceProperties  vkGetPhysicalDeviceProperties {nullptr};
        PFN_vkGetPhysicalDeviceMemoryProperties vkGetPhysicalDeviceMemoryProperties {nullptr};
        PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetPhysicalDeviceQueueFamilyProperties {nullptr};
        PFN_vkCreateDevice                 vkCreateDevice {nullptr};
        PFN_vkDestroyDevice                vkDestroyDevice {nullptr};
        PFN_vkGetDeviceQueue               vkGetDeviceQueue {nullptr};
        PFN_vkCreateBuffer                 vkCreateBuffer {nullptr};
        PFN_vkDestroyBuffer                vkDestroyBuffer {nullptr};
        PFN_vkGetBufferMemoryRequirements  vkGetBufferMemoryRequirements {nullptr};
        PFN_vkCreateImage                  vkCreateImage {nullptr};
        PFN_vkDestroyImage                 vkDestroyImage {nullptr};
        PFN_vkGetImageMemoryRequirements   vkGetImageMemoryRequirements {nullptr};
        PFN_vkCreateImageView              vkCreateImageView {nullptr};
        PFN_vkDestroyImageView             vkDestroyImageView {nullptr};
        PFN_vkCreateSampler                vkCreateSampler {nullptr};
        PFN_vkDestroySampler               vkDestroySampler {nullptr};
        PFN_vkAllocateMemory               vkAllocateMemory {nullptr};
        PFN_vkFreeMemory                   vkFreeMemory {nullptr};
        PFN_vkBindBufferMemory             vkBindBufferMemory {nullptr};
        PFN_vkBindImageMemory              vkBindImageMemory {nullptr};
        PFN_vkMapMemory                    vkMapMemory {nullptr};
        PFN_vkUnmapMemory                  vkUnmapMemory {nullptr};
        PFN_vkCreateShaderModule           vkCreateShaderModule {nullptr};
        PFN_vkDestroyShaderModule          vkDestroyShaderModule {nullptr};
        PFN_vkCreateDescriptorSetLayout    vkCreateDescriptorSetLayout {nullptr};
        PFN_vkDestroyDescriptorSetLayout   vkDestroyDescriptorSetLayout {nullptr};
        PFN_vkCreatePipelineLayout         vkCreatePipelineLayout {nullptr};
        PFN_vkDestroyPipelineLayout        vkDestroyPipelineLayout {nullptr};
        PFN_vkCreateRenderPass             vkCreateRenderPass {nullptr};
        PFN_vkDestroyRenderPass            vkDestroyRenderPass {nullptr};
        PFN_vkCreateFramebuffer            vkCreateFramebuffer {nullptr};
        PFN_vkDestroyFramebuffer           vkDestroyFramebuffer {nullptr};
        PFN_vkCreateComputePipelines       vkCreateComputePipelines {nullptr};
        PFN_vkCreateGraphicsPipelines      vkCreateGraphicsPipelines {nullptr};
        PFN_vkDestroyPipeline              vkDestroyPipeline {nullptr};
        PFN_vkCreatePipelineCache          vkCreatePipelineCache {nullptr};
        PFN_vkDestroyPipelineCache         vkDestroyPipelineCache {nullptr};
        PFN_vkGetPipelineCacheData         vkGetPipelineCacheData {nullptr};
        PFN_vkCreateDescriptorPool         vkCreateDescriptorPool {nullptr};
        PFN_vkDestroyDescriptorPool        vkDestroyDescriptorPool {nullptr};
        PFN_vkAllocateDescriptorSets       vkAllocateDescriptorSets {nullptr};
        PFN_vkUpdateDescriptorSets         vkUpdateDescriptorSets {nullptr};
        PFN_vkCreateCommandPool            vkCreateCommandPool {nullptr};
        PFN_vkDestroyCommandPool           vkDestroyCommandPool {nullptr};
        PFN_vkAllocateCommandBuffers       vkAllocateCommandBuffers {nullptr};
        PFN_vkBeginCommandBuffer           vkBeginCommandBuffer {nullptr};
        PFN_vkEndCommandBuffer             vkEndCommandBuffer {nullptr};
        PFN_vkCmdBeginRenderPass           vkCmdBeginRenderPass {nullptr};
        PFN_vkCmdEndRenderPass             vkCmdEndRenderPass {nullptr};
        PFN_vkCmdBindPipeline              vkCmdBindPipeline {nullptr};
        PFN_vkCmdBindDescriptorSets        vkCmdBindDescriptorSets {nullptr};
        PFN_vkCmdBindVertexBuffers         vkCmdBindVertexBuffers {nullptr};
        PFN_vkCmdBindIndexBuffer           vkCmdBindIndexBuffer {nullptr};
        PFN_vkCmdDispatch                  vkCmdDispatch {nullptr};
        PFN_vkCmdDraw                      vkCmdDraw {nullptr};
        PFN_vkCmdDrawIndexed               vkCmdDrawIndexed {nullptr};
        PFN_vkCmdSetViewport               vkCmdSetViewport {nullptr};
        PFN_vkCmdSetScissor                vkCmdSetScissor {nullptr};
        PFN_vkCmdCopyBuffer                vkCmdCopyBuffer {nullptr};
        PFN_vkCmdCopyBufferToImage         vkCmdCopyBufferToImage {nullptr};
        PFN_vkCmdCopyImage                 vkCmdCopyImage {nullptr};
        PFN_vkCmdBlitImage                 vkCmdBlitImage {nullptr};
        PFN_vkCmdCopyImageToBuffer         vkCmdCopyImageToBuffer {nullptr};
        PFN_vkCmdPipelineBarrier           vkCmdPipelineBarrier {nullptr};
        PFN_vkCreateFence                  vkCreateFence {nullptr};
        PFN_vkDestroyFence                 vkDestroyFence {nullptr};
        PFN_vkQueueSubmit                  vkQueueSubmit {nullptr};
        PFN_vkWaitForFences                vkWaitForFences {nullptr};
    };

    const VkApi &vk() const { return api_; }

private:
    void savePipelineCache();
    void loadPipelineCache();
    void notePipelineCreated();
    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags req) const;
    bool allocFromSlab(uint32_t memTypeIndex,
                       size_t align,
                       size_t allocSize,
                       std::shared_ptr<NvMtlBufferSlab> &slabOut,
                       size_t &offsetOut);
    void freeToSlab(const std::shared_ptr<NvMtlBufferSlab> &slab, size_t offset, size_t allocSize);
    friend class NvMtlBuffer;

    VkApi                            api_;
    VkInstance                       instance_ {VK_NULL_HANDLE};
    VkPhysicalDevice                 phys_ {VK_NULL_HANDLE};
    VkDevice                         device_ {VK_NULL_HANDLE};
    VkQueue                          queue_ {VK_NULL_HANDLE};
    uint32_t                         qfIdx_ {0};
    VkPipelineCache                  pipelineCache_ {VK_NULL_HANDLE};
    std::string                      pipelineCachePath_;
    std::atomic<uint32_t>            newPipelinesSinceSave_ {0U};
    std::atomic<bool>                cacheSaveScheduled_ {false};
    VkPhysicalDeviceMemoryProperties memProps_ {};
    std::string                      devName_;
    uint32_t                         vendorId_ {0};
    uint32_t                         deviceId_ {0};
    std::mutex                       slabMutex_;
    std::vector<std::shared_ptr<NvMtlBufferSlab>> slabs_;
    std::mutex                       queueSubmitMutex_;
    bool                             hasExtMemFd_ {false};
    std::mutex                       dummyMutex_;
    std::shared_ptr<NvMtlBuffer>     dummyBuf_;
    std::shared_ptr<NvMtlTexture>    dummySampledTex_;
    std::shared_ptr<NvMtlTexture>    dummyStorageTex_;
    std::shared_ptr<NvMtlSampler>    dummySmp_;
};

#endif // NV_PASCAL_VK_METAL_HPP
