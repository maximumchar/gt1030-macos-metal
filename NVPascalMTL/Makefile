BUNDLE_NAME := NVMTLDriver
BUILD_DIR   := build
BUNDLE      := $(BUILD_DIR)/$(BUNDLE_NAME).bundle
CONTENTS    := $(BUNDLE)/Contents
MACOS_DIR   := $(CONTENTS)/MacOS
BINARY      := $(MACOS_DIR)/$(BUNDLE_NAME)
TEST_BIN    := $(BUILD_DIR)/nv_m5_air_test
AIR_VAL     := $(BUILD_DIR)/nv_air_validate
BUNDLE_TEST := $(BUILD_DIR)/nv_m5_bundle_test
LIVE_TEST   := $(BUILD_DIR)/nv_m5_live_test

SDK         := $(shell xcrun --sdk macosx --show-sdk-path)
CLANGXX     := $(shell xcrun --sdk macosx --find clang++)

ARCH_X86    := -arch x86_64 -mmacosx-version-min=15.0
INCS        := -Iinclude -I../m4_deps/x86_64/include -I/opt/homebrew/include
CXXFLAGS    := $(ARCH_X86) -std=c++17 -O2 -Wall -Wextra -fPIC $(INCS) -isysroot $(SDK)
OBJCXX      := $(CXXFLAGS) -fobjc-arc

.PHONY: all bundle test run-test clean

all: $(BINARY) $(TEST_BIN) $(BUNDLE_TEST) $(LIVE_TEST)

bundle: $(BINARY)

$(BUILD_DIR)/NVPascalAir.o: src/NVPascalAir.cpp include/NVPascalAir.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(CXXFLAGS) -c src/NVPascalAir.cpp -o $@

$(BUILD_DIR)/NVPascalVkMetal.o: src/NVPascalVkMetal.cpp include/NVPascalVkMetal.hpp include/NVPascalAir.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(CXXFLAGS) -c src/NVPascalVkMetal.cpp -o $@

$(BUILD_DIR)/NVMTLPlugin.o: src/NVMTLPlugin.mm include/NVPascalVkMetal.hpp include/NVPascalAir.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(OBJCXX) -c src/NVMTLPlugin.mm -o $@

$(BINARY): $(BUILD_DIR)/NVPascalAir.o $(BUILD_DIR)/NVPascalVkMetal.o $(BUILD_DIR)/NVMTLPlugin.o Info.plist
	mkdir -p $(MACOS_DIR) $(CONTENTS)/Resources
	cp Info.plist $(CONTENTS)/Info.plist
	$(CLANGXX) $(ARCH_X86) -bundle -Wl,-rpath,@loader_path \
		-Wl,-U,_OBJC_CLASS_\$$__MTLDevice -Wl,-U,_OBJC_METACLASS_\$$__MTLDevice \
		-Wl,-U,_OBJC_CLASS_\$$__MTLCommandQueue -Wl,-U,_OBJC_METACLASS_\$$__MTLCommandQueue \
		-Wl,-U,_OBJC_CLASS_\$$__MTLCommandBuffer -Wl,-U,_OBJC_METACLASS_\$$__MTLCommandBuffer \
		-Wl,-U,_OBJC_CLASS_\$$__MTLCommandEncoder -Wl,-U,_OBJC_METACLASS_\$$__MTLCommandEncoder \
		-Wl,-U,_OBJC_CLASS_\$$__MTLResource -Wl,-U,_OBJC_METACLASS_\$$__MTLResource \
		-Wl,-U,_OBJC_CLASS_\$$__MTLLibrary -Wl,-U,_OBJC_METACLASS_\$$__MTLLibrary \
		-Wl,-U,_OBJC_CLASS_\$$__MTLFunction -Wl,-U,_OBJC_METACLASS_\$$__MTLFunction \
		-Wl,-U,_OBJC_CLASS_\$$__MTLComputePipelineState -Wl,-U,_OBJC_METACLASS_\$$__MTLComputePipelineState \
		-Wl,-U,_OBJC_CLASS_\$$__MTLRenderPipelineState -Wl,-U,_OBJC_METACLASS_\$$__MTLRenderPipelineState \
		-Wl,-U,_OBJC_CLASS_\$$__MTLSamplerState -Wl,-U,_OBJC_METACLASS_\$$__MTLSamplerState \
		-Wl,-U,_OBJC_CLASS_\$$__MTLDepthStencilState -Wl,-U,_OBJC_METACLASS_\$$__MTLDepthStencilState \
		-isysroot $(SDK) \
		$(BUILD_DIR)/NVPascalAir.o $(BUILD_DIR)/NVPascalVkMetal.o $(BUILD_DIR)/NVMTLPlugin.o \
		-framework Foundation -framework Metal -framework IOSurface -framework IOKit -ldl -o $@
	cp ../m4_bundle/lib/libvulkan.1.dylib $(MACOS_DIR)/libvulkan.1.dylib
	cp ../m4_bundle/lib/libvulkan_nouveau.dylib $(MACOS_DIR)/libvulkan_nouveau.dylib
	cp ../m4_bundle/lib/libdrm.2.dylib $(MACOS_DIR)/libdrm.2.dylib
	printf '{\n    "ICD": {\n        "api_version": "1.4.368",\n        "library_arch": "64",\n        "library_path": "../MacOS/libvulkan_nouveau.dylib"\n    },\n    "file_format_version": "1.0.1"\n}\n' > $(CONTENTS)/Resources/nouveau_icd.x86_64.json
	codesign --force --sign - $(MACOS_DIR)/libdrm.2.dylib
	codesign --force --sign - $(MACOS_DIR)/libvulkan.1.dylib
	codesign --force --sign - $(MACOS_DIR)/libvulkan_nouveau.dylib
	codesign --force --sign - $(BINARY)
	codesign --force --sign - $(BUNDLE)
	codesign --verify --deep --strict $(BUNDLE)
	file $@

$(TEST_BIN): tests/nv_m5_air_test.cpp src/NVPascalAir.cpp src/NVPascalVkMetal.cpp include/NVPascalAir.hpp include/NVPascalVkMetal.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(CXXFLAGS) -Wl,-rpath,@executable_path/../../m4_bundle/lib \
		tests/nv_m5_air_test.cpp src/NVPascalAir.cpp src/NVPascalVkMetal.cpp -ldl -o $@

$(BUNDLE_TEST): tests/nv_m5_bundle_test.mm $(BINARY)
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(OBJCXX) tests/nv_m5_bundle_test.mm -framework Foundation -o $@

$(LIVE_TEST): tests/nv_m5_live_test.mm $(BINARY)
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(OBJCXX) tests/nv_m5_live_test.mm -framework Foundation -framework Metal -framework IOSurface -o $@

$(AIR_VAL): tests/nv_air_validate.cpp src/NVPascalAir.cpp include/NVPascalAir.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(CXXFLAGS) tests/nv_air_validate.cpp src/NVPascalAir.cpp -o $@

test: $(TEST_BIN) $(AIR_VAL) $(BUNDLE_TEST) $(LIVE_TEST)

clean:
	rm -rf $(BUILD_DIR)
