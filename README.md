# GT 1030 (GP108) Metal & Vulkan Driver for macOS 15 Sequoia (`x86_64`)

Experimental open-source driver stack bringing Vulkan (Mesa NVK/NAK) and Metal (`NVMTLDriver.bundle` + AIR-to-SPIR-V translator) acceleration and HDMI scanout (`PDISP`) to an NVIDIA GeForce GT 1030 (`GP108`, `0x1d0110de`) on macOS 15.8.3 Sequoia (`24H241`, `x86_64`).

> **Legal / ToS Notice:** This repository contains **only original source code, build scripts, tests, and sanitized engineering notes**. It does **not** include any Apple KDK/private binaries, NVIDIA Web Driver binaries, extracted proprietary firmware blobs, compiled `.dylib`/`.kext`/`.bundle` binaries, third-party source trees (`mesa`, `Vulkan-*`, `RTL8821CU`), or personal credentials. Users must supply their own legally obtained firmware, Mesa NVK build, and macOS KDK to build locally.

## Architecture

| Directory | Component | Role |
| :--- | :--- | :--- |
| `NVPascalCore/` | `NVPascalCore.kext` | GP108 hardware bring-up, 5-level Pascal GMMU, BAR1/BAR2, Falcon/ACR/PMU boot, `PFIFO`/runlists, engines (`0xC1B5` CE, `0xC1C0` compute, `0xC197` 3D), TDR recovery, `IOService` UAPI |
| `NVPascalAccel/` | `NVPascalAccel.kext` | `IOAccelerator` publication + `IOAccelPascalUserClient` delegation to `NVPascalCore` |
| `NVPascalFB/` | `NVPascalFB.kext` | `IOFramebuffer` HDMI scanout (`PDISP`/EVO core+base, VBIOS `DCB`/`BIT`, `DDC2` EDID, `VPLL`, gamma, DPCA VBlank) |
| `NVPascalDrmShim/` | `libdrm.2.dylib` | Userspace shim translating `DRM_NOUVEAU_*`, `drmSyncobj*`, and `IOSurface` PRIME fd calls to `NVPascalUserClient` |
| `NVPascalMTL/` | `NVMTLDriver.bundle` | Metal plugin (`NVMTLDevice`, queues, buffers, textures, `IOSurface` coherency, stitched libs, `NVPascalAir` AIR→SPIR-V translator, `NVPascalVkMetal` Vulkan backend) |
| `HeadlessConsoleFix/` | `HeadlessConsoleFix.kext` | Console/boot stability helper when booting without an attached monitor |

## Current Status

See [`NVPascalCore/PLAN.md`](NVPascalCore/PLAN.md) for the live handoff snapshot, verified hardware state, test baselines, and roadmap.

- **Verified working:**
  - Core compute/DMA/TDR (`nv_m3_test` 5/5 PASS), Vulkan 1.3 via Mesa NVK (`nv_m4_test` PASS)
  - System-wide Metal default device (`NVIDIA GeForce GT 1030 (NVK GP108)`)
  - `WindowServer` `Metal compositor activated.` (`fb0:0` bound via `NVPascalAGDC`)
  - `nv_wg_test` 256/256, `nv_full_metal_test` 12/12, `nv_fm2` 12/12, `272/272` system metallibs PASS
  - `VTMTS` metallib `8/8 PASS` in `spirv-val --target-env vulkan1.3` with zero TDRs (`SWITCH` lowering + CPU `_GLOBAL__sub_I_*` function-constant evaluator)
  - `x420` 10-bit pixel formats (`130,130,130,255`) and `BGRA8` `IOSurface` same-command-buffer coherency (`220,120,24,255`)
  - `WindowServer` `MetalTiledBacking::PrepareForUse` `SIGABRT` and `ControlCenter` `vk_common_CmdBeginRenderPass2` `SIGSEGV` fixes installed
- **Active issues (tracked in GitHub Issues):**
  - `VTMTSComputeFunction` outputs zeros on 4K `Sequoia Sunrise.mov` live wallpaper
  - CoreImage `solid red` (`_ci_fill` stitched kernel) outputs `0,0,0,0`
  - Storage image `ImageFormatUnknown` / `shaderStorageImageWriteWithoutFormat` support
  - Async command-buffer completion, VRAM paging, persistent shader cache, `1080p75/100`, sleep/wake

## Local Firmware / Dependency Setup

Proprietary blobs and large dependencies are excluded from git:
- Place/fetch GP108 firmware using `NVPascalCore/scripts/fetch_gp108_fw.py` and generate `NVPascalCore/NVPascalFirmware.cpp` locally with `NVPascalCore/scripts/gen_firmware_bundle.py`.
- Cross-compile Mesa 27.0 NVK + NAK for `x86_64-apple-darwin` into `m4_bundle/` and install Vulkan headers into `m4_deps/`.
- Supply your own macOS 15.8.3 (`24H241`) KDK for kext builds.

## Tracking & Contributions

Every engineering milestone, bug, regression, and handoff note is tracked in both:
1. [`NVPascalCore/PLAN.md`](NVPascalCore/PLAN.md) (detailed technical handoff)
2. GitHub Issues, Milestones, and Projects board in this repository
