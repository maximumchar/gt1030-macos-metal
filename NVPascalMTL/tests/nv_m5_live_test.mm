#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstdint>
#include <cstring>

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 3) {
            std::fprintf(stderr, "Usage: %s <NVMTLDriver.bundle|--system> <shader.metallib> [vf_tri.metallib]\n", argv[0]);
            return 1;
        }
        id dev = nil;
        if (std::strcmp(argv[1], "--system") == 0) {
            NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
            std::printf("[INFO] MTLCopyAllDevices() count=%lu\n", (unsigned long)devs.count);
            for (id<MTLDevice> d in devs) {
                std::printf("  - %s (regID=0x%llx Mac2=%d headless=%d)\n",
                            [[d name] UTF8String],
                            (unsigned long long)[d registryID],
                            (int)[d supportsFamily:MTLGPUFamilyMac2],
                            (int)[d isHeadless]);
                if (!dev && [[d name] rangeOfString:@"NVIDIA"].location != NSNotFound) {
                    dev = d;
                }
            }
            if (!dev) {
                std::fprintf(stderr, "[FAIL] No NVIDIA device returned by MTLCopyAllDevices()\n");
                return 3;
            }
        } else {
            NSBundle *bundle = [NSBundle bundleWithPath:[NSString stringWithUTF8String:argv[1]]];
            if (!bundle || ![bundle load]) {
                std::fprintf(stderr, "[FAIL] Could not load %s\n", argv[1]);
                return 2;
            }
            dev = [[[bundle principalClass] alloc] init];
            if (!dev) {
                std::fprintf(stderr, "[FAIL] Failed to instantiate NVMTLDevice\n");
                return 3;
            }
        }
        std::printf("[PASS] M5 Device: %s (Mac2=%d)\n",
                    [[dev name] UTF8String], (int)[dev supportsFamily:MTLGPUFamilyMac2]);

        id queue = [dev newCommandQueue];
        if (!queue) { std::fprintf(stderr, "[FAIL] newCommandQueue\n"); return 4; }

        const uint32_t kCount = 256;
        const size_t kBytes = kCount * sizeof(uint32_t);
        id srcBuf = [dev newBufferWithLength:kBytes options:MTLResourceStorageModeShared];
        id dstBuf = [dev newBufferWithLength:kBytes options:MTLResourceStorageModeShared];
        id outBuf = [dev newBufferWithLength:kBytes options:MTLResourceStorageModeShared];
        if (!srcBuf || !dstBuf || !outBuf) { std::fprintf(stderr, "[FAIL] newBuffer\n"); return 5; }

        uint32_t *src = static_cast<uint32_t *>([srcBuf contents]);
        for (uint32_t i = 0; i < kCount; ++i) src[i] = i * 0x10001u;
        std::memset([dstBuf contents], 0, kBytes);
        std::memset([outBuf contents], 0, kBytes);

        // 1. Blit copy test
        id cb1 = [queue commandBuffer];
        id blit = [cb1 blitCommandEncoder];
        [blit copyFromBuffer:srcBuf sourceOffset:0 toBuffer:dstBuf destinationOffset:0 size:kBytes];
        [blit endEncoding];
        [cb1 commit];
        [cb1 waitUntilCompleted];
        const uint32_t *dst = static_cast<const uint32_t *>([dstBuf contents]);
        for (uint32_t i = 0; i < kCount; ++i) {
            if (dst[i] != src[i]) {
                std::fprintf(stderr, "[FAIL] Blit mismatch at %u: got=0x%08x exp=0x%08x\n", i, dst[i], src[i]);
                return 6;
            }
        }
        std::printf("[PASS] M5 Metal BlitEncoder copyFromBuffer:toBuffer: 256/256 words verified\n");

        // 2. Metal AIR -> SPIR-V -> NVK -> NAK -> GT 1030 Compute test
        NSData *libData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[2]]];
        if (!libData) { std::fprintf(stderr, "[FAIL] Read metallib\n"); return 7; }
        dispatch_data_t ddata = dispatch_data_create(libData.bytes, libData.length, dispatch_get_main_queue(), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError *err = nil;
        id lib = [dev newLibraryWithData:ddata error:&err];
        if (!lib) {
            std::fprintf(stderr, "[FAIL] newLibraryWithData: %s\n", err ? [[err localizedDescription] UTF8String] : "nil");
            return 8;
        }
        id fn = [lib newFunctionWithName:@"k_xor"];
        if (!fn) { std::fprintf(stderr, "[FAIL] newFunctionWithName k_xor\n"); return 9; }
        id pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!pso) {
            std::fprintf(stderr, "[FAIL] newComputePipelineState: %s\n", err ? [[err localizedDescription] UTF8String] : "nil");
            return 10;
        }
        id cb2 = [queue commandBuffer];
        id enc = [cb2 computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:outBuf offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [enc endEncoding];
        [cb2 commit];
        [cb2 waitUntilCompleted];

        const uint32_t *out = static_cast<const uint32_t *>([outBuf contents]);
        for (uint32_t i = 0; i < kCount; ++i) {
            uint32_t exp = (i * 0x10001u) ^ 0x1337C0DEu;
            if (out[i] != exp) {
                std::fprintf(stderr, "[FAIL] M5 Compute mismatch at %u: got=0x%08x exp=0x%08x\n", i, out[i], exp);
                return 11;
            }
        }
        std::printf("[PASS] M5 Metal ComputeEncoder (.metallib -> AIR -> SPIR-V -> NVK -> NAK -> GP108): 256/256 verified\n");

        // 3. Optional Metal 3D RenderCommandEncoder triangle test (<vf_tri.metallib>)
        if (argc >= 4) {
            NSData *vfData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:argv[3]]];
            if (!vfData) { std::fprintf(stderr, "[FAIL] Read vf_tri metallib\n"); return 12; }
            dispatch_data_t vfDisp = dispatch_data_create(vfData.bytes, vfData.length, dispatch_get_main_queue(), DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            id vfLib = [dev newLibraryWithData:vfDisp error:&err];
            if (!vfLib) {
                std::fprintf(stderr, "[FAIL] vf newLibraryWithData: %s\n", err ? [[err localizedDescription] UTF8String] : "nil");
                return 13;
            }
            id vfn = [vfLib newFunctionWithName:@"v_tri"];
            id ffn = [vfLib newFunctionWithName:@"f_green"];
            if (!vfn || !ffn) { std::fprintf(stderr, "[FAIL] Missing v_tri/f_green\n"); return 14; }

            MTLRenderPipelineDescriptor *rpDesc = [[MTLRenderPipelineDescriptor alloc] init];
            rpDesc.vertexFunction = vfn;
            rpDesc.fragmentFunction = ffn;
            rpDesc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            id rpso = [dev newRenderPipelineStateWithDescriptor:rpDesc error:&err];
            if (!rpso) {
                std::fprintf(stderr, "[FAIL] newRenderPipelineState: %s\n", err ? [[err localizedDescription] UTF8String] : "nil");
                return 15;
            }

            MTLTextureDescriptor *tDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                             width:64 height:64 mipmapped:NO];
            tDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id rtTex = [dev newTextureWithDescriptor:tDesc];
            id rbBuf = [dev newBufferWithLength:(64 * 64 * 4) options:MTLResourceStorageModeShared];
            if (!rtTex || !rbBuf) { std::fprintf(stderr, "[FAIL] newTexture/readback buffer\n"); return 16; }

            MTLRenderPassDescriptor *passDesc = [MTLRenderPassDescriptor renderPassDescriptor];
            passDesc.colorAttachments[0].texture = rtTex;
            passDesc.colorAttachments[0].loadAction = MTLLoadActionClear;
            passDesc.colorAttachments[0].storeAction = MTLStoreActionStore;
            passDesc.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

            id cb3 = [queue commandBuffer];
            id renc = [cb3 renderCommandEncoderWithDescriptor:passDesc];
            [renc setRenderPipelineState:rpso];
            [renc setViewport:(MTLViewport){0.0, 0.0, 64.0, 64.0, 0.0, 1.0}];
            [renc setScissorRect:(MTLScissorRect){0, 0, 64, 64}];
            [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [renc endEncoding];
            [cb3 commit];
            [cb3 waitUntilCompleted];

            id cb4 = [queue commandBuffer];
            id blit2 = [cb4 blitCommandEncoder];
            [blit2 copyFromTexture:rtTex sourceSlice:0 sourceLevel:0
                      sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1)
                          toBuffer:rbBuf destinationOffset:0
             destinationBytesPerRow:(64 * 4) destinationBytesPerImage:(64 * 64 * 4)];
            [blit2 endEncoding];
            [cb4 commit];
            [cb4 waitUntilCompleted];

            const uint32_t *px = static_cast<const uint32_t *>([rbBuf contents]);
            uint32_t inside = px[32 * 64 + 32];
            uint32_t outside = px[2 * 64 + 2];
            if (inside != 0xFF00FF00u || outside != 0xFF000000u) {
                std::fprintf(stderr, "[FAIL] M5 Render pixels mismatch: inside=0x%08x outside=0x%08x\n", inside, outside);
                return 17;
            }
            std::printf("[PASS] M5 Metal RenderCommandEncoder (.metallib -> AIR -> SPIR-V -> NVK -> 0xC197): inside=0x%08x outside=0x%08x\n",
                        inside, outside);

            // 4. IOSurface-backed BGRA8Unorm render + CPU readback test
            NSDictionary *surfProps = @{
                (id)kIOSurfaceWidth: @(64),
                (id)kIOSurfaceHeight: @(64),
                (id)kIOSurfaceBytesPerElement: @(4),
                (id)kIOSurfaceBytesPerRow: @(64 * 4),
                (id)kIOSurfacePixelFormat: @(0x42475241U), // 'BGRA'
            };
            IOSurfaceRef ioSurf = IOSurfaceCreate((__bridge CFDictionaryRef)surfProps);
            if (!ioSurf) { std::fprintf(stderr, "[FAIL] IOSurfaceCreate\n"); return 18; }
            MTLTextureDescriptor *bgraDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                width:64 height:64 mipmapped:NO];
            bgraDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id ioTex = [dev newTextureWithDescriptor:bgraDesc iosurface:ioSurf plane:0];
            if (!ioTex) { CFRelease(ioSurf); std::fprintf(stderr, "[FAIL] newTextureWithDescriptor:iosurface:\n"); return 19; }

            MTLRenderPipelineDescriptor *bgraRpd = [MTLRenderPipelineDescriptor new];
            bgraRpd.vertexFunction = vfn;
            bgraRpd.fragmentFunction = ffn;
            bgraRpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            id bgraPso = [dev newRenderPipelineStateWithDescriptor:bgraRpd error:&err];
            if (!bgraPso) { CFRelease(ioSurf); std::fprintf(stderr, "[FAIL] bgra rpso\n"); return 20; }

            MTLRenderPassDescriptor *bgraRp = [MTLRenderPassDescriptor renderPassDescriptor];
            bgraRp.colorAttachments[0].texture = ioTex;
            bgraRp.colorAttachments[0].loadAction = MTLLoadActionClear;
            bgraRp.colorAttachments[0].storeAction = MTLStoreActionStore;
            bgraRp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);

            id cbIo = [queue commandBuffer];
            id rencIo = [cbIo renderCommandEncoderWithDescriptor:bgraRp];
            [rencIo setRenderPipelineState:bgraPso];
            [rencIo setViewport:(MTLViewport){0.0, 0.0, 64.0, 64.0, 0.0, 1.0}];
            [rencIo setScissorRect:(MTLScissorRect){0, 0, 64, 64}];
            [rencIo drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [rencIo endEncoding];
            [cbIo commit];
            [cbIo waitUntilCompleted];

            uint32_t ioInside = 0, ioOutside = 0;
            if (IOSurfaceLock(ioSurf, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess) {
                const uint32_t *base = static_cast<const uint32_t *>(IOSurfaceGetBaseAddressOfPlane(ioSurf, 0));
                size_t pitchWords = IOSurfaceGetBytesPerRowOfPlane(ioSurf, 0) / 4U;
                ioInside = base[32 * pitchWords + 32];
                ioOutside = base[2 * pitchWords + 2];
                IOSurfaceUnlock(ioSurf, kIOSurfaceLockReadOnly, nullptr);
            }
            CFRelease(ioSurf);
            if (ioInside != 0xFF00FF00u || ioOutside != 0xFF000000u) {
                std::fprintf(stderr, "[FAIL] M5 IOSurface pixels mismatch: inside=0x%08x outside=0x%08x\n", ioInside, ioOutside);
                return 21;
            }
            std::printf("[PASS] M5 IOSurface Metal Render (BGRA8Unorm): inside=0x%08x outside=0x%08x\n",
                        ioInside, ioOutside);
        }
    }
    return 0;
}
