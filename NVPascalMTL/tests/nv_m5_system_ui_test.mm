#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/runtime.h>

#include <cstdio>

extern "C" void MTLAddDevice(id<MTLDevice>);

int main(int argc, const char **argv) {
    @autoreleasepool {
        Method dnr = class_getInstanceMethod([NSObject class], @selector(doesNotRecognizeSelector:));
        method_setImplementation(dnr, imp_implementationWithBlock(^(id selfObj, SEL sel) {
            std::fprintf(stderr, "[UNRECOGNIZED] -[%s %s]\n",
                         class_getName([selfObj class]), sel_getName(sel));
            std::fflush(stderr);
            _exit(42);
        }));

        const char *bundlePath = (argc >= 2) ? argv[1] : "/Users/<user>/gt1030_stage/m5_live/NVMTLDriver.bundle";
        (void)MTLCopyAllDevices();
        NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
        if (!b || ![b load]) {
            std::fprintf(stderr, "[FAIL] Could not load bundle %s\n", bundlePath);
            return 2;
        }
        id dev = [[[b principalClass] alloc] init];
        if (!dev) {
            std::fprintf(stderr, "[FAIL] Failed to alloc NVMTLDevice\n");
            return 3;
        }
        MTLAddDevice(dev);

        NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
        std::printf("[PASS] MTLCopyAllDevices count=%lu\n", (unsigned long)devs.count);

        [NSApplication sharedApplication];
        NSViewController *vc = [[NSViewController alloc] init];
        NSVisualEffectView *vev = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, 128, 128)];
        vev.wantsLayer = YES;
        vc.view = vev;
        NSCollectionView *cv = [[NSCollectionView alloc] initWithFrame:NSMakeRect(0, 0, 128, 128)];
        [vev addSubview:cv];
        NSWindow *win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 128, 128)
                                                    styleMask:NSWindowStyleMaskTitled
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        [win setContentView:vc.view];
        [win orderFront:nil];
        [win displayIfNeeded];
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
        std::printf("[PASS] AppKit NSVisualEffectView + NSCollectionView ok\n");

        CAMetalLayer *ml = [CAMetalLayer layer];
        ml.device = dev;
        ml.pixelFormat = MTLPixelFormatBGRA8Unorm;
        ml.framebufferOnly = NO;
        ml.frame = CGRectMake(0, 0, 64, 64);
        std::printf("[PASS] CAMetalLayer setup ok (%p)\n", (__bridge void *)ml);

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        CARenderer *cr = [CARenderer rendererWithMTLTexture:tex options:@{kCARendererColorSpace: (__bridge id)CGColorSpaceCreateDeviceRGB()}];
        CALayer *root = [CALayer layer];
        root.bounds = CGRectMake(0, 0, 64, 64);
        root.backgroundColor = CGColorGetConstantColor(kCGColorWhite);
        cr.layer = root;
        cr.bounds = CGRectMake(0, 0, 64, 64);
        [cr beginFrameAtTime:CACurrentMediaTime() timeStamp:nullptr];
        [cr addUpdateRect:CGRectMake(0, 0, 64, 64)];
        [cr render];
        [cr endFrame];
        std::printf("[PASS] CARenderer render ok\n");

        CIContext *ci = [CIContext contextWithMTLDevice:dev];
        CIImage *img = [CIImage imageWithColor:[CIColor colorWithRed:0.2 green:0.8 blue:0.4 alpha:1.0]];
        CIImage *blur = [img imageByApplyingGaussianBlurWithSigma:2.0];
        CGImageRef cg = [ci createCGImage:blur fromRect:CGRectMake(0, 0, 64, 64)];
        std::printf("[%s] CIContext createCGImage=%p\n", cg ? "PASS" : "FAIL", (void *)cg);
        if (cg) CGImageRelease(cg);
    }
    return 0;
}
