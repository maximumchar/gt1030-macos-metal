KEXT_NAME   := HeadlessConsoleFix
BUILD_DIR   := build
BUNDLE      := $(BUILD_DIR)/$(KEXT_NAME).kext
CONTENTS    := $(BUNDLE)/Contents
MACOS_DIR   := $(CONTENTS)/MacOS
OBJ         := $(BUILD_DIR)/$(KEXT_NAME).o
BINARY      := $(MACOS_DIR)/$(KEXT_NAME)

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

.PHONY: all kext clean

all: $(BINARY)

kext: $(BINARY)

$(OBJ): HeadlessConsoleFix.cpp HeadlessConsoleFix.hpp
	mkdir -p $(BUILD_DIR)
	$(CLANGXX) $(KEXT_CFLAGS) -c HeadlessConsoleFix.cpp -o $@

$(BINARY): $(OBJ) Info.plist
	mkdir -p $(MACOS_DIR)
	cp Info.plist $(CONTENTS)/Info.plist
	$(CLANGXX) $(KEXT_LDFLAGS) $(OBJ) -o $(BINARY)
	$(DSYMUTIL) $(BINARY) -o $(BUILD_DIR)/$(KEXT_NAME).kext.dSYM
	file $(BINARY)

clean:
	rm -rf $(BUILD_DIR)
