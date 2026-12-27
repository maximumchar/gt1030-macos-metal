#import <Foundation/Foundation.h>
#import <os/log.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>

#include "NVPascalAir.hpp"
#include "NVPascalVkMetal.hpp"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

@interface _MTLObjectWithLabel : NSObject
- (NSString *)label;
- (void)setLabel:(NSString *)label;
@end

@interface _MTLAllocation : _MTLObjectWithLabel
@end

@interface _MTLResource : _MTLAllocation
@end

@interface _MTLDevice : NSObject
- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source
                               options:(MTLCompileOptions *)options
                                 error:(NSError **)error;
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device descriptor:(MTLCommandQueueDescriptor *)descriptor;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id)queue retainedReferences:(BOOL)retainedReferences;
- (void)didCompleteWithStartTime:(uint64_t)start endTime:(uint64_t)end error:(NSError *)error;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id)commandBuffer;
- (void)endEncoding;
@end

@interface _MTLLibrary : _MTLObjectWithLabel
@end

@interface _MTLFunction : _MTLObjectWithLabel
@end

@interface _MTLComputePipelineState : NSObject
@end

@interface _MTLRenderPipelineState : NSObject
@end

@interface _MTLSamplerState : NSObject
@end

@interface _MTLDepthStencilState : NSObject
@end

static void addProtocols(Class cls, const char *p1, const char *p2 = nullptr, const char *p3 = nullptr) {
    const char *names[3] = {p1, p2, p3};
    for (const char *n : names) {
        if (!n) continue;
        if (Protocol *p = objc_getProtocol(n)) {
            class_addProtocol(cls, p);
        }
    }
}

static VkFormat toVkFormat(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatBGRA8Unorm:       return VK_FORMAT_B8G8R8A8_UNORM;
    case MTLPixelFormatBGRA8Unorm_sRGB:  return VK_FORMAT_B8G8R8A8_SRGB;
    case MTLPixelFormatRGBA8Unorm_sRGB:  return VK_FORMAT_R8G8B8A8_SRGB;
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatR8Unorm:          return VK_FORMAT_R8_UNORM;
    case MTLPixelFormatR8Unorm_sRGB:     return VK_FORMAT_R8_SRGB;
    case MTLPixelFormatR8Snorm:          return VK_FORMAT_R8_SNORM;
    case MTLPixelFormatR8Uint:           return VK_FORMAT_R8_UINT;
    case MTLPixelFormatR8Sint:           return VK_FORMAT_R8_SINT;
    case MTLPixelFormatRG8Unorm:         return VK_FORMAT_R8G8_UNORM;
    case MTLPixelFormatRG8Unorm_sRGB:    return VK_FORMAT_R8G8_SRGB;
    case MTLPixelFormatRG8Snorm:         return VK_FORMAT_R8G8_SNORM;
    case MTLPixelFormatRG8Uint:          return VK_FORMAT_R8G8_UINT;
    case MTLPixelFormatRG8Sint:          return VK_FORMAT_R8G8_SINT;
    case MTLPixelFormatRGBA8Snorm:       return VK_FORMAT_R8G8B8A8_SNORM;
    case MTLPixelFormatRGBA8Uint:        return VK_FORMAT_R8G8B8A8_UINT;
    case MTLPixelFormatRGBA8Sint:        return VK_FORMAT_R8G8B8A8_SINT;
    case MTLPixelFormatR16Unorm:         return VK_FORMAT_R16_UNORM;
    case MTLPixelFormatR16Snorm:         return VK_FORMAT_R16_SNORM;
    case MTLPixelFormatR16Uint:          return VK_FORMAT_R16_UINT;
    case MTLPixelFormatR16Sint:          return VK_FORMAT_R16_SINT;
    case MTLPixelFormatR16Float:         return VK_FORMAT_R16_SFLOAT;
    case MTLPixelFormatRG16Unorm:        return VK_FORMAT_R16G16_UNORM;
    case MTLPixelFormatRG16Snorm:        return VK_FORMAT_R16G16_SNORM;
    case MTLPixelFormatRG16Uint:         return VK_FORMAT_R16G16_UINT;
    case MTLPixelFormatRG16Sint:         return VK_FORMAT_R16G16_SINT;
    case MTLPixelFormatRG16Float:        return VK_FORMAT_R16G16_SFLOAT;
    case MTLPixelFormatRGBA16Unorm:      return VK_FORMAT_R16G16B16A16_UNORM;
    case MTLPixelFormatRGBA16Snorm:      return VK_FORMAT_R16G16B16A16_SNORM;
    case MTLPixelFormatRGBA16Uint:       return VK_FORMAT_R16G16B16A16_UINT;
    case MTLPixelFormatRGBA16Sint:       return VK_FORMAT_R16G16B16A16_SINT;
    case MTLPixelFormatRGBA16Float:      return VK_FORMAT_R16G16B16A16_SFLOAT;
    case MTLPixelFormatRGB10A2Unorm:     return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case MTLPixelFormatBGR10A2Unorm:     return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case MTLPixelFormatRG11B10Float:     return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case MTLPixelFormatR32Uint:          return VK_FORMAT_R32_UINT;
    case MTLPixelFormatR32Sint:          return VK_FORMAT_R32_SINT;
    case MTLPixelFormatR32Float:         return VK_FORMAT_R32_SFLOAT;
    case MTLPixelFormatRG32Uint:         return VK_FORMAT_R32G32_UINT;
    case MTLPixelFormatRG32Sint:         return VK_FORMAT_R32G32_SINT;
    case MTLPixelFormatRG32Float:        return VK_FORMAT_R32G32_SFLOAT;
    case MTLPixelFormatRGBA32Uint:       return VK_FORMAT_R32G32B32A32_UINT;
    case MTLPixelFormatRGBA32Sint:       return VK_FORMAT_R32G32B32A32_SINT;
    case MTLPixelFormatRGBA32Float:      return VK_FORMAT_R32G32B32A32_SFLOAT;
    case MTLPixelFormatRGBA8Unorm:
    default:                             return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

static size_t bytesPerPixelForMtlFormat(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatR8Unorm_sRGB:
    case MTLPixelFormatR8Snorm:
    case MTLPixelFormatR8Uint:
    case MTLPixelFormatR8Sint:       return 1;
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatRG8Unorm_sRGB:
    case MTLPixelFormatRG8Snorm:
    case MTLPixelFormatRG8Uint:
    case MTLPixelFormatRG8Sint:
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatR16Snorm:
    case MTLPixelFormatR16Uint:
    case MTLPixelFormatR16Sint:
    case MTLPixelFormatR16Float:     return 2;
    case MTLPixelFormatRG16Unorm:
    case MTLPixelFormatRG16Snorm:
    case MTLPixelFormatRG16Uint:
    case MTLPixelFormatRG16Sint:
    case MTLPixelFormatRG16Float:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatBGR10A2Unorm:
    case MTLPixelFormatRG11B10Float:
    case MTLPixelFormatR32Uint:
    case MTLPixelFormatR32Sint:
    case MTLPixelFormatR32Float:     return 4;
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRGBA16Snorm:
    case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRG32Uint:
    case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRG32Float:    return 8;
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Sint:
    case MTLPixelFormatRGBA32Float:  return 16;
    default:                         return 4;
    }
}

static VkBlendFactor toVkBlendFactor(MTLBlendFactor bf) {
    switch (bf) {
    case MTLBlendFactorZero:                     return VK_BLEND_FACTOR_ZERO;
    case MTLBlendFactorOne:                      return VK_BLEND_FACTOR_ONE;
    case MTLBlendFactorSourceColor:              return VK_BLEND_FACTOR_SRC_COLOR;
    case MTLBlendFactorOneMinusSourceColor:      return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case MTLBlendFactorSourceAlpha:              return VK_BLEND_FACTOR_SRC_ALPHA;
    case MTLBlendFactorOneMinusSourceAlpha:      return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case MTLBlendFactorDestinationColor:         return VK_BLEND_FACTOR_DST_COLOR;
    case MTLBlendFactorOneMinusDestinationColor: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case MTLBlendFactorDestinationAlpha:         return VK_BLEND_FACTOR_DST_ALPHA;
    case MTLBlendFactorOneMinusDestinationAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    default:                                     return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendOp toVkBlendOp(MTLBlendOperation op) {
    switch (op) {
    case MTLBlendOperationSubtract:        return VK_BLEND_OP_SUBTRACT;
    case MTLBlendOperationReverseSubtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case MTLBlendOperationMin:             return VK_BLEND_OP_MIN;
    case MTLBlendOperationMax:             return VK_BLEND_OP_MAX;
    case MTLBlendOperationAdd:
    default:                               return VK_BLEND_OP_ADD;
    }
}

static VkFormat toVkVertexFormat(MTLVertexFormat vf) {
    switch (vf) {
    case MTLVertexFormatFloat:  return VK_FORMAT_R32_SFLOAT;
    case MTLVertexFormatFloat2: return VK_FORMAT_R32G32_SFLOAT;
    case MTLVertexFormatFloat3: return VK_FORMAT_R32G32B32_SFLOAT;
    case MTLVertexFormatFloat4: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case MTLVertexFormatUChar4Normalized: return VK_FORMAT_R8G8B8A8_UNORM;
    case MTLVertexFormatUInt:   return VK_FORMAT_R32_UINT;
    case MTLVertexFormatInt:    return VK_FORMAT_R32_SINT;
    default:                    return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkSamplerAddressMode toVkAddrMode(MTLSamplerAddressMode m) {
    switch (m) {
    case MTLSamplerAddressModeRepeat:       return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case MTLSamplerAddressModeMirrorRepeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default:                                return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

static std::shared_ptr<NvMtlBuffer> makeTransientSlotBuffer(const std::shared_ptr<NvMtlDevice> &dev,
                                                            const std::shared_ptr<NvMtlCommandBuffer> &cb,
                                                            const void *bytes,
                                                            size_t length) {
    if (!dev || !cb || !bytes || length == 0) return nullptr;
    auto b = dev->newBuffer(std::max<size_t>(length, 16U));
    if (!b || !b->contents()) return nullptr;
    std::memcpy(b->contents(), bytes, length);
    cb->keepTransientBuffer(b);
    return b;
}

@interface NVMTLBuffer : _MTLResource
- (instancetype)initWithDevice:(id)device
                       backend:(std::shared_ptr<NvMtlBuffer>)buf
                       options:(MTLResourceOptions)options;
- (void *)contents;
- (NSUInteger)length;
- (std::shared_ptr<NvMtlBuffer>)backend;
@end

@interface NVMTLTexture : _MTLResource
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlTexture>)tex;
- (instancetype)initWithDevice:(id)device
                       backend:(std::shared_ptr<NvMtlTexture>)tex
                     iosurface:(IOSurfaceRef)surface
                         plane:(NSUInteger)plane
                        format:(MTLPixelFormat)pixelFormat
                         usage:(MTLTextureUsage)usage;
- (NSUInteger)width;
- (NSUInteger)height;
- (std::shared_ptr<NvMtlTexture>)backend;
@end

@interface NVMTLFunction : _MTLFunction
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlFunction>)fn;
- (NSString *)name;
- (std::shared_ptr<NvMtlFunction>)backend;
@end

@interface NVMTLLibrary : _MTLLibrary
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlLibrary>)lib;
- (id)newFunctionWithName:(NSString *)functionName;
@end

@interface NVMTLComputePipelineState : _MTLComputePipelineState
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlComputePipeline>)pipe;
- (std::shared_ptr<NvMtlComputePipeline>)backend;
@end

@interface NVMTLRenderPipelineState : _MTLRenderPipelineState
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlRenderPipeline>)pipe;
- (std::shared_ptr<NvMtlRenderPipeline>)backend;
@end

@interface NVMTLSamplerState : _MTLSamplerState
- (instancetype)initWithDevice:(id)device label:(NSString *)label backend:(std::shared_ptr<NvMtlSampler>)smp;
- (std::shared_ptr<NvMtlSampler>)backend;
@end

@interface NVMTLDepthStencilState : _MTLDepthStencilState
- (instancetype)initWithDevice:(id)device
                         label:(NSString *)label
                          desc:(const NvMtlDepthStencilStateDesc &)desc;
- (const NvMtlDepthStencilStateDesc &)backendDesc;
@end

@interface NVMTLHeap : _MTLAllocation
- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)desc;
@end

@interface NVMTLFence : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id)device label:(NSString *)label;
@end

@interface NVMTLSharedEvent : NSObject <MTLSharedEvent>
- (instancetype)initWithDevice:(id)device;
- (void)_notifyWaitersForValue:(uint64_t)val;
@end

@interface NVMTLComputeCommandEncoder : _MTLCommandEncoder
- (instancetype)initWithCommandBufferObj:(id)cbObj
                                 device:(id)devObj
                                backend:(std::shared_ptr<NvMtlCommandBuffer>)cb;
- (void)setComputePipelineState:(NVMTLComputePipelineState *)state;
- (void)setBuffer:(NVMTLBuffer *)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)endEncoding;
@end

@interface NVMTLRenderCommandEncoder : _MTLCommandEncoder
- (instancetype)initWithCommandBufferObj:(id)cbObj
                                 device:(id)devObj
                                 backend:(std::shared_ptr<NvMtlCommandBuffer>)cb
                                colorTex:(NVMTLTexture *)tex
                                depthTex:(NVMTLTexture *)depthTex
                              resolveTex:(NVMTLTexture *)resolveTex
                              loadAction:(MTLLoadAction)loadAction
                              clearColor:(MTLClearColor)clearColor
                              clearDepth:(double)clearDepth
                            clearStencil:(uint32_t)clearStencil;
- (void)setRenderPipelineState:(NVMTLRenderPipelineState *)state;
- (void)setViewport:(MTLViewport)viewport;
- (void)setScissorRect:(MTLScissorRect)rect;
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount;
- (void)endEncoding;
@end

@interface NVMTLBlitCommandEncoder : _MTLCommandEncoder
- (instancetype)initWithCommandBufferObj:(id)cbObj backend:(std::shared_ptr<NvMtlCommandBuffer>)cb;
- (void)copyFromBuffer:(NVMTLBuffer *)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(NVMTLBuffer *)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size;
- (void)copyFromTexture:(NVMTLTexture *)src
            sourceSlice:(NSUInteger)slice
            sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin
             sourceSize:(MTLSize)size
               toBuffer:(NVMTLBuffer *)dst
      destinationOffset:(NSUInteger)dstOffset
 destinationBytesPerRow:(NSUInteger)bytesPerRow
destinationBytesPerImage:(NSUInteger)bytesPerImage;
- (void)endEncoding;
@end

@interface NVMTLCommandBuffer : _MTLCommandBuffer
- (instancetype)initWithQueue:(id)queue
           retainedReferences:(BOOL)retained
                      backend:(std::shared_ptr<NvMtlCommandBuffer>)cb;
- (NVMTLComputeCommandEncoder *)computeCommandEncoder;
- (NVMTLRenderCommandEncoder *)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc;
- (NVMTLBlitCommandEncoder *)blitCommandEncoder;
- (void)commit;
- (void)waitUntilCompleted;
@end

@interface NVMTLCommandQueue : _MTLCommandQueue
- (instancetype)initWithDevice:(id)device
                    descriptor:(MTLCommandQueueDescriptor *)descriptor
                       backend:(std::shared_ptr<NvMtlCommandQueue>)q;
- (NVMTLCommandBuffer *)commandBuffer;
@end

@interface NVMTLDevice : _MTLDevice
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
- (void)_setAcceleratorService:(id)service;
- (uint32_t)acceleratorPort;
- (NSUInteger)featureProfile;
- (NSUInteger)maxBufferLength;
- (NSString *)name;
- (NVMTLCommandQueue *)newCommandQueue;
- (NVMTLBuffer *)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (NVMTLTexture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc;
- (NVMTLLibrary *)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error;
- (NVMTLComputePipelineState *)newComputePipelineStateWithFunction:(NVMTLFunction *)fn error:(NSError **)error;
- (NVMTLRenderPipelineState *)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc error:(NSError **)error;
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily;
- (std::shared_ptr<NvMtlDevice>)backend;
@end

@implementation NVMTLBuffer {
    __weak id _device;
    std::shared_ptr<NvMtlBuffer> _buf;
    MTLResourceOptions _options;
    NSUInteger _protectionOptions;
}
+ (void)initialize {
    if (self == [NVMTLBuffer class]) {
        addProtocols(self, "MTLBuffer", "MTLBufferSPI", "MTLResourceSPI");
    }
}
- (instancetype)initWithDevice:(id)device
                       backend:(std::shared_ptr<NvMtlBuffer>)buf
                       options:(MTLResourceOptions)options {
    if ((self = [super init])) {
        _device = device;
        _buf = std::move(buf);
        _options = options;
    }
    return self;
}
- (void *)contents { return _buf ? _buf->contents() : nullptr; }
- (NSUInteger)length { return _buf ? _buf->length() : 0; }
- (NSUInteger)allocatedSize { return _buf ? _buf->length() : 0; }
- (id<MTLDevice>)device { return _device; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLResourceOptions)unfilteredResourceOptions { return _options; }
- (MTLStorageMode)storageMode { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(NSUInteger)opts { _protectionOptions = opts; }
- (pid_t)responsibleProcess { return 0; }
- (void)setResponsibleProcess:(pid_t)pid { (void)pid; }
- (BOOL)doesAliasResource:(id<MTLResource>)resource { (void)resource; return NO; }
- (BOOL)doesAliasAllResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)doesAliasAnyResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (BOOL)isPurgeable { return NO; }
- (BOOL)isComplete { return YES; }
- (BOOL)isWriteComplete { return YES; }
- (void)waitUntilComplete {}
- (uint64_t)gpuAddress { return reinterpret_cast<uint64_t>(self); }
- (uint64_t)gpuHandle { return reinterpret_cast<uint64_t>(self); }
- (uint64_t)allocationID { return reinterpret_cast<uint64_t>(self); }
- (void)didModifyRange:(NSRange)range { (void)range; }
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}
- (IOSurfaceRef)iosurface { return nullptr; }
- (id<MTLBuffer>)newRemoteBufferViewForDevice:(id<MTLDevice>)device { (void)device; return nil; }
- (id<MTLBuffer>)remoteStorageBuffer { return nil; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow {
    return [self newLinearTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow bytesPerImage:0];
}
- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                         offset:(NSUInteger)offset
                                    bytesPerRow:(NSUInteger)bytesPerRow {
    return [self newLinearTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow bytesPerImage:0];
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow {
    return [self newLinearTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow bytesPerImage:0];
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow
                                   bytesPerImage:(NSUInteger)bytesPerImage {
    (void)bytesPerImage;
    if (!_device || !desc) return nil;
    id<MTLTexture> tex = [_device newTextureWithDescriptor:desc];
    if (tex && _buf && _buf->contents()) {
        size_t w = static_cast<size_t>(desc.width);
        size_t h = static_cast<size_t>(desc.height);
        size_t bpp = bytesPerPixelForMtlFormat(desc.pixelFormat);
        size_t effBpr = bytesPerRow ? static_cast<size_t>(bytesPerRow) : (w * bpp);
        if (w > 0 && h > 0 && offset < _buf->length()) {
            size_t avail = _buf->length() - offset;
            if (effBpr > 0 && avail >= effBpr * (h - 1U) + w * bpp) {
                const uint8_t *src = static_cast<const uint8_t *>(_buf->contents()) + offset;
                [tex replaceRegion:MTLRegionMake2D(0, 0, w, h)
                       mipmapLevel:0
                             slice:0
                         withBytes:src
                       bytesPerRow:effBpr
                     bytesPerImage:0];
            }
        }
    }
    return tex;
}
- (std::shared_ptr<NvMtlBuffer>)backend { return _buf; }
@end

static VkFormat toVkAnyPixelFormat(MTLPixelFormat fmt);

static VkImageViewType toVkImageViewType(MTLTextureType t) {
    switch (t) {
    case MTLTextureType2DArray:   return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case MTLTextureTypeCube:      return VK_IMAGE_VIEW_TYPE_CUBE;
    case MTLTextureTypeCubeArray: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case MTLTextureType1D:        return VK_IMAGE_VIEW_TYPE_1D;
    case MTLTextureType1DArray:   return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case MTLTextureType3D:        return VK_IMAGE_VIEW_TYPE_3D;
    default:                      return VK_IMAGE_VIEW_TYPE_2D;
    }
}

@implementation NVMTLTexture {
    __weak id _device;
    __weak id<MTLTexture> _parentTexture;
    std::shared_ptr<NvMtlTexture> _tex;
    IOSurfaceRef _ioSurface;
    NSUInteger _ioPlane;
    MTLPixelFormat _pixelFormat;
    MTLTextureUsage _usage;
    MTLTextureType _textureType;
    NSUInteger _protectionOptions;
}
+ (void)initialize {
    if (self == [NVMTLTexture class]) {
        addProtocols(self, "MTLTexture", "MTLTextureSPI", "MTLResourceSPI");
    }
}
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlTexture>)tex {
    return [self initWithDevice:device
                        backend:std::move(tex)
                      iosurface:nullptr
                          plane:0
                         format:MTLPixelFormatRGBA8Unorm
                          usage:(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead)
                    textureType:MTLTextureType2D
                         parent:nil];
}
- (instancetype)initWithDevice:(id)device
                       backend:(std::shared_ptr<NvMtlTexture>)tex
                     iosurface:(IOSurfaceRef)surface
                         plane:(NSUInteger)plane
                        format:(MTLPixelFormat)pixelFormat
                         usage:(MTLTextureUsage)usage {
    return [self initWithDevice:device
                        backend:std::move(tex)
                      iosurface:surface
                          plane:plane
                         format:pixelFormat
                          usage:usage
                    textureType:MTLTextureType2D
                         parent:nil];
}
- (instancetype)initWithDevice:(id)device
                       backend:(std::shared_ptr<NvMtlTexture>)tex
                     iosurface:(IOSurfaceRef)surface
                         plane:(NSUInteger)plane
                        format:(MTLPixelFormat)pixelFormat
                         usage:(MTLTextureUsage)usage
                   textureType:(MTLTextureType)textureType
                        parent:(id<MTLTexture>)parent {
    if ((self = [super init])) {
        _device = device;
        _parentTexture = parent;
        _tex = std::move(tex);
        _ioSurface = surface ? (IOSurfaceRef)CFRetain(surface) : nullptr;
        _ioPlane = plane;
        _pixelFormat = pixelFormat;
        _usage = usage;
        _textureType = textureType;
    }
    return self;
}
- (void)dealloc {
    if (_ioSurface) {
        CFRelease(_ioSurface);
        _ioSurface = nullptr;
    }
}
- (IOSurfaceRef)iosurface { return _ioSurface; }
- (NSUInteger)iosurfacePlane { return _ioPlane; }
- (NSUInteger)width { return _tex ? _tex->width() : 0; }
- (NSUInteger)height { return _tex ? _tex->height() : 0; }
- (NSUInteger)depth { return 1; }
- (NSUInteger)mipmapLevelCount { return _tex ? _tex->mipLevels() : 1; }
- (NSUInteger)sampleCount { return _tex ? _tex->sampleCount() : 1; }
- (NSUInteger)arrayLength {
    if (!_tex) return 1;
    uint32_t layers = _tex->arrayLayers();
    if (_tex->isCube()) return std::max<uint32_t>(1U, layers / 6U);
    return std::max<uint32_t>(1U, layers);
}
- (NSUInteger)numFaces { return (_tex && _tex->isCube()) ? 6 : 1; }
- (MTLTextureType)textureType {
    if (_textureType != 0) return _textureType;
    if (_tex) {
        if (_tex->isCube()) return (_tex->arrayLayers() > 6U) ? MTLTextureTypeCubeArray : MTLTextureTypeCube;
        if (_tex->arrayLayers() > 1U) return MTLTextureType2DArray;
    }
    return MTLTextureType2D;
}
- (MTLPixelFormat)pixelFormat {
    if (_pixelFormat != MTLPixelFormatInvalid) return _pixelFormat;
    if (!_tex) return MTLPixelFormatBGRA8Unorm;
    switch (_tex->vkFormat()) {
    case VK_FORMAT_B8G8R8A8_UNORM:           return MTLPixelFormatBGRA8Unorm;
    case VK_FORMAT_B8G8R8A8_SRGB:            return MTLPixelFormatBGRA8Unorm_sRGB;
    case VK_FORMAT_R8G8B8A8_SRGB:            return MTLPixelFormatRGBA8Unorm_sRGB;
    case VK_FORMAT_R8_UNORM:                 return MTLPixelFormatR8Unorm;
    case VK_FORMAT_R8G8_UNORM:               return MTLPixelFormatRG8Unorm;
    case VK_FORMAT_R16_UNORM:                return MTLPixelFormatR16Unorm;
    case VK_FORMAT_R16G16_UNORM:             return MTLPixelFormatRG16Unorm;
    case VK_FORMAT_R16G16B16A16_UNORM:       return MTLPixelFormatRGBA16Unorm;
    case VK_FORMAT_R16_SFLOAT:               return MTLPixelFormatR16Float;
    case VK_FORMAT_R16G16_SFLOAT:            return MTLPixelFormatRG16Float;
    case VK_FORMAT_R16G16B16A16_SFLOAT:      return MTLPixelFormatRGBA16Float;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return MTLPixelFormatRGB10A2Unorm;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return MTLPixelFormatBGR10A2Unorm;
    case VK_FORMAT_R32_SFLOAT:               return MTLPixelFormatR32Float;
    case VK_FORMAT_R32G32_SFLOAT:            return MTLPixelFormatRG32Float;
    case VK_FORMAT_R32G32B32A32_SFLOAT:      return MTLPixelFormatRGBA32Float;
    default:                                 return MTLPixelFormatRGBA8Unorm;
    }
}
- (MTLTextureUsage)usage { return _usage; }
- (MTLTextureSwizzleChannels)swizzle {
    return MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
                                         MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
}
- (uint32_t)swizzleKey { return 0; }
- (NSUInteger)rotation { return 0; }
- (NSUInteger)tailSizeInBytes { return 0; }
- (NSUInteger)firstMipmapInTail { return 0; }
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)device { (void)device; return nil; }
- (MTLSharedTextureHandle *)newSharedTextureHandle { return nil; }
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)isShareable { return _ioSurface != nullptr; }
- (BOOL)isDrawable { return NO; }
- (BOOL)isCompressed { return NO; }
- (BOOL)isSparse { return NO; }
- (BOOL)allowGPUOptimizedContents { return YES; }
- (id<MTLTexture>)parentTexture { return _parentTexture; }
- (NSUInteger)parentRelativeLevel { return _tex ? _tex->baseMipLevel() : 0; }
- (NSUInteger)parentRelativeSlice { return _tex ? _tex->baseArrayLayer() : 0; }
- (id<MTLResource>)rootResource { return _parentTexture ? (id<MTLResource>)_parentTexture : (id<MTLResource>)self; }
- (id<MTLBuffer>)buffer { return nil; }
- (NSUInteger)bufferOffset { return 0; }
- (NSUInteger)bufferBytesPerRow { return 0; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModePrivate; }
- (MTLResourceOptions)unfilteredResourceOptions { return MTLResourceStorageModePrivate; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (NSUInteger)allocatedSize { return static_cast<NSUInteger>([self width]) * [self height] * 4U; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(NSUInteger)opts { _protectionOptions = opts; }
- (pid_t)responsibleProcess { return 0; }
- (void)setResponsibleProcess:(pid_t)pid { (void)pid; }
- (BOOL)doesAliasResource:(id<MTLResource>)resource { (void)resource; return NO; }
- (BOOL)doesAliasAllResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)doesAliasAnyResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (BOOL)isPurgeable { return NO; }
- (BOOL)isComplete { return YES; }
- (BOOL)isWriteComplete { return YES; }
- (void)waitUntilComplete {}
- (uint64_t)gpuHandle { return reinterpret_cast<uint64_t>(self); }
- (uint64_t)allocationID { return reinterpret_cast<uint64_t>(self); }
- (MTLResourceID)gpuResourceID { return MTLResourceID{reinterpret_cast<uint64_t>(self)}; }
- (id<MTLDevice>)device { return _device; }
- (void)didModifyData {}
- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
           slice:(NSUInteger)slice {
    (void)bytesPerImage; (void)level; (void)slice;
    if (!pixelBytes) return;
    size_t bpp = bytesPerPixelForMtlFormat([self pixelFormat]);
    if (_ioSurface) {
        if (IOSurfaceLock(_ioSurface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
            const uint8_t *src = static_cast<const uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_ioSurface, _ioPlane));
            size_t srcStride = IOSurfaceGetBytesPerRowOfPlane(_ioSurface, _ioPlane);
            size_t copyBytes = region.size.width * bpp;
            if (src) {
                for (NSUInteger y = 0; y < region.size.height; ++y) {
                    std::memcpy(static_cast<uint8_t *>(pixelBytes) + y * bytesPerRow,
                                src + (region.origin.y + y) * srcStride + region.origin.x * bpp,
                                copyBytes);
                }
            }
            IOSurfaceUnlock(_ioSurface, kIOSurfaceLockReadOnly, nullptr);
        }
        return;
    }
    auto vkDev = _device ? [(NVMTLDevice *)_device backend] : nullptr;
    if (!vkDev || !_tex || region.size.width == 0 || region.size.height == 0) return;
    size_t copyBytes = region.size.width * bpp;
    auto staging = vkDev->newBuffer(copyBytes * region.size.height);
    auto q = vkDev->newCommandQueue();
    auto cb = q ? q->createCommandBuffer() : nullptr;
    if (!staging || !cb) return;
    cb->encodeBlitTextureToBuffer(_tex, staging, 0,
                                  static_cast<uint32_t>(region.origin.x), static_cast<uint32_t>(region.origin.y),
                                  static_cast<uint32_t>(region.size.width), static_cast<uint32_t>(region.size.height),
                                  static_cast<uint32_t>(level), static_cast<uint32_t>(slice),
                                  static_cast<uint32_t>(region.size.width));
    if (cb->commitAndWait() && staging->contents()) {
        const uint8_t *src = static_cast<const uint8_t *>(staging->contents());
        for (NSUInteger y = 0; y < region.size.height; ++y) {
            std::memcpy(static_cast<uint8_t *>(pixelBytes) + y * bytesPerRow, src + y * copyBytes, copyBytes);
        }
    }
}
- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage {
    (void)level; (void)slice; (void)bytesPerImage;
    if (!pixelBytes) return;
    size_t bpp = bytesPerPixelForMtlFormat([self pixelFormat]);
    if (_ioSurface) {
        if (IOSurfaceLock(_ioSurface, 0, nullptr) == kIOReturnSuccess) {
            uint8_t *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_ioSurface, _ioPlane));
            size_t dstStride = IOSurfaceGetBytesPerRowOfPlane(_ioSurface, _ioPlane);
            size_t copyBytes = region.size.width * bpp;
            if (dst) {
                for (NSUInteger y = 0; y < region.size.height; ++y) {
                    std::memcpy(dst + (region.origin.y + y) * dstStride + region.origin.x * bpp,
                                static_cast<const uint8_t *>(pixelBytes) + y * bytesPerRow,
                                copyBytes);
                }
            }
            IOSurfaceUnlock(_ioSurface, 0, nullptr);
        }
        if (_tex) {
            _tex->markIoDirty();
        }
        return;
    }
    auto vkDev = _device ? [(NVMTLDevice *)_device backend] : nullptr;
    if (!vkDev || !_tex || region.size.width == 0 || region.size.height == 0) return;
    size_t copyBytes = region.size.width * bpp;
    auto staging = vkDev->newBuffer(copyBytes * region.size.height);
    auto q = vkDev->newCommandQueue();
    auto cb = q ? q->createCommandBuffer() : nullptr;
    if (!staging || !staging->contents() || !cb) return;
    uint8_t *dst = static_cast<uint8_t *>(staging->contents());
    for (NSUInteger y = 0; y < region.size.height; ++y) {
        std::memcpy(dst + y * copyBytes, static_cast<const uint8_t *>(pixelBytes) + y * bytesPerRow, copyBytes);
    }
    cb->encodeBlitBufferToTexture(staging, 0, static_cast<uint32_t>(region.size.width), _tex,
                                  static_cast<uint32_t>(region.origin.x), static_cast<uint32_t>(region.origin.y),
                                  static_cast<uint32_t>(region.size.width), static_cast<uint32_t>(region.size.height),
                                  static_cast<uint32_t>(level), static_cast<uint32_t>(slice));
    cb->commitAndWait();
}
- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat {
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:[self textureType]
                                        levels:NSMakeRange(0, [self mipmapLevelCount])
                                        slices:NSMakeRange(0, _tex ? _tex->arrayLayers() : 1)];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange {
    auto vkDev = _device ? [(NVMTLDevice *)_device backend] : nullptr;
    if (vkDev && _tex) {
        auto viewTex = vkDev->newTextureView(_tex,
                                             toVkAnyPixelFormat(pixelFormat),
                                             toVkImageViewType(textureType),
                                             static_cast<uint32_t>(levelRange.location),
                                             static_cast<uint32_t>(levelRange.length),
                                             static_cast<uint32_t>(sliceRange.location),
                                             static_cast<uint32_t>(sliceRange.length));
        if (viewTex) {
            return (id<MTLTexture>)[[NVMTLTexture alloc] initWithDevice:_device
                                                                backend:std::move(viewTex)
                                                              iosurface:_ioSurface
                                                                  plane:_ioPlane
                                                                 format:pixelFormat
                                                                  usage:_usage
                                                            textureType:textureType
                                                                 parent:(id<MTLTexture>)self];
        }
    }
    return (id<MTLTexture>)[[NVMTLTexture alloc] initWithDevice:_device
                                                        backend:_tex
                                                      iosurface:_ioSurface
                                                          plane:_ioPlane
                                                         format:pixelFormat
                                                          usage:_usage
                                                    textureType:textureType
                                                         parent:(id<MTLTexture>)self];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle {
    (void)swizzle;
    return [self newTextureViewWithPixelFormat:pixelFormat textureType:textureType levels:levelRange slices:sliceRange];
}
- (std::shared_ptr<NvMtlTexture>)backend { return _tex; }
@end

@implementation NVMTLFunction {
    __weak id _device;
    std::shared_ptr<NvMtlFunction> _fn;
    uint8_t _bitCodeHash[32];
}
+ (void)initialize {
    if (self == [NVMTLFunction class]) {
        addProtocols(self, "MTLFunction", "MTLFunctionSPI");
    }
}
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlFunction>)fn {
    if ((self = [super init])) {
        _device = device;
        _fn = std::move(fn);
        std::memset(_bitCodeHash, 0, sizeof(_bitCodeHash));
        if (_fn) {
            uint64_t h = 14695981039346656037ULL;
            for (unsigned char c : _fn->name()) {
                h ^= c;
                h *= 1099511628211ULL;
            }
            std::memcpy(_bitCodeHash, &h, sizeof(h));
        }
    }
    return self;
}
- (NSString *)name { return _fn ? [NSString stringWithUTF8String:_fn->name().c_str()] : @""; }
static size_t bytesPerMtlDataType(MTLDataType dt) {
    switch (dt) {
    case MTLDataTypeBool:
    case MTLDataTypeChar:
    case MTLDataTypeUChar:
        return 1U;
    case MTLDataTypeHalf:
    case MTLDataTypeShort:
    case MTLDataTypeUShort:
        return 2U;
    case MTLDataTypeFloat2:
    case MTLDataTypeInt2:
    case MTLDataTypeUInt2:
        return 8U;
    case MTLDataTypeFloat3:
    case MTLDataTypeInt3:
    case MTLDataTypeUInt3:
        return 12U;
    case MTLDataTypeFloat4:
    case MTLDataTypeInt4:
    case MTLDataTypeUInt4:
        return 16U;
    default:
        return 4U;
    }
}

static std::vector<NvAirFuncConstValue> extractFuncConstants(MTLFunctionConstantValues *cv) {
    std::vector<NvAirFuncConstValue> out;
    if (!cv) return out;
    SEL selIdx = NSSelectorFromString(@"newIndexedConstantArray");
    if ([cv respondsToSelector:selIdx]) {
        NSArray *arr = ((id (*)(id, SEL))objc_msgSend)(cv, selIdx);
        for (id item in arr) {
            if (![item respondsToSelector:@selector(index)] ||
                ![item respondsToSelector:@selector(dataType)] ||
                ![item respondsToSelector:@selector(data)]) {
                continue;
            }
            NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(item, @selector(index));
            MTLDataType dt = ((MTLDataType (*)(id, SEL))objc_msgSend)(item, @selector(dataType));
            const void *ptr = ((const void *(*)(id, SEL))objc_msgSend)(item, @selector(data));
            if (!ptr) continue;
            size_t sz = bytesPerMtlDataType(dt);
            NvAirFuncConstValue fc;
            fc.byName   = false;
            fc.index    = static_cast<uint32_t>(idx);
            fc.dataType = static_cast<uint32_t>(dt);
            const uint8_t *bp = static_cast<const uint8_t *>(ptr);
            fc.bytes.assign(bp, bp + sz);
            out.push_back(std::move(fc));
        }
    }
    SEL selNam = NSSelectorFromString(@"newNamedConstantArray");
    if ([cv respondsToSelector:selNam]) {
        NSArray *arr = ((id (*)(id, SEL))objc_msgSend)(cv, selNam);
        for (id item in arr) {
            if (![item respondsToSelector:@selector(name)] ||
                ![item respondsToSelector:@selector(dataType)] ||
                ![item respondsToSelector:@selector(data)]) {
                continue;
            }
            NSString *nm = ((NSString *(*)(id, SEL))objc_msgSend)(item, @selector(name));
            MTLDataType dt = ((MTLDataType (*)(id, SEL))objc_msgSend)(item, @selector(dataType));
            const void *ptr = ((const void *(*)(id, SEL))objc_msgSend)(item, @selector(data));
            if (!nm || !ptr) continue;
            size_t sz = bytesPerMtlDataType(dt);
            NvAirFuncConstValue fc;
            fc.byName   = true;
            fc.name     = [nm UTF8String];
            fc.dataType = static_cast<uint32_t>(dt);
            const uint8_t *bp = static_cast<const uint8_t *>(ptr);
            fc.bytes.assign(bp, bp + sz);
            out.push_back(std::move(fc));
        }
    }
    return out;
}

- (MTLFunctionType)functionType {
    if (!_fn) return MTLFunctionTypeKernel;
    switch (_fn->stage()) {
    case NvAirStage::Vertex:     return MTLFunctionTypeVertex;
    case NvAirStage::Fragment:   return MTLFunctionTypeFragment;
    case NvAirStage::Visible:
    case NvAirStage::Stitchable: return MTLFunctionTypeVisible;
    default:                     return MTLFunctionTypeKernel;
    }
}
- (id<MTLDevice>)device { return _device; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return @[]; }
- (NSArray<MTLAttribute *> *)stageInputAttributes { return @[]; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return @{}; }
- (MTLFunctionOptions)options { return MTLFunctionOptionNone; }
- (const void *)bitCodeHash { return _bitCodeHash; }
- (const void *)functionConstantSpecializationHash { return _bitCodeHash; }
- (uint64_t)bitCodeOffset { return 0ULL; }
- (NSUInteger)bitCodeFileSize { return 0U; }
- (uint32_t)requiredLLVMVersion { return 0U; }
- (void *)libraryData { return nullptr; }
- (id)vendorPrivate { return nil; }
- (void)setVendorPrivate:(id)vp { (void)vp; }
- (NSData *)bitcodeData { return nil; }
- (NSString *)filePath { return nil; }
- (NSString *)unpackedFilePath { return nil; }
- (NSInteger)lineNumber { return 0; }
- (id)returnType { return nil; }
- (NSArray *)arguments { return @[]; }
- (NSArray *)bindings { return @[]; }
- (NSArray *)importedSymbols { return @[]; }
- (NSArray *)importedLibraries { return @[]; }
- (NSArray *)relocations { return @[]; }
- (void)setRelocations:(NSArray *)relocs { (void)relocs; }
- (id)functionHandle { return nil; }
- (id)debugInstrumentationData { return nil; }
- (NSUInteger)renderTargetArrayIndexType { return 0; }
- (std::shared_ptr<NvMtlFunction>)backend { return _fn; }
@end

@implementation NVMTLLibrary {
    __weak id _device;
    std::shared_ptr<NvMtlLibrary> _lib;
}
+ (void)initialize {
    if (self == [NVMTLLibrary class]) {
        addProtocols(self, "MTLLibrary", "MTLLibrarySPI");
    }
}
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlLibrary>)lib {
    if ((self = [super init])) { _device = device; _lib = std::move(lib); }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }
- (NSArray<NSString *> *)functionNames {
    if (!_lib) return @[];
    std::vector<std::string> names = _lib->functionNames();
    NSMutableArray<NSString *> *arr = [NSMutableArray arrayWithCapacity:names.size()];
    for (const auto &n : names) {
        [arr addObject:[NSString stringWithUTF8String:n.c_str()]];
    }
    return arr;
}
- (NSArray<NSString *> *)externFunctionNames { return [self functionNames]; }
- (NSData *)bitcodeData { return nil; }
- (NSString *)libraryIdentifier { return nil; }
- (NSString *)overrideTriple { return nil; }
- (void)setOverrideTriple:(NSString *)triple { (void)triple; }
- (BOOL)shaderValidationEnabled { return NO; }
- (void)setShaderValidationEnabled:(BOOL)enabled { (void)enabled; }
- (id)newExternFunctionWithName:(NSString *)name { return [self newFunctionWithName:name]; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
                        constantValues:(MTLFunctionConstantValues *)constantValues
                         functionCache:(id)cache
                                 error:(NSError **)error {
    (void)cache;
    return [self newFunctionWithName:functionName constantValues:constantValues error:error];
}
- (id)newFunctionWithName:(NSString *)functionName {
    return [self newFunctionWithName:functionName constantValues:nil error:nil];
}
- (void)newFunctionWithName:(NSString *)functionName
             constantValues:(MTLFunctionConstantValues *)constantValues
          completionHandler:(void (^)(id<MTLFunction>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithName:functionName constantValues:constantValues error:&err];
    if (completionHandler) {
        completionHandler(fn, err);
    }
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName
                        constantValues:(MTLFunctionConstantValues *)constantValues
                                 error:(NSError **)error {
    if (!_lib || !functionName) return nil;
    std::vector<NvAirFuncConstValue> fcs = extractFuncConstants(constantValues);
    std::string errStr;
    auto fn = _lib->functionWithName([functionName UTF8String], fcs, &errStr);
    if (!fn && error && !errStr.empty()) {
        *error = [NSError errorWithDomain:@"NVPascalMTL" code:-1
                                 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:errStr.c_str()]}];
    }
    return fn ? (id<MTLFunction>)[[NVMTLFunction alloc] initWithDevice:_device backend:std::move(fn)] : nil;
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor
                                       error:(NSError **)error {
    if (!descriptor || !descriptor.name) return nil;
    return [self newFunctionWithName:descriptor.name constantValues:descriptor.constantValues error:error];
}
@end

@implementation NVMTLComputePipelineState {
    __weak id _device;
    std::shared_ptr<NvMtlComputePipeline> _pipe;
}
+ (void)initialize {
    if (self == [NVMTLComputePipelineState class]) {
        addProtocols(self, "MTLComputePipelineState", "MTLComputePipelineStateSPI");
    }
}
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlComputePipeline>)pipe {
    if ((self = [super init])) { _device = device; _pipe = std::move(pipe); }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return nil; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (NSUInteger)allocatedSize { return 4096; }
- (uint32_t)getComputeKernelTelemetryID { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{reinterpret_cast<uint64_t>(self)}; }
- (uint64_t)gpuHandle { return reinterpret_cast<uint64_t>(self); }
- (uint64_t)uniqueIdentifier { return reinterpret_cast<uint64_t>(self); }
- (std::shared_ptr<NvMtlComputePipeline>)backend { return _pipe; }
@end

@implementation NVMTLRenderPipelineState {
    __weak id _device;
    std::shared_ptr<NvMtlRenderPipeline> _pipe;
}
+ (void)initialize {
    if (self == [NVMTLRenderPipelineState class]) {
        addProtocols(self, "MTLRenderPipelineState", "MTLRenderPipelineStateSPI");
    }
}
- (instancetype)initWithDevice:(id)device backend:(std::shared_ptr<NvMtlRenderPipeline>)pipe {
    if ((self = [super init])) { _device = device; _pipe = std::move(pipe); }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return nil; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)allocatedSize { return 4096; }
- (uint32_t)getVertexShaderTelemetryID { return 0; }
- (uint32_t)getFragmentShaderTelemetryID { return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{reinterpret_cast<uint64_t>(self)}; }
- (uint64_t)gpuHandle { return reinterpret_cast<uint64_t>(self); }
- (uint64_t)uniqueIdentifier { return reinterpret_cast<uint64_t>(self); }
- (std::shared_ptr<NvMtlRenderPipeline>)backend { return _pipe; }
@end

@implementation NVMTLSamplerState {
    __weak id _device;
    NSString *_label;
    std::shared_ptr<NvMtlSampler> _sampler;
}
+ (void)initialize {
    if (self == [NVMTLSamplerState class]) {
        addProtocols(self, "MTLSamplerState");
    }
}
- (instancetype)initWithDevice:(id)device label:(NSString *)label backend:(std::shared_ptr<NvMtlSampler>)smp {
    if ((self = [super init])) {
        _device  = device;
        _label   = [label copy];
        _sampler = std::move(smp);
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (MTLResourceID)gpuResourceID { return MTLResourceID{reinterpret_cast<uint64_t>(self)}; }
- (std::shared_ptr<NvMtlSampler>)backend { return _sampler; }
@end

@implementation NVMTLDepthStencilState {
    __weak id _device;
    NSString *_label;
    NvMtlDepthStencilStateDesc _desc;
}
+ (void)initialize {
    if (self == [NVMTLDepthStencilState class]) {
        addProtocols(self, "MTLDepthStencilState");
    }
}
- (instancetype)initWithDevice:(id)device
                         label:(NSString *)label
                          desc:(const NvMtlDepthStencilStateDesc &)desc {
    if ((self = [super init])) {
        _device = device;
        _label  = [label copy];
        _desc   = desc;
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (const NvMtlDepthStencilStateDesc &)backendDesc { return _desc; }
@end

@implementation NVMTLHeap {
    __weak NVMTLDevice *_device;
    NSUInteger _size;
    NSUInteger _usedSize;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLHazardTrackingMode _hazardTrackingMode;
    MTLHeapType _heapType;
    NSString *_label;
    std::mutex _mu;
}
+ (void)initialize {
    if (self == [NVMTLHeap class]) {
        addProtocols(self, "MTLHeap", nullptr);
    }
}
- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)desc {
    if ((self = [super init])) {
        _device = device;
        _size = desc ? desc.size : 0;
        _usedSize = 0;
        _storageMode = desc ? desc.storageMode : MTLStorageModePrivate;
        _cpuCacheMode = desc ? desc.cpuCacheMode : MTLCPUCacheModeDefaultCache;
        _hazardTrackingMode = desc ? desc.hazardTrackingMode : MTLHazardTrackingModeDefault;
        _heapType = desc ? desc.type : MTLHeapTypeAutomatic;
    }
    return self;
}
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazardTrackingMode; }
- (NSUInteger)protectionOptions { return 0; }
- (NSUInteger)allocatedSize { return _size; }
- (BOOL)isSparse { return NO; }
- (MTLResourceOptions)resourceOptions {
    return (static_cast<MTLResourceOptions>(_storageMode) << MTLResourceStorageModeShift) |
           (static_cast<MTLResourceOptions>(_cpuCacheMode) << MTLResourceCPUCacheModeShift) |
           (static_cast<MTLResourceOptions>(_hazardTrackingMode) << MTLResourceHazardTrackingModeShift);
}
- (MTLHeapType)type { return _heapType; }
- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize { std::lock_guard<std::mutex> lk(_mu); return _usedSize; }
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    std::lock_guard<std::mutex> lk(_mu);
    if (_usedSize >= _size) return 0;
    NSUInteger rem = _size - _usedSize;
    if (alignment > 1) {
        NSUInteger mask = alignment - 1;
        NSUInteger aligned = (_usedSize + mask) & ~mask;
        rem = (aligned < _size) ? (_size - aligned) : 0;
    }
    return rem;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    return (state == MTLPurgeableStateKeepCurrent) ? MTLPurgeableStateNonVolatile : state;
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    NVMTLDevice *dev = _device;
    if (!dev || length == 0) return nil;
    NSUInteger aligned = (length + 255ULL) & ~255ULL;
    {
        std::lock_guard<std::mutex> lk(_mu);
        if (_usedSize + aligned > _size) return nil;
        _usedSize += aligned;
    }
    return (id<MTLBuffer>)[dev newBufferWithLength:length options:options];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    (void)offset;
    return [self newBufferWithLength:length options:options];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor {
    NVMTLDevice *dev = _device;
    if (!dev || !descriptor) return nil;
    NSUInteger sz = descriptor.width * descriptor.height * 4ULL *
                    (descriptor.depth ? descriptor.depth : 1ULL) *
                    (descriptor.arrayLength ? descriptor.arrayLength : 1ULL);
    NSUInteger aligned = (sz + 255ULL) & ~255ULL;
    {
        std::lock_guard<std::mutex> lk(_mu);
        if (_usedSize + aligned > _size) return nil;
        _usedSize += aligned;
    }
    return (id<MTLTexture>)[dev newTextureWithDescriptor:descriptor];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset {
    (void)offset;
    return [self newTextureWithDescriptor:descriptor];
}
@end

@implementation NVMTLFence {
    __weak id _device;
}
+ (void)initialize {
    if (self == [NVMTLFence class]) {
        addProtocols(self, "MTLFence");
    }
}
- (instancetype)initWithDevice:(id)device label:(NSString *)label {
    if ((self = [super init])) {
        _device = device;
        if (label) [self setLabel:label];
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
@end

@interface _NVMTLEventWaiter : NSObject
@property (nonatomic) uint64_t targetValue;
@property (nonatomic) dispatch_queue_t queue;
@property (nonatomic, copy) MTLSharedEventNotificationBlock block;
@end
@implementation _NVMTLEventWaiter
@end

@implementation NVMTLSharedEvent {
    __weak id _device;
    NSString *_label;
    NSCondition *_cond;
    uint64_t _value;
    NSMutableArray<_NVMTLEventWaiter *> *_waiters;
}
+ (void)initialize {
    if (self == [NVMTLSharedEvent class]) {
        addProtocols(self, "MTLEvent", "MTLSharedEvent");
    }
}
- (instancetype)initWithDevice:(id)device {
    if ((self = [super init])) {
        _device  = device;
        _cond    = [[NSCondition alloc] init];
        _value   = 0;
        _waiters = [NSMutableArray array];
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label {
    [_cond lock];
    NSString *l = [_label copy];
    [_cond unlock];
    return l;
}
- (void)setLabel:(NSString *)label {
    [_cond lock];
    _label = [label copy];
    [_cond unlock];
}
- (uint64_t)signaledValue {
    [_cond lock];
    uint64_t v = _value;
    [_cond unlock];
    return v;
}
- (void)setSignaledValue:(uint64_t)signaledValue {
    NSMutableArray<_NVMTLEventWaiter *> *ready = nil;
    [_cond lock];
    if (signaledValue > _value) _value = signaledValue;
    uint64_t cur = _value;
    for (NSInteger i = static_cast<NSInteger>(_waiters.count) - 1; i >= 0; --i) {
        _NVMTLEventWaiter *w = _waiters[i];
        if (cur >= w.targetValue) {
            if (!ready) ready = [NSMutableArray array];
            [ready addObject:w];
            [_waiters removeObjectAtIndex:static_cast<NSUInteger>(i)];
        }
    }
    [_cond broadcast];
    [_cond unlock];
    for (_NVMTLEventWaiter *w in ready) {
        dispatch_queue_t q = w.queue ? w.queue : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        MTLSharedEventNotificationBlock blk = w.block;
        if (blk) {
            dispatch_async(q, ^{ blk(self, cur); });
        }
    }
}
- (void)_notifyWaitersForValue:(uint64_t)val {
    [self setSignaledValue:val];
}
- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block {
    if (!block) return;
    dispatch_queue_t q = listener ? listener.dispatchQueue : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    [_cond lock];
    uint64_t cur = _value;
    if (cur >= value) {
        [_cond unlock];
        dispatch_async(q, ^{ block(self, cur); });
        return;
    }
    _NVMTLEventWaiter *w = [[_NVMTLEventWaiter alloc] init];
    w.targetValue = value;
    w.queue       = q;
    w.block       = block;
    [_waiters addObject:w];
    [_cond unlock];
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
    NSDate *deadline = (milliseconds == UINT64_MAX)
                           ? [NSDate distantFuture]
                           : [NSDate dateWithTimeIntervalSinceNow:static_cast<double>(milliseconds) / 1000.0];
    [_cond lock];
    while (_value < value) {
        if (![_cond waitUntilDate:deadline]) break;
    }
    BOOL ok = (_value >= value);
    [_cond unlock];
    return ok;
}
- (MTLSharedEventHandle *)newSharedEventHandle { return nil; }
@end

@implementation NVMTLComputeCommandEncoder {
    __weak id _device;
    std::shared_ptr<NvMtlCommandBuffer> _cb;
    std::shared_ptr<NvMtlComputePipeline> _pipe;
    NvMtlStageResources _res;
}
+ (void)initialize {
    if (self == [NVMTLComputeCommandEncoder class]) {
        addProtocols(self, "MTLComputeCommandEncoder");
    }
}
- (instancetype)initWithCommandBufferObj:(id)cbObj
                                 device:(id)devObj
                                backend:(std::shared_ptr<NvMtlCommandBuffer>)cb {
    if ((self = [super initWithCommandBuffer:cbObj])) {
        _device = devObj;
        _cb     = std::move(cb);
    }
    return self;
}
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }
- (void)setComputePipelineState:(NVMTLComputePipelineState *)state {
    _pipe = state ? [state backend] : nullptr;
}
- (void)setBuffer:(NVMTLBuffer *)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= _res.primaryBuffers.size()) _res.primaryBuffers.resize(index + 1);
    _res.primaryBuffers[index] = {buffer ? [buffer backend] : nullptr, static_cast<size_t>(offset)};
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < _res.primaryBuffers.size()) _res.primaryBuffers[index].offset = static_cast<size_t>(offset);
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    auto vkDev = _device ? [(NVMTLDevice *)_device backend] : nullptr;
    auto b = makeTransientSlotBuffer(vkDev, _cb, bytes, static_cast<size_t>(length));
    if (b) {
        if (index >= _res.primaryBuffers.size()) _res.primaryBuffers.resize(index + 1);
        _res.primaryBuffers[index] = {std::move(b), 0};
    }
}
- (void)setTexture:(id)tex atIndex:(NSUInteger)index {
    if (index >= _res.sampledTextures.size()) _res.sampledTextures.resize(index + 1);
    _res.sampledTextures[index] = tex ? [(NVMTLTexture *)tex backend] : nullptr;
}
- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index {
    if (index >= _res.samplers.size()) _res.samplers.resize(index + 1);
    _res.samplers[index] = sampler ? [(NVMTLSamplerState *)sampler backend] : nullptr;
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { (void)length; (void)index; }
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage { (void)resource; (void)usage; }
- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage { (void)resources; (void)count; (void)usage; }
- (void)useHeap:(id<MTLHeap>)heap { (void)heap; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:(buffers ? (NVMTLBuffer *)buffers[i] : nil) offset:(offsets ? offsets[i] : 0) atIndex:(range.location + i)];
    }
}
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setTexture:(textures ? textures[i] : nil) atIndex:(range.location + i)];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index {
    (void)lodMinClamp; (void)lodMaxClamp;
    [self setSamplerState:sampler atIndex:index];
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setSamplerState:(samplers ? samplers[i] : nil) atIndex:(range.location + i)];
    }
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range {
    (void)lodMinClamps; (void)lodMaxClamps;
    [self setSamplerStates:samplers withRange:range];
}
- (void)setStageInRegion:(MTLRegion)region { (void)region; }
- (void)setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset { (void)indirectBuffer; (void)indirectBufferOffset; }
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { (void)width; (void)height; }
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)table atBufferIndex:(NSUInteger)index { (void)table; (void)index; }
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)tables withBufferRange:(NSRange)range { (void)tables; (void)range; }
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index { (void)table; (void)index; }
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)tables withBufferRange:(NSRange)range { (void)tables; (void)range; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { (void)scope; }
- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; }
- (void)updateFence:(id<MTLFence>)fence { (void)fence; }
- (void)waitForFence:(id<MTLFence>)fence { (void)fence; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange { (void)indirectCommandBuffer; (void)executionRange; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset { (void)indirectCommandBuffer; (void)indirectRangeBuffer; (void)indirectBufferOffset; }
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier { (void)sampleBuffer; (void)sampleIndex; (void)barrier; }
- (void)dispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    NSUInteger gw = (threadsPerGrid.width + threadsPerThreadgroup.width - 1) / (threadsPerThreadgroup.width ? threadsPerThreadgroup.width : 1);
    NSUInteger gh = (threadsPerGrid.height + threadsPerThreadgroup.height - 1) / (threadsPerThreadgroup.height ? threadsPerThreadgroup.height : 1);
    NSUInteger gd = (threadsPerGrid.depth + threadsPerThreadgroup.depth - 1) / (threadsPerThreadgroup.depth ? threadsPerThreadgroup.depth : 1);
    [self dispatchThreadgroups:MTLSizeMake(gw ? gw : 1, gh ? gh : 1, gd ? gd : 1) threadsPerThreadgroup:threadsPerThreadgroup];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup { (void)indirectBuffer; (void)indirectBufferOffset; (void)threadsPerThreadgroup; }
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_cb && _pipe) {
        uint32_t tx = static_cast<uint32_t>(threadsPerThreadgroup.width ? threadsPerThreadgroup.width : 64);
        uint32_t ty = static_cast<uint32_t>(threadsPerThreadgroup.height ? threadsPerThreadgroup.height : 1);
        uint32_t tz = static_cast<uint32_t>(threadsPerThreadgroup.depth ? threadsPerThreadgroup.depth : 1);
        _cb->encodeComputeDispatchEx(_pipe, _res,
                                     static_cast<uint32_t>(threadgroupsPerGrid.width ? threadgroupsPerGrid.width : 1),
                                     static_cast<uint32_t>(threadgroupsPerGrid.height ? threadgroupsPerGrid.height : 1),
                                     static_cast<uint32_t>(threadgroupsPerGrid.depth ? threadgroupsPerGrid.depth : 1),
                                     tx, ty, tz);
    }
}
- (void)endEncoding { [super endEncoding]; }
@end

@implementation NVMTLRenderCommandEncoder {
    __weak id _device;
    std::shared_ptr<NvMtlCommandBuffer> _cb;
    std::shared_ptr<NvMtlTexture> _tex;
    std::shared_ptr<NvMtlTexture> _depthTex;
    std::shared_ptr<NvMtlTexture> _resolveTex;
    std::shared_ptr<NvMtlRenderPipeline> _pipe;
    NvMtlStageResources _res;
    MTLClearColor _clearColor;
    float _clearRgba[4];
    float _clearDepth;
    uint32_t _clearStencil;
    NvMtlDepthStencilStateDesc _dsState;
    bool _hasDsState;
    uint32_t _stencilFrontRef;
    uint32_t _stencilBackRef;
    bool _loadExisting;
    bool _passBegun;
    bool _hasViewport;
    VkViewport _viewport;
    bool _hasScissor;
    VkRect2D _scissor;
}
+ (void)initialize {
    if (self == [NVMTLRenderCommandEncoder class]) {
        addProtocols(self, "MTLRenderCommandEncoder");
    }
}
- (instancetype)initWithCommandBufferObj:(id)cbObj
                                 device:(id)devObj
                                 backend:(std::shared_ptr<NvMtlCommandBuffer>)cb
                                colorTex:(NVMTLTexture *)tex
                                depthTex:(NVMTLTexture *)depthTex
                              resolveTex:(NVMTLTexture *)resolveTex
                              loadAction:(MTLLoadAction)loadAction
                              clearColor:(MTLClearColor)clearColor
                              clearDepth:(double)clearDepth
                            clearStencil:(uint32_t)clearStencil {
    if ((self = [super initWithCommandBuffer:cbObj])) {
        _device       = devObj;
        _cb           = std::move(cb);
        _tex          = tex ? [tex backend] : nullptr;
        _depthTex     = depthTex ? [depthTex backend] : nullptr;
        _resolveTex   = resolveTex ? [resolveTex backend] : nullptr;
        _clearColor   = clearColor;
        _clearRgba[0] = static_cast<float>(clearColor.red);
        _clearRgba[1] = static_cast<float>(clearColor.green);
        _clearRgba[2] = static_cast<float>(clearColor.blue);
        _clearRgba[3] = static_cast<float>(clearColor.alpha);
        _clearDepth   = static_cast<float>(clearDepth);
        _clearStencil = clearStencil;
        _loadExisting = (loadAction == MTLLoadActionLoad);
        _hasDsState   = false;
        _passBegun    = false;
        _hasViewport  = false;
        _hasScissor   = false;
    }
    return self;
}
- (void)ensurePassBegun {
    if (_passBegun || !_cb || !_pipe || !_tex) return;
    if (_cb->beginRenderPass(_pipe, _tex, _loadExisting, _clearRgba,
                             _hasViewport ? &_viewport : nullptr,
                             _hasScissor ? &_scissor : nullptr, &_res,
                             _depthTex, _resolveTex, _clearDepth, _clearStencil)) {
        _passBegun = true;
    }
}
- (void)setRenderPipelineState:(NVMTLRenderPipelineState *)state {
    _pipe = state ? [state backend] : nullptr;
}
- (void)setViewport:(MTLViewport)vp {
    _viewport = {static_cast<float>(vp.originX), static_cast<float>(vp.originY),
                 static_cast<float>(vp.width), static_cast<float>(vp.height),
                 static_cast<float>(vp.znear), static_cast<float>(vp.zfar)};
    _hasViewport = true;
    if (_passBegun && _cb) _cb->setViewportDynamic(_viewport);
}
- (void)setScissorRect:(MTLScissorRect)rect {
    _scissor = {{static_cast<int32_t>(rect.x), static_cast<int32_t>(rect.y)},
                {static_cast<uint32_t>(rect.width), static_cast<uint32_t>(rect.height)}};
    _hasScissor = true;
    if (_passBegun && _cb) _cb->setScissorDynamic(_scissor);
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount {
    [self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount instanceCount:1 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount instanceCount:(NSUInteger)instanceCount {
    [self drawPrimitives:primitiveType vertexStart:vertexStart vertexCount:vertexCount instanceCount:instanceCount baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType vertexStart:(NSUInteger)vertexStart vertexCount:(NSUInteger)vertexCount instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance {
    (void)primitiveType;
    [self ensurePassBegun];
    if (_passBegun && _cb && _pipe) {
        _cb->drawPrimitivesInPass(_pipe, _res, static_cast<uint32_t>(vertexCount),
                                  static_cast<uint32_t>(vertexStart),
                                  static_cast<uint32_t>(instanceCount ? instanceCount : 1),
                                  static_cast<uint32_t>(baseInstance),
                                  _hasDsState ? &_dsState : nullptr,
                                  _stencilFrontRef, _stencilBackRef);
    }
}
- (void)drawPrimitives:(MTLPrimitiveType)primitiveType indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset { (void)primitiveType; (void)indirectBuffer; (void)indirectBufferOffset; }
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType indexBuffer:indexBuffer indexBufferOffset:indexBufferOffset instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:primitiveType indexCount:indexCount indexType:indexType indexBuffer:indexBuffer indexBufferOffset:indexBufferOffset instanceCount:instanceCount baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance {
    (void)primitiveType;
    if (!indexBuffer) return;
    [self ensurePassBegun];
    if (_passBegun && _cb && _pipe) {
        VkIndexType vkIdx = (indexType == MTLIndexTypeUInt32) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        _cb->drawIndexedPrimitivesInPass(_pipe, _res, [(NVMTLBuffer *)indexBuffer backend],
                                         static_cast<size_t>(indexBufferOffset), vkIdx,
                                         static_cast<uint32_t>(indexCount), static_cast<int32_t>(baseVertex),
                                         static_cast<uint32_t>(instanceCount ? instanceCount : 1),
                                         static_cast<uint32_t>(baseInstance),
                                         _hasDsState ? &_dsState : nullptr,
                                         _stencilFrontRef, _stencilBackRef);
    }
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset { (void)primitiveType; (void)indexType; (void)indexBuffer; (void)indexBufferOffset; (void)indirectBuffer; (void)indirectBufferOffset; }
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance { (void)numberOfPatchControlPoints; (void)patchStart; (void)patchCount; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)instanceCount; (void)baseInstance; }
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset { (void)numberOfPatchControlPoints; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)indirectBuffer; (void)indirectBufferOffset; }
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance { (void)numberOfPatchControlPoints; (void)patchStart; (void)patchCount; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)controlPointIndexBuffer; (void)controlPointIndexBufferOffset; (void)instanceCount; (void)baseInstance; }
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset { (void)numberOfPatchControlPoints; (void)patchIndexBuffer; (void)patchIndexBufferOffset; (void)controlPointIndexBuffer; (void)controlPointIndexBufferOffset; (void)indirectBuffer; (void)indirectBufferOffset; }
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile { (void)threadsPerTile; }
- (NSUInteger)tileWidth { return 32; }
- (NSUInteger)tileHeight { return 32; }
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count { if (viewports && count > 0) [self setViewport:viewports[0]]; }
- (void)setScissorRects:(const MTLScissorRect *)scissorRects count:(NSUInteger)count { if (scissorRects && count > 0) [self setScissorRect:scissorRects[0]]; }
- (void)setVertexBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= _res.primaryBuffers.size()) _res.primaryBuffers.resize(index + 1);
    _res.primaryBuffers[index] = {buffer ? [(NVMTLBuffer *)buffer backend] : nullptr, static_cast<size_t>(offset)};
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < _res.primaryBuffers.size()) _res.primaryBuffers[index].offset = static_cast<size_t>(offset);
}
- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexBuffer:(buffers ? buffers[i] : nil) offset:(offsets ? offsets[i] : 0) atIndex:(range.location + i)];
    }
}
- (void)setVertexTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { [self setFragmentTexture:texture atIndex:index]; }
- (void)setVertexTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range { [self setFragmentTextures:textures withRange:range]; }
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { [self setFragmentSamplerState:sampler atIndex:index]; }
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index { (void)lodMinClamp; (void)lodMaxClamp; [self setVertexSamplerState:sampler atIndex:index]; }
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range { [self setFragmentSamplerStates:samplers withRange:range]; }
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range { (void)lodMinClamps; (void)lodMaxClamps; [self setVertexSamplerStates:samplers withRange:range]; }
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)viewMappings { (void)count; (void)viewMappings; }
- (void)setVertexIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)table atBufferIndex:(NSUInteger)index { (void)table; (void)index; }
- (void)setVertexIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)tables withBufferRange:(NSRange)range { (void)tables; (void)range; }
- (void)setVertexVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index { (void)table; (void)index; }
- (void)setVertexVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)tables withBufferRange:(NSRange)range { (void)tables; (void)range; }
- (void)setFragmentBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= _res.secondaryBuffers.size()) _res.secondaryBuffers.resize(index + 1);
    _res.secondaryBuffers[index] = {buffer ? [(NVMTLBuffer *)buffer backend] : nullptr, static_cast<size_t>(offset)};
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < _res.secondaryBuffers.size()) _res.secondaryBuffers[index].offset = static_cast<size_t>(offset);
}
- (void)setFragmentBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentBuffer:(buffers ? buffers[i] : nil) offset:(offsets ? offsets[i] : 0) atIndex:(range.location + i)];
    }
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    auto vkDev = _device ? [(NVMTLDevice *)_device backend] : nullptr;
    auto b = makeTransientSlotBuffer(vkDev, _cb, bytes, static_cast<size_t>(length));
    if (b) {
        if (index >= _res.primaryBuffers.size()) _res.primaryBuffers.resize(index + 1);
        _res.primaryBuffers[index] = {std::move(b), 0};
    }
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    auto vkDev = _device ? [(NVMTLDevice *)_device backend] : nullptr;
    auto b = makeTransientSlotBuffer(vkDev, _cb, bytes, static_cast<size_t>(length));
    if (b) {
        if (index >= _res.secondaryBuffers.size()) _res.secondaryBuffers.resize(index + 1);
        _res.secondaryBuffers[index] = {std::move(b), 0};
    }
}
- (void)setFragmentTexture:(id)tex atIndex:(NSUInteger)index {
    if (index >= _res.sampledTextures.size()) _res.sampledTextures.resize(index + 1);
    _res.sampledTextures[index] = tex ? [(NVMTLTexture *)tex backend] : nullptr;
}
- (void)setFragmentTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentTexture:(textures ? textures[i] : nil) atIndex:(range.location + i)];
    }
}
- (void)setFragmentSamplerState:(id)sampler atIndex:(NSUInteger)index {
    if (index >= _res.samplers.size()) _res.samplers.resize(index + 1);
    _res.samplers[index] = sampler ? [(NVMTLSamplerState *)sampler backend] : nullptr;
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index {
    (void)lodMinClamp; (void)lodMaxClamp;
    [self setFragmentSamplerState:sampler atIndex:index];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentSamplerState:(samplers ? samplers[i] : nil) atIndex:(range.location + i)];
    }
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range {
    (void)lodMinClamps; (void)lodMaxClamps;
    [self setFragmentSamplerStates:samplers withRange:range];
}
- (void)setFragmentIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)table atBufferIndex:(NSUInteger)index { (void)table; (void)index; }
- (void)setFragmentIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)tables withBufferRange:(NSRange)range { (void)tables; (void)range; }
- (void)setFragmentVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index { (void)table; (void)index; }
- (void)setFragmentVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)tables withBufferRange:(NSRange)range { (void)tables; (void)range; }
- (void)setTileBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index { (void)buffer; (void)offset; (void)index; }
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index { (void)offset; (void)index; }
- (void)setTileBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range { (void)buffers; (void)offsets; (void)range; }
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index { (void)bytes; (void)length; (void)index; }
- (void)setTileTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { (void)texture; (void)index; }
- (void)setTileTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range { (void)textures; (void)range; }
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { (void)sampler; (void)index; }
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMinClamp lodMaxClamp:(float)lodMaxClamp atIndex:(NSUInteger)index { (void)sampler; (void)lodMinClamp; (void)lodMaxClamp; (void)index; }
- (void)setTileSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range { (void)samplers; (void)range; }
- (void)setTileSamplerStates:(const id<MTLSamplerState> *)samplers lodMinClamps:(const float *)lodMinClamps lodMaxClamps:(const float *)lodMaxClamps withRange:(NSRange)range { (void)samplers; (void)lodMinClamps; (void)lodMaxClamps; (void)range; }
- (void)setTileIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)table atBufferIndex:(NSUInteger)index { (void)table; (void)index; }
- (void)setTileIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)tables withBufferRange:(NSRange)range { (void)tables; (void)range; }
- (void)setTileVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index { (void)table; (void)index; }
- (void)setTileVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)tables withBufferRange:(NSRange)range { (void)tables; (void)range; }
- (void)setDepthStencilState:(id)state {
    if (state && [state isKindOfClass:[NVMTLDepthStencilState class]]) {
        _dsState    = [(NVMTLDepthStencilState *)state backendDesc];
        _hasDsState = true;
    } else {
        _hasDsState = false;
    }
}
- (void)setCullMode:(MTLCullMode)cullMode { (void)cullMode; }
- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding { (void)frontFacingWinding; }
- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode { (void)fillMode; }
- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode { (void)depthClipMode; }
- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp { (void)depthBias; (void)slopeScale; (void)clamp; }
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha { (void)red; (void)green; (void)blue; (void)alpha; }
- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    _stencilFrontRef = referenceValue;
    _stencilBackRef  = referenceValue;
}
- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue backReferenceValue:(uint32_t)backReferenceValue {
    _stencilFrontRef = frontReferenceValue;
    _stencilBackRef  = backReferenceValue;
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset { (void)mode; (void)offset; }
- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex { (void)storeAction; (void)colorAttachmentIndex; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)storeActionOptions atIndex:(NSUInteger)colorAttachmentIndex { (void)storeActionOptions; (void)colorAttachmentIndex; }
- (void)setDepthStoreAction:(MTLStoreAction)storeAction { (void)storeAction; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)storeActionOptions { (void)storeActionOptions; }
- (void)setStencilStoreAction:(MTLStoreAction)storeAction { (void)storeAction; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)storeActionOptions { (void)storeActionOptions; }
- (void)setTessellationFactorBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset instanceStride:(NSUInteger)instanceStride { (void)buffer; (void)offset; (void)instanceStride; }
- (void)setTessellationFactorScale:(float)scale { (void)scale; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index { (void)length; (void)offset; (void)index; }
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage { (void)resource; (void)usage; }
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages { (void)resource; (void)usage; (void)stages; }
- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage { (void)resources; (void)count; (void)usage; }
- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages { (void)resources; (void)count; (void)usage; (void)stages; }
- (void)useHeap:(id<MTLHeap>)heap { (void)heap; }
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages { (void)heap; (void)stages; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count { (void)heaps; (void)count; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count stages:(MTLRenderStages)stages { (void)heaps; (void)count; (void)stages; }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before { (void)scope; (void)after; (void)before; }
- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before { (void)resources; (void)count; (void)after; (void)before; }
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages { (void)fence; (void)stages; }
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages { (void)fence; (void)stages; }
- (void)textureBarrier {}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange { (void)indirectCommandBuffer; (void)executionRange; }
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset { (void)indirectCommandBuffer; (void)indirectRangeBuffer; (void)indirectBufferOffset; }
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier { (void)sampleBuffer; (void)sampleIndex; (void)barrier; }
- (void)endEncoding {
    if (_passBegun && _cb) _cb->endActiveRenderPass(_tex);
    _passBegun = false;
    [super endEncoding];
}
@end

@implementation NVMTLBlitCommandEncoder {
    std::shared_ptr<NvMtlCommandBuffer> _cb;
}
+ (void)initialize {
    if (self == [NVMTLBlitCommandEncoder class]) {
        addProtocols(self, "MTLBlitCommandEncoder");
    }
}
- (instancetype)initWithCommandBufferObj:(id)cbObj backend:(std::shared_ptr<NvMtlCommandBuffer>)cb {
    if ((self = [super initWithCommandBuffer:cbObj])) { _cb = std::move(cb); }
    return self;
}
- (void)copyFromBuffer:(NVMTLBuffer *)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(NVMTLBuffer *)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size {
    if (_cb && src && dst) {
        _cb->encodeBlitCopyBuffer([src backend], srcOff, [dst backend], dstOff, size);
    }
}
- (void)copyFromTexture:(NVMTLTexture *)src
            sourceSlice:(NSUInteger)slice
            sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin
             sourceSize:(MTLSize)size
               toBuffer:(NVMTLBuffer *)dst
      destinationOffset:(NSUInteger)dstOffset
 destinationBytesPerRow:(NSUInteger)bytesPerRow
destinationBytesPerImage:(NSUInteger)bytesPerImage {
    (void)bytesPerImage;
    if (_cb && src && dst) {
        size_t bpp = bytesPerPixelForMtlFormat([src pixelFormat]);
        uint32_t rowPx = (bpp && bytesPerRow >= size.width * bpp)
                             ? static_cast<uint32_t>(bytesPerRow / bpp)
                             : static_cast<uint32_t>(size.width);
        _cb->encodeBlitTextureToBuffer([src backend], [dst backend], dstOffset,
                                       static_cast<uint32_t>(origin.x), static_cast<uint32_t>(origin.y),
                                       static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height),
                                       static_cast<uint32_t>(level), static_cast<uint32_t>(slice),
                                       rowPx);
    }
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (buffer && [buffer contents] && range.location + range.length <= [buffer length]) {
        std::memset(static_cast<uint8_t *>([buffer contents]) + range.location, value, range.length);
    }
}
- (void)synchronizeResource:(id<MTLResource>)resource { (void)resource; }
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { (void)texture; (void)slice; (void)level; }
- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)sourceBytesPerRow sourceBytesPerImage:(NSUInteger)sourceBytesPerImage sourceSize:(MTLSize)sourceSize toTexture:(id<MTLTexture>)destinationTexture destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel destinationOrigin:(MTLOrigin)destinationOrigin {
    (void)sourceBytesPerImage; (void)destinationSlice; (void)destinationLevel;
    if (_cb && sourceBuffer && destinationTexture) {
        size_t bpp = bytesPerPixelForMtlFormat([(NVMTLTexture *)destinationTexture pixelFormat]);
        uint32_t rowPx = bpp ? static_cast<uint32_t>(sourceBytesPerRow / bpp) : static_cast<uint32_t>(sourceSize.width);
        _cb->encodeBlitBufferToTexture([(NVMTLBuffer *)sourceBuffer backend], static_cast<size_t>(sourceOffset),
                                       rowPx, [(NVMTLTexture *)destinationTexture backend],
                                       static_cast<uint32_t>(destinationOrigin.x), static_cast<uint32_t>(destinationOrigin.y),
                                       static_cast<uint32_t>(sourceSize.width), static_cast<uint32_t>(sourceSize.height),
                                       static_cast<uint32_t>(destinationLevel), static_cast<uint32_t>(destinationSlice));
    }
}
- (void)copyFromBuffer:(id<MTLBuffer>)sourceBuffer sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)sourceBytesPerRow sourceBytesPerImage:(NSUInteger)sourceBytesPerImage sourceSize:(MTLSize)sourceSize toTexture:(id<MTLTexture>)destinationTexture destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel destinationOrigin:(MTLOrigin)destinationOrigin options:(MTLBlitOption)options {
    (void)options;
    [self copyFromBuffer:sourceBuffer sourceOffset:sourceOffset sourceBytesPerRow:sourceBytesPerRow sourceBytesPerImage:sourceBytesPerImage sourceSize:sourceSize toTexture:destinationTexture destinationSlice:destinationSlice destinationLevel:destinationLevel destinationOrigin:destinationOrigin];
}
- (void)copyFromTexture:(NVMTLTexture *)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(NVMTLBuffer *)dst destinationOffset:(NSUInteger)dstOffset destinationBytesPerRow:(NSUInteger)bytesPerRow destinationBytesPerImage:(NSUInteger)bytesPerImage options:(MTLBlitOption)options {
    (void)options;
    [self copyFromTexture:src sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:dst destinationOffset:dstOffset destinationBytesPerRow:bytesPerRow destinationBytesPerImage:bytesPerImage];
}
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)sourceSize toTexture:(id<MTLTexture>)destinationTexture destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel destinationOrigin:(MTLOrigin)destinationOrigin {
    (void)sourceSlice; (void)sourceLevel; (void)destinationSlice; (void)destinationLevel;
    if (_cb && sourceTexture && destinationTexture) {
        _cb->encodeBlitTextureToTexture([(NVMTLTexture *)sourceTexture backend],
                                        static_cast<uint32_t>(sourceOrigin.x), static_cast<uint32_t>(sourceOrigin.y),
                                        [(NVMTLTexture *)destinationTexture backend],
                                        static_cast<uint32_t>(destinationOrigin.x), static_cast<uint32_t>(destinationOrigin.y),
                                        static_cast<uint32_t>(sourceSize.width), static_cast<uint32_t>(sourceSize.height),
                                        static_cast<uint32_t>(sourceLevel), static_cast<uint32_t>(sourceSlice),
                                        static_cast<uint32_t>(destinationLevel), static_cast<uint32_t>(destinationSlice));
    }
}
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel toTexture:(id<MTLTexture>)destinationTexture destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount {
    (void)sourceSlice; (void)sourceLevel; (void)destinationSlice; (void)destinationLevel; (void)sliceCount; (void)levelCount;
    [self copyFromTexture:sourceTexture toTexture:destinationTexture];
}
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture toTexture:(id<MTLTexture>)destinationTexture {
    if (_cb && sourceTexture && destinationTexture) {
        auto s = [(NVMTLTexture *)sourceTexture backend];
        auto d = [(NVMTLTexture *)destinationTexture backend];
        if (s && d) _cb->encodeBlitTextureToTexture(s, 0, 0, d, 0, 0, s->width(), s->height());
    }
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    if (_cb && texture) {
        _cb->encodeGenerateMipmaps([(NVMTLTexture *)texture backend]);
    }
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture { (void)texture; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { (void)texture; (void)slice; (void)level; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture { (void)texture; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { (void)texture; (void)slice; (void)level; }
- (void)updateFence:(id<MTLFence>)fence { (void)fence; }
- (void)waitForFence:(id<MTLFence>)fence { (void)fence; }
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex { (void)source; (void)sourceRange; (void)destination; (void)destinationIndex; }
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)range { (void)indirectCommandBuffer; (void)range; }
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range { (void)buffer; (void)range; }
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer inRange:(NSRange)range destinationBuffer:(id<MTLBuffer>)destinationBuffer destinationOffset:(NSUInteger)destinationOffset { (void)sampleBuffer; (void)range; (void)destinationBuffer; (void)destinationOffset; }
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier { (void)sampleBuffer; (void)sampleIndex; (void)barrier; }
- (void)endEncoding { [super endEncoding]; }
@end

@interface _NVMTLPendingEventOp : NSObject
@property (nonatomic, strong) NVMTLSharedEvent *event;
@property (nonatomic) uint64_t value;
@end
@implementation _NVMTLPendingEventOp
@end

@implementation NVMTLCommandBuffer {
    __weak id _queue;
    std::shared_ptr<NvMtlCommandBuffer> _cb;
    MTLCommandBufferStatus _status;
    NSError *_error;
    NSMutableArray<void (^)(id)> *_scheduledHandlers;
    NSMutableArray<void (^)(id)> *_completedHandlers;
    NSMutableArray<_NVMTLPendingEventOp *> *_waitEvents;
    NSMutableArray<_NVMTLPendingEventOp *> *_signalEvents;
    NSMutableDictionary *_userDict;
    NSUInteger _protectionOptions;
    dispatch_group_t _completionGroup;
}
+ (void)initialize {
    if (self == [NVMTLCommandBuffer class]) {
        addProtocols(self, "MTLCommandBuffer", "MTLCommandBufferSPI");
    }
}
- (instancetype)initWithQueue:(id)queue
           retainedReferences:(BOOL)retained
                      backend:(std::shared_ptr<NvMtlCommandBuffer>)cb {
    if ((self = [super initWithQueue:queue retainedReferences:retained])) {
        _queue = queue;
        _cb = std::move(cb);
        _status = MTLCommandBufferStatusNotEnqueued;
        _scheduledHandlers = [NSMutableArray array];
        _completedHandlers = [NSMutableArray array];
        _waitEvents   = [NSMutableArray array];
        _signalEvents = [NSMutableArray array];
        _completionGroup = dispatch_group_create();
    }
    return self;
}
- (id<MTLDevice>)device { return _queue ? [_queue device] : nil; }
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (MTLCommandBufferStatus)status { return _status; }
- (NSError *)error { return _error; }
- (double)GPUStartTime { return 0.0; }
- (double)GPUEndTime { return 0.0; }
- (double)kernelStartTime { return 0.0; }
- (double)kernelEndTime { return 0.0; }
- (id)deadlineProfile { return nil; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)setProtectionOptions:(NSUInteger)opts { _protectionOptions = opts; }
- (void)addPurgedHeap:(id<MTLHeap>)heap { (void)heap; }
- (void)addPurgedResource:(id<MTLResource>)resource { (void)resource; }
- (void)commitAndWaitUntilSubmittedWithDeadline:(uint64_t)deadline { (void)deadline; [self commit]; }
- (void)commitWithDeadline:(uint64_t)deadline { (void)deadline; [self commit]; }
- (void)encodeConditionalAbortEvent:(id<MTLEvent>)event { (void)event; }
- (void)setResponsibleTaskIDs:(const uint32_t *)taskIDs count:(uint32_t)count { (void)taskIDs; (void)count; }
- (NSMutableDictionary *)userDictionary {
    if (!_userDict) _userDict = [NSMutableDictionary dictionary];
    return _userDict;
}
- (id)sharedIndirectionTable { return nil; }
- (void)setSharedIndirectionTable:(id)table { (void)table; }
- (void)addScheduledHandler:(void (^)(id))block {
    if (block) [_scheduledHandlers addObject:[block copy]];
}
- (void)addCompletedHandler:(void (^)(id))block {
    if (block) [_completedHandlers addObject:[block copy]];
}
- (NVMTLComputeCommandEncoder *)computeCommandEncoder {
    return _cb ? [[NVMTLComputeCommandEncoder alloc] initWithCommandBufferObj:self device:_queue ? [_queue device] : nil backend:_cb] : nil;
}
- (NVMTLComputeCommandEncoder *)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)desc {
    (void)desc;
    return [self computeCommandEncoder];
}
- (NVMTLComputeCommandEncoder *)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    (void)dispatchType;
    return [self computeCommandEncoder];
}
- (NVMTLRenderCommandEncoder *)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc {
    if (!_cb || !desc) return nil;
    MTLRenderPassColorAttachmentDescriptor *ca = desc.colorAttachments[0];
    NVMTLTexture *tex        = (NVMTLTexture *)ca.texture;
    NVMTLTexture *resolveTex = (NVMTLTexture *)ca.resolveTexture;
    NVMTLTexture *depthTex   = desc.depthAttachment ? (NVMTLTexture *)desc.depthAttachment.texture : nil;
    double clearDepth        = desc.depthAttachment ? desc.depthAttachment.clearDepth : 1.0;
    uint32_t clearStencil    = desc.stencilAttachment ? desc.stencilAttachment.clearStencil : 0U;
    return [[NVMTLRenderCommandEncoder alloc] initWithCommandBufferObj:self
                                                                device:_queue ? [_queue device] : nil
                                                               backend:_cb
                                                              colorTex:tex
                                                              depthTex:depthTex
                                                            resolveTex:resolveTex
                                                            loadAction:ca.loadAction
                                                            clearColor:ca.clearColor
                                                            clearDepth:clearDepth
                                                          clearStencil:clearStencil];
}
- (NVMTLBlitCommandEncoder *)blitCommandEncoder {
    return _cb ? [[NVMTLBlitCommandEncoder alloc] initWithCommandBufferObj:self backend:_cb] : nil;
}
- (NVMTLBlitCommandEncoder *)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)desc {
    (void)desc;
    return [self blitCommandEncoder];
}
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc { (void)desc; return nil; }
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder { return nil; }
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (event && [event isKindOfClass:[NVMTLSharedEvent class]]) {
        _NVMTLPendingEventOp *op = [[_NVMTLPendingEventOp alloc] init];
        op.event = (NVMTLSharedEvent *)event;
        op.value = value;
        [_signalEvents addObject:op];
    }
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value agentMask:(uint32_t)mask {
    (void)mask;
    [self encodeSignalEvent:event value:value];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (event && [event isKindOfClass:[NVMTLSharedEvent class]]) {
        _NVMTLPendingEventOp *op = [[_NVMTLPendingEventOp alloc] init];
        op.event = (NVMTLSharedEvent *)event;
        op.value = value;
        [_waitEvents addObject:op];
    }
}
- (void)presentDrawable:(id<MTLDrawable>)drawable { (void)drawable; }
- (void)presentDrawable:(id<MTLDrawable>)drawable options:(NSDictionary *)options { (void)drawable; (void)options; }
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime { (void)drawable; (void)presentationTime; }
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration { (void)drawable; (void)duration; }
- (void)enqueue {
    if (_status < MTLCommandBufferStatusEnqueued) _status = MTLCommandBufferStatusEnqueued;
}
- (void)commit {
    for (_NVMTLPendingEventOp *w in _waitEvents) {
        [w.event waitUntilSignaledValue:w.value timeoutMS:2000];
    }
    [_waitEvents removeAllObjects];

    BOOL submitOk = (_cb && _cb->submitAsync()) ? YES : NO;
    _status = MTLCommandBufferStatusScheduled;
    NSArray<void (^)(id)> *schedCopy = [_scheduledHandlers copy];
    [_scheduledHandlers removeAllObjects];
    for (void (^h)(id) in schedCopy) h(self);

    NSArray<void (^)(id)> *compCopy = [_completedHandlers copy];
    [_completedHandlers removeAllObjects];
    NSArray<_NVMTLPendingEventOp *> *sigsCopy = [_signalEvents copy];
    [_signalEvents removeAllObjects];

    id qObj = _queue;
    dispatch_queue_t compQ = (qObj && [qObj respondsToSelector:@selector(completionQueue)])
                                 ? ((dispatch_queue_t (*)(id, SEL))objc_msgSend)(qObj, @selector(completionQueue))
                                 : nil;
    if (!compQ) {
        compQ = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    }

    dispatch_group_enter(_completionGroup);
    std::shared_ptr<NvMtlCommandBuffer> cbPtr = _cb;
    dispatch_group_t grp = _completionGroup;
    dispatch_async(compQ, ^{
        BOOL ok = (submitOk && cbPtr && cbPtr->waitUntilCompleted(5000000000ULL)) ? YES : NO;
        _status = ok ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError;
        if (!ok && !_error) {
            _error = [NSError errorWithDomain:@"NVPascalMTL" code:-5
                                     userInfo:@{NSLocalizedDescriptionKey: @"Vulkan command buffer submission failed"}];
        }
        for (_NVMTLPendingEventOp *s in sigsCopy) {
            [s.event _notifyWaitersForValue:s.value];
        }
        for (void (^h)(id) in compCopy) h(self);
        dispatch_group_leave(grp);
    });
}
- (void)waitUntilScheduled {}
- (void)waitUntilCompleted {
    if (_completionGroup) {
        dispatch_group_wait(_completionGroup, DISPATCH_TIME_FOREVER);
    }
}
@end

@implementation NVMTLCommandQueue {
    __weak id _device;
    std::shared_ptr<NvMtlCommandQueue> _q;
    NSUInteger _gpuPriority;
    NSUInteger _bgGpuPriority;
    dispatch_queue_t _completionQueue;
    dispatch_queue_t _submissionQueue;
    BOOL _executionEnabled;
    BOOL _profilingEnabled;
    BOOL _skipRender;
    int _bgPid;
}
+ (void)initialize {
    if (self == [NVMTLCommandQueue class]) {
        addProtocols(self, "MTLCommandQueue", "MTLCommandQueueSPI");
    }
}
- (instancetype)initWithDevice:(id)device
                    descriptor:(MTLCommandQueueDescriptor *)descriptor
                       backend:(std::shared_ptr<NvMtlCommandQueue>)q {
    MTLCommandQueueDescriptor *desc = descriptor ? descriptor : [MTLCommandQueueDescriptor new];
    if ((self = [super initWithDevice:device descriptor:desc])) {
        _device = device;
        _q = std::move(q);
        _completionQueue = dispatch_queue_create("com.nvpascal.mtl.completion", DISPATCH_QUEUE_SERIAL);
        _gpuPriority = 1;
        _bgGpuPriority = 1;
        _executionEnabled = YES;
    }
    return self;
}
- (id<MTLDevice>)device { return _device; }
- (dispatch_queue_t)completionQueue { return _completionQueue; }
- (void)setCompletionQueue:(dispatch_queue_t)q { _completionQueue = q; }
- (dispatch_queue_t)commitQueue { return _completionQueue; }
- (dispatch_queue_t)submissionQueue { return _submissionQueue; }
- (void)setSubmissionQueue:(dispatch_queue_t)q { _submissionQueue = q; }
- (BOOL)commitSynchronously { return NO; }
- (BOOL)commitsWithQoS { return NO; }
- (BOOL)disableCrossQueueHazardTracking { return NO; }
- (BOOL)isOpenGLQueue { return NO; }
- (BOOL)executionEnabled { return _executionEnabled; }
- (void)setExecutionEnabled:(BOOL)e { _executionEnabled = e; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)p { _profilingEnabled = p; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)s { _skipRender = s; }
- (int)backgroundTrackingPID { return _bgPid; }
- (void)setBackgroundTrackingPID:(int)pid { _bgPid = pid; }
- (NSUInteger)qosLevel { return 0; }
- (NSUInteger)maxCommandBufferCount { return 64; }
- (void)finish {}
- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (BOOL)setGPUPriority:(NSUInteger)priority {
    _gpuPriority = priority;
    return YES;
}
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(uint16_t)offset {
    (void)offset;
    _gpuPriority = priority;
    return YES;
}
- (NSUInteger)getBackgroundGPUPriority { return _bgGpuPriority; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {
    _bgGpuPriority = priority;
    return YES;
}
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(uint16_t)offset {
    (void)offset;
    _bgGpuPriority = priority;
    return YES;
}
- (NVMTLCommandBuffer *)commandBuffer {
    if (!_q) return nil;
    auto cb = _q->createCommandBuffer();
    return cb ? [[NVMTLCommandBuffer alloc] initWithQueue:self retainedReferences:YES backend:std::move(cb)] : nil;
}
- (NVMTLCommandBuffer *)commandBufferWithUnretainedReferences {
    if (!_q) return nil;
    auto cb = _q->createCommandBuffer();
    return cb ? [[NVMTLCommandBuffer alloc] initWithQueue:self retainedReferences:NO backend:std::move(cb)] : nil;
}
- (NVMTLCommandBuffer *)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    BOOL retained = descriptor ? descriptor.retainedReferences : YES;
    if (!_q) return nil;
    auto cb = _q->createCommandBuffer();
    return cb ? [[NVMTLCommandBuffer alloc] initWithQueue:self retainedReferences:retained backend:std::move(cb)] : nil;
}
@end

@implementation NVMTLDevice {
    std::shared_ptr<NvMtlDevice> _dev;
    uint32_t _acceleratorPort;
    uint64_t _registryID;
    __weak id _acceleratorService;
    id _targetDeviceArch;
    id _arch;
}
+ (void)initialize {
    if (self == [NVMTLDevice class]) {
        addProtocols(self, "MTLDevice", "MTLDeviceSPI");
    }
}
- (instancetype)init { return [self initWithAcceleratorPort:0]; }
- (instancetype)initWithAcceleratorPort:(uint32_t)port {
    if ((self = [super init])) {
        _acceleratorPort = port;
        _registryID = 0x10de1d01ULL;
        if (port != 0U) {
            uint64_t rid = 0ULL;
            if (IORegistryEntryGetRegistryEntryID(port, &rid) == KERN_SUCCESS && rid != 0ULL) {
                _registryID = rid;
            }
        }
        std::string err;
        _dev = NvMtlDevice::createDefault(nullptr, &err);
        os_log(OS_LOG_DEFAULT, "NVPascalMTL: initWithAcceleratorPort pid=%d uid=%u euid=%u issetugid=%d port=%u regID=0x%llx dev=%p err=%{public}s",
               getpid(), getuid(), geteuid(), issetugid(), port, _registryID, _dev.get(), err.c_str());
        if (!_dev) return nil;
    }
    return self;
}
- (void)_setAcceleratorService:(id)service { _acceleratorService = service; }
- (std::shared_ptr<NvMtlDevice>)backend { return _dev; }
- (uint32_t)acceleratorPort { return _acceleratorPort; }
- (NSUInteger)featureProfile { return 10002; } // _MTLDevice initLimits macOS profile (0x2712)
- (NSUInteger)maxBufferLength { return 256ULL * 1024ULL * 1024ULL; }
- (NSUInteger)maxThreadgroupMemoryLength { return 48ULL * 1024ULL; }
- (NSString *)name {
    return _dev ? [NSString stringWithUTF8String:_dev->name().c_str()] : @"NVIDIA GT 1030 (GP108)";
}
- (NSString *)vendorName { return @"NVIDIA"; }
- (NSString *)productName { return @"GeForce GT 1030"; }
- (NSString *)familyName { return @"Pascal"; }

- (id)targetDeviceArchitecture {
    if (!_targetDeviceArch) {
        Class cls = NSClassFromString(@"MTLTargetDeviceArchitecture");
        if (cls) {
            id obj = [[cls alloc] init];
            if (obj) {
                if ([obj respondsToSelector:@selector(setCpuType:)]) {
                    ((void (*)(id, SEL, unsigned int))objc_msgSend)(
                        obj, @selector(setCpuType:), 0x20000U);
                }
                if ([obj respondsToSelector:@selector(setSubType:)]) {
                    ((void (*)(id, SEL, unsigned int))objc_msgSend)(
                        obj, @selector(setSubType:), 1U);
                }
                if ([obj respondsToSelector:@selector(setDriverVersion:)]) {
                    ((void (*)(id, SEL, uint64_t))objc_msgSend)(
                        obj, @selector(setDriverVersion:), 1U);
                }
                _targetDeviceArch = obj;
            }
        }
    }
    return _targetDeviceArch;
}

- (id)architecture {
    if (!_arch) {
        Class cls = NSClassFromString(@"MTLArchitecture");
        if (cls) {
            id obj = [cls alloc];
            SEL sel = @selector(initWithCPUType:cpuSubtype:);
            if ([obj respondsToSelector:sel]) {
                _arch = ((id (*)(id, SEL, int, int))objc_msgSend)(
                    obj, sel, 0x20000, 1);
            }
        }
    }
    return _arch;
}

- (BOOL)supportsBinaryArchives { return NO; }
- (BOOL)supportsBinaryLibraries { return NO; }

- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor
                                                 error:(NSError *__autoreleasing *)error {
    (void)descriptor;
    if (error) {
        *error = [NSError errorWithDomain:@"NVMTLDriver"
                                     code:-1
                                 userInfo:@{NSLocalizedDescriptionKey : @"Binary archives unsupported"}];
    }
    return nil;
}
- (uint64_t)registryID { return _registryID; }
- (MTLDeviceLocation)location { return MTLDeviceLocationSlot; }
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)peerGroupID { return 0; }
- (NSUInteger)peerIndex { return 0; }
- (NSUInteger)peerCount { return 0; }
- (uint64_t)maxTransferRate { return 8000ULL; }
- (uint64_t)dedicatedMemorySize { return 2048ULL * 1024ULL * 1024ULL; }
- (uint64_t)sharedMemorySize { return 0; }
- (NSUInteger)currentAllocatedSize { return 0; }
- (BOOL)hasUnifiedMemory { return NO; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isRemovable { return NO; }
- (BOOL)areWritableHeapsEnabled { return NO; }
- (BOOL)areBarycentricCoordsSupported { return NO; }
- (BOOL)areRasterOrderGroupsSupported { return NO; }
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsFunctionPointers { return NO; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsPullModelInterpolation { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count == 1; }
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint { (void)samplingPoint; return NO; }
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)layerCount { (void)layerCount; return NO; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTierNone; }
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier1; }
- (NSUInteger)recommendedMaxWorkingSetSize { return 2048ULL * 1024ULL * 1024ULL; }
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 64); }
- (BOOL)supportsResourceHeaps { return YES; }
- (BOOL)isPlacementHeapSupported { return NO; }
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor {
    if (!_dev || !descriptor || descriptor.size == 0) return nil;
    return (id<MTLHeap>)[[NVMTLHeap alloc] initWithDevice:self descriptor:descriptor];
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    (void)options;
    return MTLSizeAndAlign{length, 256};
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    NSUInteger sz = desc ? (desc.width * desc.height * 4U) : 4096U;
    return MTLSizeAndAlign{sz, 256};
}
- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    std::shared_ptr<NvMtlSampler> smp;
    if (_dev) {
        VkFilter magF = (desc && desc.magFilter == MTLSamplerMinMagFilterLinear) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        VkFilter minF = (desc && desc.minFilter == MTLSamplerMinMagFilterLinear) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        VkSamplerMipmapMode mip = (desc && desc.mipFilter == MTLSamplerMipFilterLinear)
                                      ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                      : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        VkSamplerAddressMode u = desc ? toVkAddrMode(desc.sAddressMode) : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VkSamplerAddressMode v = desc ? toVkAddrMode(desc.tAddressMode) : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        VkSamplerAddressMode w = desc ? toVkAddrMode(desc.rAddressMode) : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        bool unnormalized = desc ? !desc.normalizedCoordinates : false;
        smp = _dev->newSampler(magF, minF, mip, u, v, w, unnormalized);
    }
    return (id<MTLSamplerState>)[[NVMTLSamplerState alloc] initWithDevice:self
                                                                   label:(desc ? desc.label : nil)
                                                                 backend:std::move(smp)];
}
static VkCompareOp toVkCompareOp(MTLCompareFunction fn) {
    switch (fn) {
    case MTLCompareFunctionNever:        return VK_COMPARE_OP_NEVER;
    case MTLCompareFunctionLess:         return VK_COMPARE_OP_LESS;
    case MTLCompareFunctionEqual:        return VK_COMPARE_OP_EQUAL;
    case MTLCompareFunctionLessEqual:    return VK_COMPARE_OP_LESS_OR_EQUAL;
    case MTLCompareFunctionGreater:      return VK_COMPARE_OP_GREATER;
    case MTLCompareFunctionNotEqual:     return VK_COMPARE_OP_NOT_EQUAL;
    case MTLCompareFunctionGreaterEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case MTLCompareFunctionAlways:
    default:                             return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp toVkStencilOp(MTLStencilOperation op) {
    switch (op) {
    case MTLStencilOperationZero:           return VK_STENCIL_OP_ZERO;
    case MTLStencilOperationReplace:        return VK_STENCIL_OP_REPLACE;
    case MTLStencilOperationIncrementClamp: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case MTLStencilOperationDecrementClamp: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case MTLStencilOperationInvert:         return VK_STENCIL_OP_INVERT;
    case MTLStencilOperationIncrementWrap:  return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case MTLStencilOperationDecrementWrap:  return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    case MTLStencilOperationKeep:
    default:                                return VK_STENCIL_OP_KEEP;
    }
}

static VkStencilOpState toVkStencilOpState(MTLStencilDescriptor *sd) {
    VkStencilOpState st {};
    st.failOp      = sd ? toVkStencilOp(sd.stencilFailureOperation) : VK_STENCIL_OP_KEEP;
    st.passOp      = sd ? toVkStencilOp(sd.depthStencilPassOperation) : VK_STENCIL_OP_KEEP;
    st.depthFailOp = sd ? toVkStencilOp(sd.depthFailureOperation) : VK_STENCIL_OP_KEEP;
    st.compareOp   = sd ? toVkCompareOp(sd.stencilCompareFunction) : VK_COMPARE_OP_ALWAYS;
    st.compareMask = sd ? sd.readMask : 0xFFFFFFFFU;
    st.writeMask   = sd ? sd.writeMask : 0xFFFFFFFFU;
    return st;
}

static VkFormat toVkDepthStencilFormat(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatStencil8:             return VK_FORMAT_S8_UINT;
    case MTLPixelFormatDepth16Unorm:         return VK_FORMAT_D16_UNORM;
    case MTLPixelFormatDepth32Float:         return VK_FORMAT_D32_SFLOAT;
    case MTLPixelFormatDepth24Unorm_Stencil8:return VK_FORMAT_D24_UNORM_S8_UINT;
    case MTLPixelFormatDepth32Float_Stencil8:return VK_FORMAT_D32_SFLOAT_S8_UINT;
    default:                                 return VK_FORMAT_UNDEFINED;
    }
}

static VkFormat toVkAnyPixelFormat(MTLPixelFormat fmt) {
    VkFormat ds = toVkDepthStencilFormat(fmt);
    return (ds != VK_FORMAT_UNDEFINED) ? ds : toVkFormat(fmt);
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc {
    NvMtlDepthStencilStateDesc ds {};
    if (desc) {
        ds.depthCompareOp   = toVkCompareOp(desc.depthCompareFunction);
        ds.depthWriteEnable = desc.isDepthWriteEnabled ? true : false;
        ds.depthTestEnable  = (desc.depthCompareFunction != MTLCompareFunctionAlways) || ds.depthWriteEnable;
        bool hasFront = (desc.frontFaceStencil != nil) &&
                        (desc.frontFaceStencil.stencilCompareFunction != MTLCompareFunctionAlways ||
                         desc.frontFaceStencil.stencilFailureOperation != MTLStencilOperationKeep ||
                         desc.frontFaceStencil.depthFailureOperation != MTLStencilOperationKeep ||
                         desc.frontFaceStencil.depthStencilPassOperation != MTLStencilOperationKeep);
        bool hasBack = (desc.backFaceStencil != nil) &&
                       (desc.backFaceStencil.stencilCompareFunction != MTLCompareFunctionAlways ||
                        desc.backFaceStencil.stencilFailureOperation != MTLStencilOperationKeep ||
                        desc.backFaceStencil.depthFailureOperation != MTLStencilOperationKeep ||
                        desc.backFaceStencil.depthStencilPassOperation != MTLStencilOperationKeep);
        ds.stencilTestEnable = hasFront || hasBack;
        ds.frontStencil      = toVkStencilOpState(desc.frontFaceStencil);
        ds.backStencil       = toVkStencilOpState(desc.backFaceStencil);
    }
    return (id<MTLDepthStencilState>)[[NVMTLDepthStencilState alloc] initWithDevice:self
                                                                              label:(desc ? desc.label : nil)
                                                                               desc:ds];
}
- (id<MTLEvent>)newEvent {
    return (id<MTLEvent>)[[NVMTLSharedEvent alloc] initWithDevice:self];
}
- (id<MTLSharedEvent>)newSharedEvent {
    return (id<MTLSharedEvent>)[[NVMTLSharedEvent alloc] initWithDevice:self];
}
- (id<MTLFence>)newFence {
    return (id<MTLFence>)[[NVMTLFence alloc] initWithDevice:self label:nil];
}
- (NVMTLCommandQueue *)newCommandQueue {
    return [self newCommandQueueWithDescriptor:[MTLCommandQueueDescriptor new]];
}
- (NVMTLCommandQueue *)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)maxCommandBufferCount {
    MTLCommandQueueDescriptor *desc = [MTLCommandQueueDescriptor new];
    desc.maxCommandBufferCount = maxCommandBufferCount;
    return [self newCommandQueueWithDescriptor:desc];
}
- (NVMTLCommandQueue *)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor {
    if (!_dev) return nil;
    auto q = _dev->newCommandQueue();
    return q ? [[NVMTLCommandQueue alloc] initWithDevice:self descriptor:descriptor backend:std::move(q)] : nil;
}
- (NVMTLBuffer *)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    if (!_dev) return nil;
    auto b = _dev->newBuffer(length);
    return b ? [[NVMTLBuffer alloc] initWithDevice:self backend:std::move(b) options:options] : nil;
}
- (NVMTLBuffer *)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options {
    NVMTLBuffer *buf = [self newBufferWithLength:length options:options];
    if (buf && pointer && length > 0 && [buf contents]) {
        std::memcpy([buf contents], pointer, length);
    }
    return buf;
}
- (NVMTLBuffer *)newBufferWithBytesNoCopy:(void *)pointer
                                   length:(NSUInteger)length
                                  options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *, NSUInteger))deallocator {
    (void)deallocator;
    return [self newBufferWithBytes:pointer length:length options:options];
}
- (NVMTLTexture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    if (!_dev || !desc || desc.width == 0 || desc.height == 0) return nil;
    bool allowStor = (desc.usage & MTLTextureUsageShaderWrite) != 0;
    uint32_t samples = static_cast<uint32_t>(desc.sampleCount ? desc.sampleCount : 1);
    bool isCube = (desc.textureType == MTLTextureTypeCube || desc.textureType == MTLTextureTypeCubeArray);
    uint32_t mips = static_cast<uint32_t>(desc.mipmapLevelCount ? desc.mipmapLevelCount : 1);
    uint32_t arrLen = static_cast<uint32_t>(desc.arrayLength ? desc.arrayLength : 1);
    uint32_t layers = isCube ? (arrLen * 6U) : arrLen;
    auto t = _dev->newTexture2D(static_cast<uint32_t>(desc.width),
                                static_cast<uint32_t>(desc.height),
                                toVkAnyPixelFormat(desc.pixelFormat),
                                allowStor,
                                samples,
                                mips,
                                layers,
                                isCube);
    return t ? [[NVMTLTexture alloc] initWithDevice:self
                                            backend:std::move(t)
                                          iosurface:nullptr
                                              plane:0
                                             format:desc.pixelFormat
                                              usage:desc.usage
                                        textureType:desc.textureType
                                             parent:nil]
             : nil;
}
- (NVMTLTexture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane
                                     slice:(NSUInteger)slice {
    (void)slice;
    return [self newTextureWithDescriptor:desc iosurface:iosurface plane:plane];
}
- (NVMTLTexture *)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane {
    if (!_dev || !desc || !iosurface) return nil;
    uint32_t w = static_cast<uint32_t>(desc.width);
    uint32_t h = static_cast<uint32_t>(desc.height);
    if (w == 0U || h == 0U) return nil;
    bool allowStor = (desc.usage & MTLTextureUsageShaderWrite) != 0;
    auto t = _dev->newTexture2D(w, h, toVkAnyPixelFormat(desc.pixelFormat), allowStor);
    if (!t) return nil;
    size_t bpp = bytesPerPixelForMtlFormat(desc.pixelFormat);
    size_t rowBytes = static_cast<size_t>(w) * bpp;
    std::shared_ptr<const void> surfGuard(CFRetain(iosurface), [](const void *p) {
        if (p) CFRelease(p);
    });
    NSUInteger pl = plane;
    auto seedFn = [surfGuard]() -> uint32_t {
        IOSurfaceRef surfRef = static_cast<IOSurfaceRef>(const_cast<void *>(surfGuard.get()));
        return IOSurfaceGetSeed(surfRef);
    };

    uint32_t surfId = IOSurfaceGetID(iosurface);
    t->setIOSurfaceIdentity(surfId, static_cast<uint32_t>(plane));
    size_t surfStride = IOSurfaceGetBytesPerRowOfPlane(iosurface, plane);
    uint32_t importedRowBytes = 0;
    std::shared_ptr<NvMtlBuffer> zeroCopyBuf;
    const size_t planeCount = IOSurfaceGetPlaneCount(iosurface);
    if (plane == 0U && planeCount <= 1U && surfId != 0U && surfStride >= rowBytes && (surfStride % bpp) == 0U) {
        zeroCopyBuf = _dev->importIOSurfaceBuffer(surfId, surfStride * static_cast<size_t>(h), &importedRowBytes);
    }
    if (zeroCopyBuf) {
        t->setIOSurfaceSync(zeroCopyBuf, nullptr, nullptr, std::move(seedFn),
                            true, static_cast<uint32_t>(surfStride), nullptr);
    } else {
        auto staging = _dev->newBuffer(rowBytes * static_cast<size_t>(h));
        if (!staging) return nil;
        auto flushCb = [surfGuard, pl, h, rowBytes](const NvMtlBuffer &buf) -> uint32_t {
            IOSurfaceRef surfRef = static_cast<IOSurfaceRef>(const_cast<void *>(surfGuard.get()));
            if (IOSurfaceLock(surfRef, 0, nullptr) == kIOReturnSuccess) {
                uint8_t *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surfRef, pl));
                size_t dstStride = IOSurfaceGetBytesPerRowOfPlane(surfRef, pl);
                const uint8_t *src = static_cast<const uint8_t *>(buf.contents());
                if (dst && src) {
                    size_t cp = (rowBytes < dstStride) ? rowBytes : dstStride;
                    for (uint32_t y = 0; y < h; ++y) {
                        std::memcpy(dst + y * dstStride, src + y * rowBytes, cp);
                    }
                }
                IOSurfaceUnlock(surfRef, 0, nullptr);
            }
            return IOSurfaceGetSeed(surfRef);
        };
        auto flushRectCb = [surfGuard, pl, rowBytes, bpp](const NvMtlBuffer &buf,
                                                          uint32_t rx, uint32_t ry,
                                                          uint32_t rw, uint32_t rh) -> uint32_t {
            IOSurfaceRef surfRef = static_cast<IOSurfaceRef>(const_cast<void *>(surfGuard.get()));
            if (IOSurfaceLock(surfRef, 0, nullptr) == kIOReturnSuccess) {
                uint8_t *dst = static_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surfRef, pl));
                size_t dstStride = IOSurfaceGetBytesPerRowOfPlane(surfRef, pl);
                const uint8_t *src = static_cast<const uint8_t *>(buf.contents());
                if (dst && src && rw > 0U && rh > 0U) {
                    size_t xOff = static_cast<size_t>(rx) * bpp;
                    size_t cp = (xOff < dstStride && xOff < rowBytes)
                                    ? std::min<size_t>(static_cast<size_t>(rw) * bpp,
                                                       std::min(dstStride - xOff, rowBytes - xOff))
                                    : 0U;
                    for (uint32_t row = 0; row < rh; ++row) {
                        uint32_t y = ry + row;
                        std::memcpy(dst + y * dstStride + xOff, src + y * rowBytes + xOff, cp);
                    }
                }
                IOSurfaceUnlock(surfRef, 0, nullptr);
            }
            return IOSurfaceGetSeed(surfRef);
        };
        auto loadCb = [surfGuard, pl, h, rowBytes](const NvMtlBuffer &buf, uint32_t *outSeed) -> bool {
            IOSurfaceRef surfRef = static_cast<IOSurfaceRef>(const_cast<void *>(surfGuard.get()));
            if (IOSurfaceLock(surfRef, kIOSurfaceLockReadOnly, nullptr) != kIOReturnSuccess) {
                return false;
            }
            const uint8_t *src = static_cast<const uint8_t *>(IOSurfaceGetBaseAddressOfPlane(surfRef, pl));
            size_t srcStride = IOSurfaceGetBytesPerRowOfPlane(surfRef, pl);
            uint8_t *dst = static_cast<uint8_t *>(buf.contents());
            bool ok = (src != nullptr && dst != nullptr);
            if (ok) {
                size_t cp = (rowBytes < srcStride) ? rowBytes : srcStride;
                for (uint32_t y = 0; y < h; ++y) {
                    std::memcpy(dst + y * rowBytes, src + y * srcStride, cp);
                }
            }
            uint32_t seed = IOSurfaceGetSeed(surfRef);
            IOSurfaceUnlock(surfRef, kIOSurfaceLockReadOnly, nullptr);
            if (outSeed) *outSeed = seed;
            return ok;
        };
        t->setIOSurfaceSync(staging, std::move(flushCb), std::move(loadCb), std::move(seedFn),
                            false, static_cast<uint32_t>(rowBytes), std::move(flushRectCb));
    }
    return [[NVMTLTexture alloc] initWithDevice:self
                                        backend:std::move(t)
                                      iosurface:iosurface
                                          plane:plane
                                         format:desc.pixelFormat
                                          usage:desc.usage];
}
- (NVMTLLibrary *)newDefaultLibrary {
    return [self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:nil];
}
- (NVMTLLibrary *)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    NSURL *url = bundle ? [bundle URLForResource:@"default" withExtension:@"metallib"] : nil;
    if (!url) {
        if (error) {
            *error = [NSError errorWithDomain:@"NVPascalMTL" code:-1
                                     userInfo:@{NSLocalizedDescriptionKey: @"default.metallib not found in bundle"}];
        }
        return nil;
    }
    return [self newLibraryWithURL:url error:error];
}
- (NVMTLLibrary *)newLibraryWithFile:(NSString *)filepath error:(NSError **)error {
    if (!filepath) return nil;
    NSData *data = [NSData dataWithContentsOfFile:filepath options:0 error:error];
    if (!data) return nil;
    dispatch_data_t dd = dispatch_data_create(data.bytes, data.length, dispatch_get_main_queue(), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return [self newLibraryWithData:dd error:error];
}
- (NVMTLLibrary *)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    if (!url) return nil;
    NSData *data = [NSData dataWithContentsOfURL:url options:0 error:error];
    if (!data) return nil;
    dispatch_data_t dd = dispatch_data_create(data.bytes, data.length, dispatch_get_main_queue(), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return [self newLibraryWithData:dd error:error];
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                                           error:(NSError **)error {
    if (!descriptor || !descriptor.functionGraphs || descriptor.functionGraphs.count == 0) {
        if (error) {
            *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                     userInfo:@{NSLocalizedDescriptionKey: @"Invalid or empty stitched descriptor"}];
        }
        return nil;
    }

    NSMutableDictionary<NSString *, NVMTLFunction *> *fnByName = [NSMutableDictionary dictionary];
    for (id<MTLFunction> f in descriptor.functions) {
        if ([f isKindOfClass:[NVMTLFunction class]] && f.name) {
            fnByName[f.name] = (NVMTLFunction *)f;
        }
    }

    std::vector<NvAirStitchGraphSpec> specs;
    for (id g in descriptor.functionGraphs) {
        if (!g) continue;
        NSString *gName = [g respondsToSelector:@selector(functionName)] ? [g functionName] : nil;
        if (!gName) continue;
        id outNode = [g respondsToSelector:@selector(outputNode)] ? [g valueForKey:@"outputNode"] : nil;
        NSArray *spiNodes = (!outNode && [g respondsToSelector:@selector(nodes)])
                                ? [g valueForKey:@"nodes"]
                                : nil;

        NvAirStitchGraphSpec spec;
        spec.outputFnName = [gName UTF8String];

        if (outNode) {
            spec.outputStage = NvAirStage::Fragment;
            std::unordered_map<const void *, uint32_t> visitedNodeIdx;
            std::function<int(id)> visitNode = [&](id node) -> int {
                if (!node) return -1;
                const void *key = (__bridge const void *)node;
                auto it = visitedNodeIdx.find(key);
                if (it != visitedNodeIdx.end()) return static_cast<int>(it->second);
                if (![node respondsToSelector:@selector(arguments)] || ![node respondsToSelector:@selector(name)]) return -1;
                NSArray *args = [node arguments];
                std::vector<NvAirStitchArgSpec> argSpecs;
                argSpecs.reserve(args.count);
                for (id a in args) {
                    if ([a isKindOfClass:[MTLFunctionStitchingInputNode class]]) {
                        argSpecs.push_back(NvAirStitchArgSpec(true, static_cast<uint32_t>([(MTLFunctionStitchingInputNode *)a argumentIndex])));
                    } else {
                        int depIdx = visitNode(a);
                        if (depIdx < 0) return -1;
                        argSpecs.push_back(NvAirStitchArgSpec(false, static_cast<uint32_t>(depIdx)));
                    }
                }
                NSString *fnName = [node name];
                NVMTLFunction *mtlFn = fnName ? fnByName[fnName] : nil;
                if (!mtlFn || ![mtlFn backend] || [mtlFn backend]->bitcode().empty()) return -1;
                NvAirStitchNodeSpec ns;
                ns.fnName  = [fnName UTF8String];
                ns.bitcode = [mtlFn backend]->bitcode();
                ns.args    = std::move(argSpecs);
                uint32_t idx = static_cast<uint32_t>(spec.nodes.size());
                spec.nodes.push_back(std::move(ns));
                visitedNodeIdx[key] = idx;
                return static_cast<int>(idx);
            };

            int rootIdx = visitNode(outNode);
            if (rootIdx < 0) {
                if (error) {
                    *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                             userInfo:@{NSLocalizedDescriptionKey: @"Unable to resolve stitched function graph nodes"}];
                }
                return nil;
            }
            spec.outputNodeIndex = static_cast<uint32_t>(rootIdx);
            specs.push_back(std::move(spec));
        } else if (spiNodes && spiNodes.count > 0) {
            // CoreImage / SPI compute kernel stitching graph (MTLFunctionStitchingGraphSPI).
            spec.outputStage = NvAirStage::Compute;
            spec.preserveResourceBindings = true;

            Class clsEarlyRet = NSClassFromString(@"MTLFunctionStitchingEarlyReturnNode");
            Class clsFnNode   = NSClassFromString(@"MTLFunctionStitchingFunctionNode");
            Class clsTid      = NSClassFromString(@"MTLFunctionStitchingBuiltinThreadPositionInGrid");
            Class clsBufAddr  = NSClassFromString(@"MTLFunctionStitchingInputBufferAddress");
            Class clsTex      = NSClassFromString(@"MTLFunctionStitchingInputTexture");
            Class clsSamp     = NSClassFromString(@"MTLFunctionStitchingInputSampler");

            std::unordered_map<const void *, uint32_t> visitedNodeIdx;
            bool ok = true;

            std::function<int(id)> addOrGetFnNode = [&](id node) -> int {
                if (!node) return -1;
                const void *key = (__bridge const void *)node;
                auto it = visitedNodeIdx.find(key);
                if (it != visitedNodeIdx.end()) return static_cast<int>(it->second);
                if (clsEarlyRet && [node isKindOfClass:clsEarlyRet]) {
                    id condNode = [node valueForKey:@"condition"];
                    int condIdx = addOrGetFnNode(condNode);
                    if (condIdx < 0) return -1;
                    NvAirStitchNodeSpec ns;
                    ns.isEarlyReturn = true;
                    ns.condNodeIndex = static_cast<uint32_t>(condIdx);
                    uint32_t idx = static_cast<uint32_t>(spec.nodes.size());
                    spec.nodes.push_back(std::move(ns));
                    visitedNodeIdx[key] = idx;
                    return static_cast<int>(idx);
                }
                if (!(clsFnNode && [node isKindOfClass:clsFnNode]) &&
                    (![node respondsToSelector:@selector(arguments)] || ![node respondsToSelector:@selector(name)])) {
                    return -1;
                }
                NSArray *args = [node arguments];
                std::vector<NvAirStitchArgSpec> argSpecs;
                argSpecs.reserve(args.count);
                for (id a in args) {
                    if (clsTid && [a isKindOfClass:clsTid]) {
                        argSpecs.emplace_back(NvAirStitchArgKind::ThreadPosInGrid, 0U);
                    } else if (clsBufAddr && [a isKindOfClass:clsBufAddr]) {
                        uint32_t bIdx = static_cast<uint32_t>([[a valueForKey:@"bindIndex"] unsignedLongValue]);
                        uint32_t bOff = static_cast<uint32_t>([[a valueForKey:@"byteOffset"] unsignedLongValue]);
                        bool deref    = [[a valueForKey:@"dereference"] boolValue];
                        argSpecs.emplace_back(NvAirStitchArgKind::BufferAddress, bIdx, bOff, deref);
                    } else if (clsTex && [a isKindOfClass:clsTex]) {
                        uint32_t bIdx = static_cast<uint32_t>([[a valueForKey:@"bindIndex"] unsignedLongValue]);
                        argSpecs.emplace_back(NvAirStitchArgKind::Texture, bIdx);
                    } else if (clsSamp && [a isKindOfClass:clsSamp]) {
                        uint32_t bIdx = static_cast<uint32_t>([[a valueForKey:@"bindIndex"] unsignedLongValue]);
                        argSpecs.emplace_back(NvAirStitchArgKind::Sampler, bIdx);
                    } else if ([a isKindOfClass:[MTLFunctionStitchingInputNode class]]) {
                        uint32_t iIdx = static_cast<uint32_t>([(MTLFunctionStitchingInputNode *)a argumentIndex]);
                        argSpecs.emplace_back(NvAirStitchArgKind::Input, iIdx);
                    } else {
                        int depIdx = addOrGetFnNode(a);
                        if (depIdx < 0) return -1;
                        argSpecs.emplace_back(NvAirStitchArgKind::NodeRef, static_cast<uint32_t>(depIdx));
                    }
                }
                NSString *fnName = [node name];
                NVMTLFunction *mtlFn = fnName ? fnByName[fnName] : nil;
                if (!mtlFn || ![mtlFn backend] || [mtlFn backend]->bitcode().empty()) return -1;
                NvAirStitchNodeSpec ns;
                ns.fnName  = [fnName UTF8String];
                ns.bitcode = [mtlFn backend]->bitcode();
                ns.args    = std::move(argSpecs);
                uint32_t idx = static_cast<uint32_t>(spec.nodes.size());
                spec.nodes.push_back(std::move(ns));
                visitedNodeIdx[key] = idx;
                return static_cast<int>(idx);
            };

            for (id n in spiNodes) {
                if (addOrGetFnNode(n) < 0) { ok = false; break; }
            }
            if (!ok || spec.nodes.empty()) {
                if (error) {
                    *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                             userInfo:@{NSLocalizedDescriptionKey: @"Unable to resolve SPI stitched compute graph nodes"}];
                }
                return nil;
            }
            spec.outputNodeIndex = static_cast<uint32_t>(spec.nodes.size() - 1U);
            specs.push_back(std::move(spec));
        }
    }

    std::string errStr;
    auto lib = NvMtlLibrary::createFromStitchedGraphs(std::move(specs), &errStr);
    if (!lib) {
        if (error) {
            *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                     userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:errStr.c_str()]}];
        }
        return nil;
    }
    return (id<MTLLibrary>)[[NVMTLLibrary alloc] initWithDevice:self backend:std::move(lib)];
}
- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                       completionHandler:(void (^)(id<MTLLibrary>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:descriptor error:&err];
    if (completionHandler) completionHandler(lib, err);
}
- (id<MTLLibrary>)newLibraryWithStitchedDescriptorSPI:(id)descriptor error:(NSError **)error {
    if ([descriptor isKindOfClass:[MTLStitchedLibraryDescriptor class]] ||
        ([descriptor respondsToSelector:@selector(functionGraphs)] &&
         [descriptor respondsToSelector:@selector(functions)])) {
        return [self newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:error];
    }
    if (error) {
        *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                 userInfo:@{NSLocalizedDescriptionKey: @"Invalid stitched SPI descriptor"}];
    }
    return nil;
}
- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)name functions:(NSArray *)functions error:(NSError **)error {
    (void)name; (void)functions;
    if (error) {
        *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                 userInfo:@{NSLocalizedDescriptionKey: @"DAG libraries not yet supported"}];
    }
    return nil;
}
- (id<MTLLibrary>)newLibraryWithCIFilters:(NSArray *)filters
                  imageFilterFunctionInfo:(const void *)info
                                    error:(NSError **)error {
    (void)info;
    if (!filters || filters.count == 0) {
        if (error) {
            *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                     userInfo:@{NSLocalizedDescriptionKey: @"Empty CIFilter function list"}];
        }
        return nil;
    }

    // Check that all elements are NVMTLFunction with valid bitcode.
    for (id obj in filters) {
        if (![obj isKindOfClass:[NVMTLFunction class]]) {
            if (error) {
                *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                         userInfo:@{NSLocalizedDescriptionKey: @"Non-NVMTLFunction passed to CIFilter library builder"}];
            }
            return nil;
        }
        NVMTLFunction *f = (NVMTLFunction *)obj;
        if (![f backend] || [f backend]->bitcode().empty()) {
            if (error) {
                *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                         userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Missing bitcode for CIFilter function %@", f.name ?: @"(null)"]}];
            }
            return nil;
        }
    }

    // Lower CoreImage's linear fused visible-function pipeline (from
    // newLibraryWithImageFilterFunctionsSPI:imageFilterFunctionInfo:error:)
    // into an NvAirStitchGraphSpec matching CoreImage's buffer-0 ABI:
    //   buf0 + 0  : float4 outputRect
    //   buf0 + 16 : float4x4 transform (64 B)
    //   buf0 + 80 : sequential 16-byte uniform params for generator/filter nodes
    NvAirStitchGraphSpec spec;
    spec.outputFnName             = "ciKernelMain";
    spec.outputStage              = NvAirStage::Compute;
    spec.preserveResourceBindings = true;

    uint32_t dcNodeIdx        = UINT32_MAX;
    uint32_t lastColorNodeIdx = UINT32_MAX;
    uint32_t uniformOff       = 80U;

    for (NVMTLFunction *mtlFn in filters) {
        NSString *fnName = mtlFn.name;
        if (!fnName) {
            if (error) {
                *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                         userInfo:@{NSLocalizedDescriptionKey: @"Unnamed CIFilter function"}];
            }
            return nil;
        }

        NvAirStitchNodeSpec ns;
        ns.fnName  = [fnName UTF8String];
        ns.bitcode = [mtlFn backend]->bitcode();

        if ([fnName isEqualToString:@"_ci_early_out"]) {
            ns.args.emplace_back(NvAirStitchArgKind::ThreadPosInGrid, 0U);
            ns.args.emplace_back(NvAirStitchArgKind::BufferAddress, 0U, 16U, true);
            uint32_t condIdx = static_cast<uint32_t>(spec.nodes.size());
            spec.nodes.push_back(std::move(ns));

            NvAirStitchNodeSpec er;
            er.isEarlyReturn = true;
            er.condNodeIndex = condIdx;
            spec.nodes.push_back(std::move(er));
            continue;
        } else if ([fnName isEqualToString:@"_ci_init_destcoord"]) {
            ns.args.emplace_back(NvAirStitchArgKind::ThreadPosInGrid, 0U);
            ns.args.emplace_back(NvAirStitchArgKind::BufferAddress, 0U, 0U, true);
            ns.args.emplace_back(NvAirStitchArgKind::BufferAddress, 0U, 16U, true);
            dcNodeIdx = static_cast<uint32_t>(spec.nodes.size());
            spec.nodes.push_back(std::move(ns));
            continue;
        } else if ([fnName isEqualToString:@"_ci_fill"]) {
            if (dcNodeIdx == UINT32_MAX) {
                if (error) {
                    *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                             userInfo:@{NSLocalizedDescriptionKey: @"_ci_fill before _ci_init_destcoord"}];
                }
                return nil;
            }
            ns.args.emplace_back(NvAirStitchArgKind::BufferAddress, 0U, uniformOff, true);
            ns.args.emplace_back(NvAirStitchArgKind::NodeRef, dcNodeIdx);
            uniformOff += 16U;
            lastColorNodeIdx = static_cast<uint32_t>(spec.nodes.size());
            spec.nodes.push_back(std::move(ns));
            continue;
        } else if ([fnName isEqualToString:@"_ci_colormatrixdiag"]) {
            if (lastColorNodeIdx == UINT32_MAX || dcNodeIdx == UINT32_MAX) {
                if (error) {
                    *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                             userInfo:@{NSLocalizedDescriptionKey: @"_ci_colormatrixdiag missing input nodes"}];
                }
                return nil;
            }
            ns.args.emplace_back(NvAirStitchArgKind::NodeRef, lastColorNodeIdx);
            ns.args.emplace_back(NvAirStitchArgKind::BufferAddress, 0U, uniformOff, true);
            ns.args.emplace_back(NvAirStitchArgKind::NodeRef, dcNodeIdx);
            uniformOff += 16U;
            lastColorNodeIdx = static_cast<uint32_t>(spec.nodes.size());
            spec.nodes.push_back(std::move(ns));
            continue;
        } else if ([fnName isEqualToString:@"_ci_colormatrix3x4"]) {
            if (lastColorNodeIdx == UINT32_MAX || dcNodeIdx == UINT32_MAX) {
                if (error) {
                    *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                             userInfo:@{NSLocalizedDescriptionKey: @"_ci_colormatrix3x4 missing input nodes"}];
                }
                return nil;
            }
            ns.args.emplace_back(NvAirStitchArgKind::NodeRef, lastColorNodeIdx);
            ns.args.emplace_back(NvAirStitchArgKind::BufferAddress, 0U, uniformOff, true);
            ns.args.emplace_back(NvAirStitchArgKind::BufferAddress, 0U, uniformOff + 16U, true);
            ns.args.emplace_back(NvAirStitchArgKind::BufferAddress, 0U, uniformOff + 32U, true);
            ns.args.emplace_back(NvAirStitchArgKind::NodeRef, dcNodeIdx);
            uniformOff += 48U;
            lastColorNodeIdx = static_cast<uint32_t>(spec.nodes.size());
            spec.nodes.push_back(std::move(ns));
            continue;
        } else if ([fnName isEqualToString:@"_ci_lin_to_srgb"] ||
                   [fnName isEqualToString:@"_ci_srgb_to_lin"] ||
                   [fnName isEqualToString:@"_ci_clamp_to_alpha"] ||
                   [fnName isEqualToString:@"_ci_premul"] ||
                   [fnName isEqualToString:@"_ci_unpremul"] ||
                   [fnName isEqualToString:@"_ci_aaaa"] ||
                   [fnName isEqualToString:@"_ci_rrrr"] ||
                   [fnName isEqualToString:@"_ci_000r"] ||
                   [fnName isEqualToString:@"_ci_rrr1"] ||
                   [fnName isEqualToString:@"_ci_r001"] ||
                   [fnName isEqualToString:@"_ci_rg01"] ||
                   [fnName isEqualToString:@"_ci_a001"] ||
                   [fnName isEqualToString:@"_ci_aaa1"]) {
            if (lastColorNodeIdx == UINT32_MAX || dcNodeIdx == UINT32_MAX) {
                if (error) {
                    *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                             userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"%@ missing input nodes", fnName]}];
                }
                return nil;
            }
            ns.args.emplace_back(NvAirStitchArgKind::NodeRef, lastColorNodeIdx);
            ns.args.emplace_back(NvAirStitchArgKind::NodeRef, dcNodeIdx);
            lastColorNodeIdx = static_cast<uint32_t>(spec.nodes.size());
            spec.nodes.push_back(std::move(ns));
            continue;
        } else if ([fnName isEqualToString:@"_ci_write_pixel"]) {
            if (lastColorNodeIdx == UINT32_MAX) {
                if (error) {
                    *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                             userInfo:@{NSLocalizedDescriptionKey: @"_ci_write_pixel missing color input node"}];
                }
                return nil;
            }
            ns.args.emplace_back(NvAirStitchArgKind::Texture, 0U);
            ns.args.emplace_back(NvAirStitchArgKind::NodeRef, lastColorNodeIdx);
            ns.args.emplace_back(NvAirStitchArgKind::ThreadPosInGrid, 0U);
            ns.args.emplace_back(NvAirStitchArgKind::BufferAddress, 0U, 0U, true);
            spec.outputNodeIndex = static_cast<uint32_t>(spec.nodes.size());
            spec.nodes.push_back(std::move(ns));
            continue;
        }

        if (std::getenv("NVMTL_DEBUG")) {
            std::fprintf(stderr, "[NVMTL] unsupported CIFilter stitch function: %s\n", [fnName UTF8String]);
        }
        if (error) {
            *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                     userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"Unsupported CIFilter stitch function: %@", fnName]}];
        }
        return nil;
    }

    if (spec.nodes.empty()) {
        if (error) {
            *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                     userInfo:@{NSLocalizedDescriptionKey: @"CIFilter stitch graph empty"}];
        }
        return nil;
    }
    if (spec.outputNodeIndex >= spec.nodes.size()) {
        spec.outputNodeIndex = static_cast<uint32_t>(spec.nodes.size() - 1U);
    }

    std::vector<NvAirStitchGraphSpec> specs;
    specs.push_back(std::move(spec));
    std::string errStr;
    auto lib = NvMtlLibrary::createFromStitchedGraphs(std::move(specs), &errStr);
    if (!lib) {
        if (error) {
            *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                     userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:errStr.c_str()]}];
        }
        return nil;
    }
    return (id<MTLLibrary>)[[NVMTLLibrary alloc] initWithDevice:self backend:std::move(lib)];
}
- (id<MTLLibrary>)newLibraryWithImageFilterFunctionsSPI:(NSArray *)functions
                               imageFilterFunctionInfo:(const void *)info
                                                 error:(NSError **)error {
    return [self newLibraryWithCIFilters:functions imageFilterFunctionInfo:info error:error];
}
static NvAirStage mtlFnTypeToAirStage(MTLFunctionType ft) {
    switch (ft) {
    case MTLFunctionTypeVertex:   return NvAirStage::Vertex;
    case MTLFunctionTypeFragment: return NvAirStage::Fragment;
    case MTLFunctionTypeKernel:   return NvAirStage::Compute;
    case MTLFunctionTypeVisible:  return NvAirStage::Visible;
    default:                      return NvAirStage::Unknown;
    }
}

static void extractRawBitcodeBytes(const uint8_t *p, size_t sz, std::vector<uint8_t> &out) {
    out.clear();
    if (!p || sz == 0) return;
    // Unwrap LLVM bitcode wrapper (magic 0x0B17C0DE LE: de c0 17 0b) if present.
    if (sz >= 20 && p[0] == 0xDE && p[1] == 0xC0 && p[2] == 0x17 && p[3] == 0x0B) {
        uint32_t bcOff = 0, bcLen = 0;
        std::memcpy(&bcOff, p + 8, 4);
        std::memcpy(&bcLen, p + 12, 4);
        if (bcOff >= 20 && static_cast<size_t>(bcOff) + bcLen <= sz && bcLen >= 4) {
            out.assign(p + bcOff, p + bcOff + bcLen);
            return;
        }
    }
    out.assign(p, p + sz);
}

- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source
                               options:(MTLCompileOptions *)options
                                 error:(NSError **)error {
    if (!_dev || !source) return nil;
    id<MTLLibrary> rawLib = nil;
    NSError *compErr = nil;
    @try {
        // Delegate MSL -> AIR compilation to macOS's built-in _MTLDevice / MTLCompilerService.xpc.
        rawLib = [super newLibraryWithSource:source options:options error:&compErr];
    } @catch (NSException *ex) {
        if (error) {
            NSString *msg = [NSString stringWithFormat:@"MSL compiler exception: %@: %@", ex.name, ex.reason];
            *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4 userInfo:@{NSLocalizedDescriptionKey: msg}];
        }
        return nil;
    }
    if (!rawLib) {
        if (error) *error = compErr;
        return nil;
    }
    if ([rawLib isKindOfClass:[NVMTLLibrary class]]) {
        return rawLib;
    }

    std::vector<NvMetallibFunction> entries;
    NSArray<NSString *> *names = [rawLib functionNames];
    for (NSString *fnName in names) {
        id<MTLFunction> fn = [rawLib newFunctionWithName:fnName];
        if (!fn) continue;
        NvAirStage st = mtlFnTypeToAirStage(fn.functionType);
        if (st == NvAirStage::Unknown) continue;
        if (![fn respondsToSelector:@selector(bitcodeData)]) continue;
        dispatch_data_t dd = ((dispatch_data_t (*)(id, SEL))objc_msgSend)(fn, @selector(bitcodeData));
        if (!dd) continue;
        const void *ptr = nullptr;
        size_t sz = 0;
        dispatch_data_t map = dispatch_data_create_map(dd, &ptr, &sz);
        (void)map;
        if (!ptr || sz == 0) continue;

        NvMetallibFunction e {};
        e.name = fnName.UTF8String ? fnName.UTF8String : "";
        e.stage = st;
        extractRawBitcodeBytes(static_cast<const uint8_t *>(ptr), sz, e.bitcode);
        e.bitcodeSize = e.bitcode.size();
        if (!e.name.empty() && !e.bitcode.empty()) {
            entries.push_back(std::move(e));
        }
    }

    std::string errStr;
    auto lib = NvMtlLibrary::createFromEntries(std::move(entries), &errStr);
    if (!lib) {
        if (error) {
            *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                     userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:errStr.c_str()]}];
        }
        return nil;
    }
    return (id<MTLLibrary>)[[NVMTLLibrary alloc] initWithDevice:self backend:std::move(lib)];
}
- (void)newLibraryWithSource:(NSString *)source
                     options:(MTLCompileOptions *)options
           completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    NSError *err = nil;
    id<MTLLibrary> lib = [self newLibraryWithSource:source options:options error:&err];
    if (completionHandler) completionHandler(lib, err);
}
- (id<MTLLibrary>)newLibraryWithFunctionArray:(NSArray *)functions error:(NSError **)error {
    (void)functions;
    if (error) {
        *error = [NSError errorWithDomain:@"NVPascalMTL" code:-4
                                 userInfo:@{NSLocalizedDescriptionKey: @"Function array library not yet supported"}];
    }
    return nil;
}
- (NVMTLLibrary *)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    if (!_dev || !data) return nil;
    const void *ptr = nullptr;
    size_t sz = 0;
    dispatch_data_t map = dispatch_data_create_map(data, &ptr, &sz);
    (void)map;
    std::string err;
    auto lib = NvMtlLibrary::createFromMetallib(static_cast<const uint8_t *>(ptr), sz, &err);
    if (!lib && error) {
        *error = [NSError errorWithDomain:@"NVPascalMTL" code:-1
                                 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:err.c_str()]}];
        return nil;
    }
    return lib ? [[NVMTLLibrary alloc] initWithDevice:self backend:std::move(lib)] : nil;
}
- (NVMTLComputePipelineState *)newComputePipelineStateWithFunction:(NVMTLFunction *)fn error:(NSError **)error {
    if (!_dev || !fn) return nil;
    std::string err;
    auto pipe = _dev->newComputePipeline([fn backend], &err);
    if (!pipe && error) {
        *error = [NSError errorWithDomain:@"NVPascalMTL" code:-2
                                 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:err.c_str()]}];
        return nil;
    }
    return pipe ? [[NVMTLComputePipelineState alloc] initWithDevice:self backend:std::move(pipe)] : nil;
}
- (NVMTLComputePipelineState *)newComputePipelineStateWithFunction:(NVMTLFunction *)fn
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    return [self newComputePipelineStateWithFunction:fn error:error];
}
- (void)newComputePipelineStateWithFunction:(NVMTLFunction *)fn
                          completionHandler:(void (^)(id<MTLComputePipelineState>, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLComputePipelineState> pso = (id<MTLComputePipelineState>)[self newComputePipelineStateWithFunction:fn error:&err];
    if (completionHandler) completionHandler(pso, err);
}
- (void)newComputePipelineStateWithFunction:(NVMTLFunction *)fn
                                    options:(MTLPipelineOption)options
                          completionHandler:(void (^)(id<MTLComputePipelineState>, MTLComputePipelineReflection *, NSError *))completionHandler {
    (void)options;
    NSError *err = nil;
    id<MTLComputePipelineState> pso = (id<MTLComputePipelineState>)[self newComputePipelineStateWithFunction:fn error:&err];
    if (completionHandler) completionHandler(pso, nil, err);
}
- (NVMTLComputePipelineState *)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!descriptor || !descriptor.computeFunction) return nil;
    return [self newComputePipelineStateWithFunction:(NVMTLFunction *)descriptor.computeFunction error:error];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor
                                      options:(MTLPipelineOption)options
                            completionHandler:(void (^)(id<MTLComputePipelineState>, MTLComputePipelineReflection *, NSError *))completionHandler {
    NSError *err = nil;
    id<MTLComputePipelineState> pso = (id<MTLComputePipelineState>)[self newComputePipelineStateWithDescriptor:descriptor options:options reflection:nil error:&err];
    if (completionHandler) completionHandler(pso, nil, err);
}
- (NVMTLRenderPipelineState *)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc error:(NSError **)error {
    if (!_dev || !desc) return nil;
    NVMTLFunction *vf = (NVMTLFunction *)desc.vertexFunction;
    NVMTLFunction *ff = (NVMTLFunction *)desc.fragmentFunction;
    std::string err;

    NvMtlRenderPipelineDesc vkDesc;
    MTLRenderPipelineColorAttachmentDescriptor *ca0 = desc.colorAttachments[0];
    MTLPixelFormat pf = ca0 ? ca0.pixelFormat : MTLPixelFormatRGBA8Unorm;
    vkDesc.colorFormat = toVkAnyPixelFormat(pf);
    MTLPixelFormat dsPf = desc.depthAttachmentPixelFormat;
    if (dsPf == MTLPixelFormatInvalid) dsPf = desc.stencilAttachmentPixelFormat;
    vkDesc.depthStencilFormat = toVkDepthStencilFormat(dsPf);
    vkDesc.sampleCount        = static_cast<uint32_t>(desc.rasterSampleCount ? desc.rasterSampleCount : 1);
    vkDesc.hasResolve         = (vkDesc.sampleCount > 1U);
    if (ca0) {
        vkDesc.blendEnable         = ca0.isBlendingEnabled;
        vkDesc.srcColorBlendFactor = toVkBlendFactor(ca0.sourceRGBBlendFactor);
        vkDesc.dstColorBlendFactor = toVkBlendFactor(ca0.destinationRGBBlendFactor);
        vkDesc.colorBlendOp        = toVkBlendOp(ca0.rgbBlendOperation);
        vkDesc.srcAlphaBlendFactor = toVkBlendFactor(ca0.sourceAlphaBlendFactor);
        vkDesc.dstAlphaBlendFactor = toVkBlendFactor(ca0.destinationAlphaBlendFactor);
        vkDesc.alphaBlendOp        = toVkBlendOp(ca0.alphaBlendOperation);
        vkDesc.colorWriteMask      = static_cast<uint32_t>(ca0.writeMask & 0xF);
    }
    if (desc.vertexDescriptor) {
        for (NSUInteger b = 0; b < 31; ++b) {
            MTLVertexBufferLayoutDescriptor *lay = desc.vertexDescriptor.layouts[b];
            if (lay && (lay.stride > 0 || lay.stepFunction == MTLVertexStepFunctionConstant)) {
                VkVertexInputRate rate = (lay.stepFunction == MTLVertexStepFunctionPerVertex)
                                             ? VK_VERTEX_INPUT_RATE_VERTEX
                                             : VK_VERTEX_INPUT_RATE_INSTANCE;
                vkDesc.vertexBindings.push_back({static_cast<uint32_t>(b), static_cast<uint32_t>(lay.stride), rate});
            }
        }
        for (NSUInteger a = 0; a < 31; ++a) {
            MTLVertexAttributeDescriptor *attr = desc.vertexDescriptor.attributes[a];
            if (attr && attr.format != MTLVertexFormatInvalid) {
                vkDesc.vertexAttributes.push_back({static_cast<uint32_t>(a),
                                                   static_cast<uint32_t>(attr.bufferIndex),
                                                   toVkVertexFormat(attr.format),
                                                   static_cast<uint32_t>(attr.offset)});
            }
        }
    }

    auto pipe = _dev->newRenderPipelineEx(vf ? [vf backend] : nullptr,
                                          ff ? [ff backend] : nullptr,
                                          vkDesc,
                                          &err);
    if (!pipe && error) {
        *error = [NSError errorWithDomain:@"NVPascalMTL" code:-3
                                 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:err.c_str()]}];
        return nil;
    }
    return pipe ? [[NVMTLRenderPipelineState alloc] initWithDevice:self backend:std::move(pipe)] : nil;
}
- (NVMTLRenderPipelineState *)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    return [self newRenderPipelineStateWithDescriptor:desc error:error];
}
- (BOOL)supportsFamily:(MTLGPUFamily)gpuFamily {
    switch (gpuFamily) {
    case MTLGPUFamilyMac2:
    case MTLGPUFamilyCommon1:
    case MTLGPUFamilyCommon2:
        return YES;
    default:
        return NO;
    }
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet {
    switch (featureSet) {
    case MTLFeatureSet_macOS_GPUFamily1_v1:
    case MTLFeatureSet_macOS_GPUFamily1_v2:
    case MTLFeatureSet_macOS_GPUFamily1_v3:
    case MTLFeatureSet_macOS_GPUFamily1_v4:
    case MTLFeatureSet_macOS_GPUFamily2_v1:
        return YES;
    default:
        return NO;
    }
}
#pragma clang diagnostic pop
- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount {
    return (sampleCount == 1 || sampleCount == 4);
}
- (BOOL)supportsSampleCount:(NSUInteger)sampleCount {
    return (sampleCount == 1 || sampleCount == 4);
}
- (BOOL)isDepth24Stencil8PixelFormatSupported { return YES; }
- (BOOL)isBCTextureCompressionSupported { return YES; }
- (BOOL)isFloat32FilteringSupported { return YES; }
- (BOOL)isMsaa32bSupported:(NSUInteger)sampleCount { return (sampleCount == 1 || sampleCount == 4); }
- (BOOL)areProgrammableSamplePositionsSupported { return NO; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 256; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 256; }
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType pixelFormat:(MTLPixelFormat)pixelFormat sampleCount:(NSUInteger)sampleCount { (void)textureType; (void)pixelFormat; (void)sampleCount; return MTLSizeMake(0, 0, 0); }
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)textureType pixelFormat:(MTLPixelFormat)pixelFormat sampleCount:(NSUInteger)sampleCount sparsePageSize:(MTLSparsePageSize)sparsePageSize { (void)textureType; (void)pixelFormat; (void)sampleCount; (void)sparsePageSize; return MTLSizeMake(0, 0, 0); }
- (NSUInteger)singleFPConfig { return 0x1F; }
- (NSUInteger)halfFPConfig { return 0x1F; }
- (NSUInteger)doubleFPConfig { return 0; }
- (BOOL)metalAssertionsEnabled { return NO; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { (void)enabled; }
- (BOOL)supportPriorityBand { return YES; }
- (BOOL)isSystemDefaultDevice { return YES; }
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)descriptor maxCommandCount:(NSUInteger)maxCount options:(MTLResourceOptions)options { (void)descriptor; (void)maxCount; (void)options; return nil; }
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)descriptor maxCount:(NSUInteger)maxCount options:(MTLResourceOptions)options { (void)descriptor; (void)maxCount; (void)options; return nil; }
- (id)newIndirectArgumentBufferLayoutWithStructType:(MTLStructType *)structType { (void)structType; return nil; }
- (id)newIndirectComputeCommandEncoderWithBuffer:(id<MTLBuffer>)buffer { (void)buffer; return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id<MTLBuffer>)buffer { (void)buffer; return nil; }
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor { (void)descriptor; return nil; }
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor { (void)descriptor; return nil; }
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)pointer length:(NSUInteger)length deallocator:(void (^)(void *, NSUInteger))deallocator descriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow { (void)pointer; (void)length; (void)deallocator; (void)descriptor; (void)offset; (void)bytesPerRow; return nil; }
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)pointer length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow { (void)pointer; (void)length; (void)descriptor; (void)offset; (void)bytesPerRow; return nil; }
@end
