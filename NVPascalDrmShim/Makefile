PREFIX := $(abspath ../m4_deps/x86_64)
MESA_DIR := $(abspath ../mesa)
LIBELF_INC := /opt/homebrew/opt/libelf/include/libelf
CLANG := /usr/bin/clang
CLANGXX := /usr/bin/clang++
AR := /usr/bin/ar
RANLIB := /usr/bin/ranlib

CFLAGS_X86 := -arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -Wextra -fPIC
CXXFLAGS_X86 := -arch x86_64 -mmacosx-version-min=15.0 -std=c++17 -O2 -Wall -Wextra -fPIC

.PHONY: all install clean

all: build/libelf.a build/libdrm.2.4.133.dylib

build:
	mkdir -p build

build/libelf_mini.o: src/libelf_mini.c | build
	$(CLANG) $(CFLAGS_X86) -I$(LIBELF_INC) -I$(dir $(LIBELF_INC)) -c $< -o $@

build/libelf.a: build/libelf_mini.o
	rm -f $@
	$(AR) rcs $@ $<
	$(RANLIB) $@

build/nvpascal_drm_shim.o: src/nvpascal_drm_shim.cpp include/nvpascal_drm_shim.h | build
	$(CLANGXX) $(CXXFLAGS_X86) \
		-Iinclude \
		-I$(MESA_DIR)/include/drm-uapi \
		-I$(MESA_DIR)/subprojects/libdrm-2.4.133 \
		-I$(MESA_DIR)/src/nouveau/drm \
		-I$(abspath ../NVPascalCore) \
		-c $< -o $@

build/libdrm.2.4.133.dylib: build/nvpascal_drm_shim.o
	$(CLANGXX) -arch x86_64 -mmacosx-version-min=15.0 -dynamiclib \
		-install_name @rpath/libdrm.2.dylib \
		-compatibility_version 2.0.0 -current_version 2.4.133 \
		$< -o $@ -framework IOKit -framework CoreFoundation

install: all
	mkdir -p $(PREFIX)/include/libelf $(PREFIX)/include/drm $(PREFIX)/lib/pkgconfig
	cp $(LIBELF_INC)/*.h $(PREFIX)/include/libelf/
	ln -sf libelf/libelf.h $(PREFIX)/include/libelf.h
	cp $(MESA_DIR)/include/drm-uapi/drm.h $(PREFIX)/include/
	cp $(MESA_DIR)/include/drm-uapi/drm_mode.h $(PREFIX)/include/
	cp $(MESA_DIR)/include/drm-uapi/drm_fourcc.h $(PREFIX)/include/
	cp $(MESA_DIR)/subprojects/libdrm-2.4.133/xf86drm.h $(PREFIX)/include/
	cp include/nvpascal_drm_shim.h $(PREFIX)/include/
	cp build/libelf.a $(PREFIX)/lib/
	cp build/libdrm.2.4.133.dylib $(PREFIX)/lib/
	ln -sf libdrm.2.4.133.dylib $(PREFIX)/lib/libdrm.2.dylib
	ln -sf libdrm.2.dylib $(PREFIX)/lib/libdrm.dylib
	printf "prefix=$(PREFIX)\nexec_prefix=\$${prefix}\nlibdir=\$${prefix}/lib\nincludedir=\$${prefix}/include\n\nName: libelf\nDescription: Minimal ELF64 access library\nVersion: 0.8.13\nLibs: -L\$${libdir} -lelf\nCflags: -I\$${includedir}/libelf -I\$${includedir}\n" > $(PREFIX)/lib/pkgconfig/libelf.pc
	printf "prefix=$(PREFIX)\nexec_prefix=\$${prefix}\nlibdir=\$${prefix}/lib\nincludedir=\$${prefix}/include\n\nName: libdrm\nDescription: NVPascal IOKit DRM Shim\nVersion: 2.4.133\nLibs: -L\$${libdir} -ldrm\nCflags: -I\$${includedir} -I\$${includedir}/drm\n" > $(PREFIX)/lib/pkgconfig/libdrm.pc

clean:
	rm -rf build
