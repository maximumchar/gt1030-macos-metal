#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#define REQUIRE(cond, msg)                                                      \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, msg); \
            return 1;                                                           \
        }                                                                       \
    } while (0)

@protocol NVPascalPluginPrincipal <NSObject>
- (instancetype)initWithAcceleratorPort:(uint32_t)port;
@end

static id<MTLDevice> loadTargetDevice(bool systemWide, const char *bundlePath) {
    if (systemWide) {
        NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
        return devs.count ? devs[0] : nil;
    }
    NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
    if (!b) return nil;
    NSError *err = nil;
    if (![b loadAndReturnError:&err]) {
        std::fprintf(stderr, "Bundle load failed: %s\n", err.localizedDescription.UTF8String);
        return nil;
    }
    Class cls = [b principalClass];
    if (!cls) return nil;
    return ((id(*)(id, SEL, uint32_t))objc_msgSend)([cls alloc], @selector(initWithAcceleratorPort:), 0U);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        bool systemWide = false;
        const char *bundlePath = nullptr;
        const char *libPath    = nullptr;
        for (int i = 1; i < argc; ++i) {
            if (std::strcmp(argv[i], "--system") == 0) systemWide = true;
            else if (!bundlePath && !systemWide) bundlePath = argv[i];
            else if (!libPath) libPath = argv[i];
        }
        if ((!systemWide && !bundlePath) || !libPath) {
            std::fprintf(stderr, "Usage: %s [--system | <bundle>] <p3_shaders.metallib>\n", argv[0]);
            return 2;
        }

        id<MTLDevice> dev = loadTargetDevice(systemWide, bundlePath);
        REQUIRE(dev != nil, "MTLDevice acquired");
        std::printf("[INFO] P3 Device: %s\n", dev.name.UTF8String);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:[NSString stringWithUTF8String:libPath]]
                                              error:&err];
        REQUIRE(lib != nil, err ? err.localizedDescription.UTF8String : "newLibraryWithURL failed");

        id<MTLCommandQueue> q = [dev newCommandQueue];
        REQUIRE(q != nil, "newCommandQueue");

        // -----------------------------------------------------------------
        // 1. Multi-buffer compute + setBytes + if/else/phi + float math
        // -----------------------------------------------------------------
        {
            id<MTLFunction> kfn = [lib newFunctionWithName:@"k_saxpy_branch"];
            REQUIRE(kfn != nil, "k_saxpy_branch function");
            id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:kfn error:&err];
            REQUIRE(cps != nil, err ? err.localizedDescription.UTF8String : "compute pso");

            constexpr uint32_t kCount = 512;
            id<MTLBuffer> bOut = [dev newBufferWithLength:kCount * sizeof(float) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bX   = [dev newBufferWithLength:kCount * sizeof(float) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bY   = [dev newBufferWithLength:kCount * sizeof(float) options:MTLResourceStorageModeShared];
            REQUIRE(bOut && bX && bY, "compute buffers");

            float *px = static_cast<float *>(bX.contents);
            float *py = static_cast<float *>(bY.contents);
            float *po = static_cast<float *>(bOut.contents);
            for (uint32_t i = 0; i < kCount; ++i) {
                px[i] = static_cast<float>(i) * 0.25f - 10.0f;
                py[i] = static_cast<float>(i % 17) * 1.5f;
                po[i] = -999.0f;
            }
            struct Params {
                float scale;
                float bias;
                uint32_t thr;
                uint32_t pad;
            } params {2.75f, 100.5f, 256U, 0U};

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:bOut offset:0 atIndex:0];
            [ce setBuffer:bX offset:0 atIndex:1];
            [ce setBuffer:bY offset:0 atIndex:2];
            [ce setBytes:&params length:sizeof(params) atIndex:3];
            [ce dispatchThreadgroups:MTLSizeMake(kCount / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            REQUIRE(cb.status == MTLCommandBufferStatusCompleted, "compute cb completed");

            for (uint32_t i = 0; i < kCount; ++i) {
                float expected = (i < params.thr) ? (params.scale * px[i] + py[i]) : (px[i] * 0.5f + params.bias);
                if (std::fabs(po[i] - expected) > 1e-4f) {
                    std::fprintf(stderr, "[FAIL] compute mismatch at %u: got=%f expected=%f\n", i, po[i], expected);
                    return 1;
                }
            }
            std::printf("[PASS] P3 Compute (4 buffers, setBytes, branch+PHI, float math): %u/%u verified\n",
                        kCount, kCount);
        }

        // -----------------------------------------------------------------
        // 2. Indexed Draw + MTLVertexDescriptor + Blending + LoadActionLoad
        // -----------------------------------------------------------------
        {
            id<MTLFunction> vfn = [lib newFunctionWithName:@"v_quad"];
            id<MTLFunction> ffn = [lib newFunctionWithName:@"f_vcol"];
            REQUIRE(vfn && ffn, "v_quad / f_vcol functions");

            MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
            vd.attributes[0].format      = MTLVertexFormatFloat2;
            vd.attributes[0].offset      = 0;
            vd.attributes[0].bufferIndex = 0;
            vd.attributes[1].format      = MTLVertexFormatFloat4;
            vd.attributes[1].offset      = 8;
            vd.attributes[1].bufferIndex = 0;
            vd.layouts[0].stride         = 24;
            vd.layouts[0].stepFunction   = MTLVertexStepFunctionPerVertex;

            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction   = vfn;
            rpd.fragmentFunction = ffn;
            rpd.vertexDescriptor = vd;
            rpd.colorAttachments[0].pixelFormat                 = MTLPixelFormatRGBA8Unorm;
            rpd.colorAttachments[0].blendingEnabled             = YES;
            rpd.colorAttachments[0].sourceRGBBlendFactor        = MTLBlendFactorSourceAlpha;
            rpd.colorAttachments[0].destinationRGBBlendFactor   = MTLBlendFactorOneMinusSourceAlpha;
            rpd.colorAttachments[0].rgbBlendOperation           = MTLBlendOperationAdd;
            rpd.colorAttachments[0].sourceAlphaBlendFactor      = MTLBlendFactorOne;
            rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
            rpd.colorAttachments[0].alphaBlendOperation         = MTLBlendOperationAdd;

            id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            REQUIRE(rps != nil, err ? err.localizedDescription.UTF8String : "render v_quad pso");

            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:32 height:32 mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
            REQUIRE(rt != nil, "render target texture");

            struct Vertex {
                float x, y;
                float r, g, b, a;
            };
            // Left half quad [-0.95, -0.05] x [-0.9, 0.9]
            Vertex verts[4] = {
                {-0.95f, -0.9f, 1.0f, 0.0f, 0.0f, 0.5f},
                {-0.05f, -0.9f, 1.0f, 0.0f, 0.0f, 0.5f},
                {-0.95f,  0.9f, 1.0f, 0.0f, 0.0f, 0.5f},
                {-0.05f,  0.9f, 1.0f, 0.0f, 0.0f, 0.5f},
            };
            uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
            id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ibuf = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
            REQUIRE(vbuf && ibuf, "vertex/index buffers");

            float zeroShift[2]  = {0.0f, 0.0f};
            float rightShift[2] = {1.0f, 0.0f}; // moves left half cleanly to [0.05, 0.95] right half
            float fragMul       = 1.0f;

            // Pass 1: Clear blue (0, 0, 1, 1) and draw blended 50% red on left half
            id<MTLCommandBuffer> cb = [q commandBuffer];
            {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
                rp.colorAttachments[0].texture     = rt;
                rp.colorAttachments[0].loadAction  = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor  = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                [re setRenderPipelineState:rps];
                [re setVertexBuffer:vbuf offset:0 atIndex:0];
                [re setVertexBytes:zeroShift length:sizeof(zeroShift) atIndex:2];
                [re setFragmentBytes:&fragMul length:sizeof(fragMul) atIndex:0];
                [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                               indexCount:6
                                indexType:MTLIndexTypeUInt16
                              indexBuffer:ibuf
                        indexBufferOffset:0];
                [re endEncoding];
            }
            // Pass 2: Load existing pixels and draw shifted quad on right half with 0.5x color mul
            {
                float halfMul = 0.5f;
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
                rp.colorAttachments[0].texture     = rt;
                rp.colorAttachments[0].loadAction  = MTLLoadActionLoad;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
                [re setRenderPipelineState:rps];
                [re setVertexBuffer:vbuf offset:0 atIndex:0];
                [re setVertexBytes:rightShift length:sizeof(rightShift) atIndex:2];
                [re setFragmentBytes:&halfMul length:sizeof(halfMul) atIndex:0];
                [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                               indexCount:6
                                indexType:MTLIndexTypeUInt16
                              indexBuffer:ibuf
                        indexBufferOffset:0];
                [re endEncoding];
            }
            [cb commit];
            [cb waitUntilCompleted];
            REQUIRE(cb.status == MTLCommandBufferStatusCompleted, "indexed/blend cb completed");

            std::vector<uint32_t> px(32 * 32, 0);
            [rt getBytes:px.data() bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
            uint32_t pCenter = px[16 * 32 + 16]; // untouched clear blue -> RGBA = 0xff ff 00 00 (LE: R=0, G=0, B=255, A=255 -> 0xffff0000)
            uint32_t pLeft   = px[16 * 32 + 8];  // blended 0.5 red + 0.5 blue -> R~128, G=0, B~128
            uint32_t pRight  = px[16 * 32 + 24]; // 0.5*1.0*0.5 red + 0.5 blue -> R~64, G=0, B~128
            auto chR = [](uint32_t p) { return static_cast<int>(p & 0xFFU); };
            auto chB = [](uint32_t p) { return static_cast<int>((p >> 16) & 0xFFU); };
            REQUIRE(chB(pCenter) > 240 && chR(pCenter) < 10, "center cleared blue");
            REQUIRE(std::abs(chR(pLeft) - 128) <= 4 && std::abs(chB(pLeft) - 128) <= 4, "left quad blended + preserved by LoadActionLoad");
            REQUIRE(std::abs(chR(pRight) - 64) <= 4 && std::abs(chB(pRight) - 128) <= 4, "right shifted quad blended");
            std::printf("[PASS] P3 Render (VertexDesc, IndexedDraw, Blend, LoadActionLoad): left=(R=%d,B=%d) center=(R=%d,B=%d) right=(R=%d,B=%d)\n",
                        chR(pLeft), chB(pLeft), chR(pCenter), chB(pCenter), chR(pRight), chB(pRight));
        }

        // -----------------------------------------------------------------
        // 3. Texture upload (replaceRegion + blit copyFromTexture) + air.sample_texture_2d
        // -----------------------------------------------------------------
        {
            id<MTLFunction> vfn = [lib newFunctionWithName:@"v_texquad"];
            id<MTLFunction> ffn = [lib newFunctionWithName:@"f_texsample"];
            REQUIRE(vfn && ffn, "v_texquad / f_texsample functions");

            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction   = vfn;
            rpd.fragmentFunction = ffn;
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
            REQUIRE(rps != nil, err ? err.localizedDescription.UTF8String : "texsample pso");

            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter    = MTLSamplerMinMagFilterNearest;
            sd.magFilter    = MTLSamplerMinMagFilterNearest;
            sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
            sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            REQUIRE(smp != nil, "sampler state");

            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:4 height:4 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> texSrc  = [dev newTextureWithDescriptor:td];
            id<MTLTexture> texCopy = [dev newTextureWithDescriptor:td];
            MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                           width:32 height:32 mipmapped:NO];
            rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> texOut = [dev newTextureWithDescriptor:rtd];
            REQUIRE(texSrc && texCopy && texOut, "textures allocated");

            // Fill 4x4 texSrc quadrants with distinct colors:
            // top-left=red, top-right=green, bottom-left=blue, bottom-right=yellow
            uint32_t pat[16];
            for (int y = 0; y < 4; ++y) {
                for (int x = 0; x < 4; ++x) {
                    bool rx = (x >= 2), by = (y >= 2);
                    uint32_t c = (!rx && !by) ? 0xFF0000FFU :
                                 ( rx && !by) ? 0xFF00FF00U :
                                 (!rx &&  by) ? 0xFFFF0000U : 0xFF00FFFFU;
                    pat[y * 4 + x] = c;
                }
            }
            [texSrc replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:pat bytesPerRow:16];

            uint16_t indices[6] = {0, 1, 2, 2, 1, 3};
            id<MTLBuffer> ibuf = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];

            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:texSrc toTexture:texCopy];
            [be endEncoding];

            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            rp.colorAttachments[0].texture     = texOut;
            rp.colorAttachments[0].loadAction  = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor  = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:rps];
            [re setFragmentTexture:texCopy atIndex:0];
            [re setFragmentSamplerState:smp atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ibuf indexBufferOffset:0];
            [re endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            REQUIRE(cb.status == MTLCommandBufferStatusCompleted, "texture sample cb completed");

            std::vector<uint32_t> outPx(32 * 32, 0);
            [texOut getBytes:outPx.data() bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
            uint32_t tl = outPx[8 * 32 + 8];
            uint32_t tr = outPx[8 * 32 + 24];
            uint32_t bl = outPx[24 * 32 + 8];
            uint32_t br = outPx[24 * 32 + 24];
            REQUIRE(tl == 0xFF0000FFU && tr == 0xFF00FF00U && bl == 0xFFFF0000U && br == 0xFF00FFFFU,
                    "sampled quadrants match CPU reference");
            std::printf("[PASS] P3 Textured Quad (replaceRegion, blit tex->tex, sample_texture_2d): tl=0x%08x tr=0x%08x bl=0x%08x br=0x%08x\n",
                        tl, tr, bl, br);
        }

        std::printf("[ALL PASS] Phase 3 Hardware Suite OK\n");
    }
    return 0;
}
