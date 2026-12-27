KEXT_NAME   := NVPascalFB
BUILD_DIR   := build
BUNDLE      := $(BUILD_DIR)/$(KEXT_NAME).kext
CONTENTS    := $(BUNDLE)/Contents
MACOS_DIR   := $(CONTENTS)/MacOS
OBJS        := $(BUILD_DIR)/$(KEXT_NAME).o \
               $(BUILD_DIR)/NVPascalAGDC.o \
               $(BUILD_DIR)/NVPascalDisp.o \
               $(BUILD_DIR)/NVPascalVbios.o
BINARY      := $(MACOS_DIR)/$(KEXT_NAME)
TEST_BIN    := $(BUILD_DIR)/nv_m6_vbios_test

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

.PHONY: all kext test run-test clean

all: $(BINARY) $(TEST_BIN)

kext: $(BINARY)

$(BUILD_DIR)/NVPascalVbios.o: NVPascalVbios.cpp NVPascalVbios.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalVbios.cpp -o $@

$(BUILD_DIR)/NVPascalDisp.o: NVPascalDisp.cpp NVPascalDisp.hpp NVPascalVbios.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalDisp.cpp -o $@

$(BUILD_DIR)/NVPascalAGDC.o: NVPascalAGDC.cpp NVPascalAGDC.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalAGDC.cpp -o $@

$(BUILD_DIR)/$(KEXT_NAME).o: NVPascalFB.cpp NVPascalFB.hpp NVPascalAGDC.hpp NVPascalDisp.hpp NVPascalVbios.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c NVPascalFB.cpp -o $@

$(BINARY): $(OBJS) Info.plist
	mkdir -p $(MACOS_DIR)
	cp Info.plist $(CONTENTS)/Info.plist
	$(CLANGXX) $(KEXT_LDFLAGS) $(OBJS) -o $(BINARY)
	$(DSYMUTIL) $(BINARY) -o $(BUILD_DIR)/$(KEXT_NAME).kext.dSYM
	file $(BINARY)

$(TEST_BIN): tests/nv_m6_vbios_test.cpp NVPascalVbios.cpp NVPascalVbios.hpp NVPascalDisp.cpp NVPascalDisp.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(USER_CFLAGS) tests/nv_m6_vbios_test.cpp NVPascalVbios.cpp NVPascalDisp.cpp -o $(TEST_BIN)

test: $(TEST_BIN)

run-test: $(TEST_BIN)
	./$(TEST_BIN)

clean:
	rm -rf $(BUILD_DIR)
