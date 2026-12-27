#import <Foundation/Foundation.h>
#include <cstdio>

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            std::fprintf(stderr, "Usage: %s <path/to/NVMTLDriver.bundle>\n", argv[0]);
            return 1;
        }
        NSString *path = [NSString stringWithUTF8String:argv[1]];
        NSBundle *bundle = [NSBundle bundleWithPath:path];
        if (!bundle || ![bundle load]) {
            std::fprintf(stderr, "[FAIL] Failed to load bundle: %s\n", argv[1]);
            return 2;
        }
        Class cls = [bundle principalClass];
        if (!cls || ![NSStringFromClass(cls) isEqualToString:@"NVMTLDevice"]) {
            std::fprintf(stderr, "[FAIL] Unexpected principalClass\n");
            return 3;
        }
        if (![cls instancesRespondToSelector:@selector(newCommandQueue)] ||
            ![cls instancesRespondToSelector:@selector(newTextureWithDescriptor:)] ||
            ![cls instancesRespondToSelector:@selector(newRenderPipelineStateWithDescriptor:error:)]) {
            std::fprintf(stderr, "[FAIL] NVMTLDevice missing required Metal selectors\n");
            return 4;
        }
        std::printf("[PASS] Loaded NVMTLDriver.bundle (x86_64): principalClass=%s selectors verified\n",
                    [NSStringFromClass(cls) UTF8String]);
    }
    return 0;
}
