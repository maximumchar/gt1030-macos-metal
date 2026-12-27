KEXT_NAME   := NVPascalCore
BUNDLE_ID   := com.ashish.driver.NVPascalCore
BUILD_DIR   := build
BUNDLE      := $(BUILD_DIR)/$(KEXT_NAME).kext
CONTENTS    := $(BUNDLE)/Contents
MACOS_DIR   := $(CONTENTS)/MacOS
OBJS        := $(BUILD_DIR)/$(KEXT_NAME).o \
               $(BUILD_DIR)/NVPascalFirmware.o \
               $(BUILD_DIR)/NVPascalAcr.o \
               $(BUILD_DIR)/NVPascalPmu.o \
               $(BUILD_DIR)/NVPascalGr.o \
               $(BUILD_DIR)/NVPascalMemory.o \
               $(BUILD_DIR)/NVPascalFifo.o \
               $(BUILD_DIR)/NVPascalUserClient.o
BINARY      := $(MACOS_DIR)/$(KEXT_NAME)
TEST_BIN    := $(BUILD_DIR)/nv_m3_test
PERF_BIN    := $(BUILD_DIR)/nv_perf_gate
CLK_BIN     := $(BUILD_DIR)/nv_pmu_clk

SDK         := $(shell xcrun --sdk macosx --show-sdk-path)
CLANGXX     := $(shell xcrun --sdk macosx --find clang++)
DSYMUTIL    := $(shell xcrun --sdk macosx --find dsymutil)

ARCH_FLAGS  := -arch x86_64 -mmacosx-version-min=15.5

KEXT_CFLAGS := $(ARCH_FLAGS) -mkernel -nostdlib -fno-builtin -fno-exceptions -fno-rtti -fapple-kext \
               -Wall -Wextra -Wframe-larger-than=2048 -Wno-deprecated-declarations -Wno-inconsistent-missing-override -O2 -g \
               -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
               -I$(SDK)/System/Library/Frameworks/Kernel.framework/Headers \
               -I$(SDK)/System/Library/Frameworks/Kernel.framework/PrivateHeaders

KEXT_LDFLAGS := $(ARCH_FLAGS) -Xlinker -kext -nostdlib

USER_CFLAGS  := $(ARCH_FLAGS) -std=c++17 -Wall -Wextra -O2 -g -I. -isysroot $(SDK)
USER_LDFLAGS := $(ARCH_FLAGS) -isysroot $(SDK) -framework IOKit -framework CoreFoundation

TARGET_HOST := <user>@<target-ip>
TARGET_DIR  := /Library/Extensions

.PHONY: all test_cli deploy load unload logs run-test clean

all: $(BINARY) $(TEST_BIN) $(PERF_BIN) $(CLK_BIN)

$(BUILD_DIR)/$(KEXT_NAME).o: NVPascalCore.cpp NVPascalCore.hpp NVPascalFirmware.hpp NVPascalAcr.hpp NVPascalPmu.hpp NVPascalGr.hpp NVPascalMemory.hpp NVPascalFifo.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalCore.cpp -o $@

$(BUILD_DIR)/NVPascalFirmware.o: NVPascalFirmware.cpp NVPascalFirmware.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalFirmware.cpp -o $@

$(BUILD_DIR)/NVPascalAcr.o: NVPascalAcr.cpp NVPascalAcr.hpp NVPascalCore.hpp NVPascalFirmware.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalAcr.cpp -o $@

$(BUILD_DIR)/NVPascalPmu.o: NVPascalPmu.cpp NVPascalPmu.hpp NVPascalAcr.hpp NVPascalCore.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalPmu.cpp -o $@

$(BUILD_DIR)/NVPascalGr.o: NVPascalGr.cpp NVPascalGr.hpp NVPascalAcr.hpp NVPascalCore.hpp NVPascalFirmware.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalGr.cpp -o $@

$(BUILD_DIR)/NVPascalMemory.o: NVPascalMemory.cpp NVPascalMemory.hpp NVPascalCore.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalMemory.cpp -o $@

$(BUILD_DIR)/NVPascalFifo.o: NVPascalFifo.cpp NVPascalFifo.hpp NVPascalMemory.hpp NVPascalCore.hpp NVPascalFirmware.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalFifo.cpp -o $@

$(BUILD_DIR)/NVPascalUserClient.o: NVPascalUserClient.cpp NVPascalUserClient.hpp NVPascalUapi.hpp NVPascalCore.hpp NVPascalFifo.hpp NVPascalGr.hpp NVPascalMemory.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalUserClient.cpp -o $@

$(BINARY): $(OBJS) Info.plist
	mkdir -p $(MACOS_DIR)
	cp Info.plist $(CONTENTS)/Info.plist
	$(CLANGXX) $(KEXT_LDFLAGS) $(OBJS) -o $(BINARY)
	$(DSYMUTIL) $(BINARY) -o $(BUILD_DIR)/$(KEXT_NAME).kext.dSYM
	file $(BINARY)

$(TEST_BIN): tests/nv_m3_test.cpp NVPascalUapi.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(USER_CFLAGS) tests/nv_m3_test.cpp -o $(TEST_BIN) $(USER_LDFLAGS)
	file $(TEST_BIN)

$(PERF_BIN): tests/nv_perf_gate.cpp NVPascalUapi.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(USER_CFLAGS) tests/nv_perf_gate.cpp -o $(PERF_BIN) $(USER_LDFLAGS)
	file $(PERF_BIN)

$(CLK_BIN): tests/nv_pmu_clk.cpp NVPascalUapi.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(USER_CFLAGS) tests/nv_pmu_clk.cpp -o $(CLK_BIN) $(USER_LDFLAGS)
	file $(CLK_BIN)

test_cli: $(TEST_BIN)

deploy: all
	ssh $(TARGET_HOST) "rm -rf /tmp/$(KEXT_NAME).kext.stage /tmp/nv_m3_test"
	scp -r $(BUNDLE) $(TARGET_HOST):/tmp/$(KEXT_NAME).kext.stage
	scp $(TEST_BIN) $(TARGET_HOST):/tmp/nv_m3_test
	ssh -t $(TARGET_HOST) "sudo rm -rf /tmp/$(KEXT_NAME).kext $(TARGET_DIR)/$(KEXT_NAME).kext && sudo mv /tmp/$(KEXT_NAME).kext.stage $(TARGET_DIR)/$(KEXT_NAME).kext && sudo chown -R root:wheel $(TARGET_DIR)/$(KEXT_NAME).kext && sudo chmod -R 755 $(TARGET_DIR)/$(KEXT_NAME).kext && chmod +x /tmp/nv_m3_test"

load: deploy
	ssh -t $(TARGET_HOST) "sudo kmutil load -p $(TARGET_DIR)/$(KEXT_NAME).kext"

unload:
	ssh -t $(TARGET_HOST) "sudo kmutil unload -b $(BUNDLE_ID)"

run-test: $(TEST_BIN)
	scp $(TEST_BIN) $(TARGET_HOST):/tmp/nv_m3_test
	ssh $(TARGET_HOST) "chmod +x /tmp/nv_m3_test && /tmp/nv_m3_test"

logs:
	ssh -t $(TARGET_HOST) "sudo dmesg | grep NVPascalCore"

clean:
	rm -rf $(BUILD_DIR)
