# `WindowServer` Crash Investigation & Status Notes

> Updated `2026-12-29 23:04 IST` — complete factual record of everything investigated, changed, deployed, tested, and observed on macOS 15.8.3 Sequoia (`24H241`, `x86_64`) with GT 1030 (`GP108`, `0x1d0110de`). No passwords, personal usernames, or IP addresses are stored here.

---

## 0. What Changed NOW After Reviewing the Screenshot & Video Evidence (`23:04 IST`)

### What the Screenshot & Video Actually Showed
- The `"Problem Report for WindowServer"` dialog on screen is the **stale crash from `2026-12-29 22:32:39`** (`WindowServer [1283]`, Run 22x with zero-copy `IOSurface` ON). **Zero new `WindowServer-*.ips` crashes exist after `22:32:41`.**
- Frame-by-frame inspection of the 16-second video (`00:08–00:15.250`, extracted at `2–4 FPS`) revealed **two visually identical artifacts that share the same symptom — solid `#000000` black overwriting exposed/damage regions**:
  1. **`00:08.000–00:12.000`:** Desktop, `Problem Report`, `Apple`, `Finder`, `File`, `Edit`, `View`, and `Window` menus initially open and redraw cleanly.
  2. **`00:12.500–00:13.250`:** Switching menus (`Window` → `Go` → `View` → `Window`) leaves **solid `#000000` black rectangles** matching the previously closed menu's bounding box directly over `Problem Report` and the white wallpaper.
  3. **`00:13.750–00:15.250`:** Moving the arrow cursor across `Problem Report` and the white wallpaper leaves behind a **jagged trail of solid `#000000` black ~20–28 px squares** (matching the software cursor bounding box; `kIOHardwareCursorAttribute = 0` in `NVPascalFB`). The crisp arrow cursor remains drawn on top.
- Also noted from target inspection:
  - `WindowServer` logs showed `failed to respond: [1823]` and `failed to respond: [1796]` (`Dock`).
  - `sample` on `WindowServer` showed `vkCreateDescriptorPool` allocating a kernel BO + `mmap` per draw in `bindShaderDescriptors()`, plus `vk_meta_copy_image_to_memory` / `vk_meta_copy_memory_to_image` BO allocs on render passes.
  - `nvfb-hpd-connected = No`, `nvfb-sample-rgb = "ff000000,ff000000,ff000000,ff000000"`, `nvfb-pipe-flips` is not present in `ioreg`.

### Repro Written & Bug Found
- Wrote and ran `/tmp/chk_ws_repro.mm` on the target (`1920x1080` `BGRA8Unorm` `IOSurface` covering scissor + `MTLLoadActionLoad`, textured quad, back-to-back CBs, sub-rect blit, `BGRA8Unorm_sRGB` view write, alpha blend, multi-scissor, CPU `replaceRegion` + load draw).
- **Result before fix:** `7/8 PASS`, **`T5 srgb-view-write` FAILED** (`in=0xffff0000`, expected `0xff00ff00`).
  - `NVMTLTexture`'s `newTextureViewWithPixelFormat:` created a view with `ioStaging_ = nullptr`, `ioSurfaceId_ = 0`, and no `IOSurface` delegation — so rendering into an `sRGB` view never flushed to the backing `IOSurface`, and sampling a view of a CPU-updated `IOSurface` never ran `syncFromIOSurfaceIfNeeded()`.
- Also ran `/tmp/chk_race.mm` (`30` trials of concurrent `1920x1080` scissor CBs): `blackHits=0`, **but code inspection confirmed a real shared-mutable dirty-rect race** in `NvMtlTexture::flushIOSurface()` (recording threads mutate `dirtyX_/Y_/X1_/Y1_` while the completion thread reads and clears it without a per-CB snapshot).

### Exact Code Changes Made & Installed Live (`23:03 IST`)
1. **`NVPascalMTL/include/NVPascalVkMetal.hpp`** (`+52/-8`):
   - Added `NvMtlTexture::ioOwner()`, `hasIOSurfaceBacking()`, and view-delegating `ioSurfaceId()` / `ioPlane()` (for full-size base-mip/layer views such as `BGRA8Unorm` ↔ `BGRA8Unorm_sRGB`).
   - Added `NvMtlTexture::flushIOSurfaceRect(bool hasSnapRect, uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh)` so completion flushes the **exact rect copied by that command buffer** instead of a racing mutable `dirtyRect_`.
   - Changed `NvMtlCommandBuffer::flushTextures_` from `vector<shared_ptr<NvMtlTexture>>` to `vector<PendingFlush>` (storing `{tex, hasRect, rx, ry, rw, rh}` per CB).
2. **`NVPascalMTL/src/NVPascalVkMetal.cpp`** (`+93/-66`):
   - `NvMtlTexture::syncFromIOSurfaceIfNeeded()`: delegates full-size base views to `parentTex_->syncFromIOSurfaceIfNeeded(cb)`.
   - `encodeComputeDispatchEx()`, `beginRenderPass()`, `setScissorDynamic()`, `endActiveRenderPass()`, `encodeBlitBufferToTexture()`, `encodeBlitTextureToTexture()`: route `IOSurface` dirty-rect tracking, sync, and flush through `ioOwner()`, clear dirty rect when snapshotted, and pass the snapshotted `(rx, ry, rw, rh)` to `enqueueFlushTexture()`.
   - `enqueueFlushTexture()`: unions rects per `(cb, tex)` instead of overwriting.
   - `waitUntilCompleted()` / destructor: call `flushIOSurfaceRect(...)` with the CB's snapshot.
3. **`NVPascalMTL/src/NVMTLPlugin.mm`** (diagnostic only — **remove after root cause is confirmed**):
   - Added a capped 250-line `_windowserver` (`geteuid() == 88`) `os_log` probe (`NVTR:`) covering `ioTex`, `rPSO`, `RP begin`, `RP end`, `sc`, `blitT2T`, `replaceIO`, and `texView` (unconditional after removing the `access("/tmp/nvmtl_trace")` gate, which emitted nothing under `WindowServer`'s sandbox).

### Live Verification After `23:03` Install
- **Installed binary:** `/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/NVMTLDriver` — **`1,059,040 B`, `29 Dec 23:03`**, `codesign --verify --deep --strict` passed. (`libdrm.2.dylib` remains `60,016 B`, `29 Dec 22:35`.)
- **`WindowServer` restarted:** PID **`3077`** (logged `initWithAcceleratorPort` and `Metal compositor activated.`, **zero new `.ips` crashes**).
- **`/tmp/chk_ws_repro`:** **`8/8 PASS`** ( **`T5 srgb-view-write` flipped `FAIL -> PASS`**: `in=0xff00ff00`).
- **Pending confirmation (not yet verified visually):**
  - `WindowServer[3077]` has not emitted any `NVTR:` lines yet (still sitting at login screen / no desktop interaction since `23:03`).
  - Remote `screencapture` returns black due to Screen Recording TCC, so **interactive desktop check is needed** to confirm whether the black menu/cursor trail is fixed or still reproduces — and if it still reproduces, the `NVTR:` log from `WindowServer[3077]` will immediately show the exact calls.
  - Note: all three source edits (`NVPascalVkMetal.hpp`, `NVPascalVkMetal.cpp`, `NVMTLPlugin.mm`) are currently **uncommitted** locally.

---

## 0A. Review Findings & To-Do List (Added `23:16 IST` — Do NOT Commit As-Is)

1. **[ ] Interactive visual check on already-installed `23:03` bundle (`WindowServer` PID `3077`):**
   - Log in interactively, move cursor over white wallpaper and any window, open/close menus repeatedly, and verify whether the solid `#000000` menu/cursor trail is gone or still reproduces.
   - Simultaneously confirm whether the `NVTR:` `os_log` probe actually fires for PID `3077` (`initWithAcceleratorPort` already logged `euid=88`, so silence means either `WindowServer` hasn't hit a traced Metal path yet or the probe/log query needs debugging — do not treat silence as evidence).
   - If trail still reproduces: capture `NVTR:` dump before changing anything else to see the exact failing render/view/scissor/load/blit call.
2. **[ ] Verify pre-signature binary provenance:**
   - Local build is `1,041,056 B` (`LC_CODE_SIGNATURE` `dataoff=1032672`, `datasize=8384`, `sha256 39913c74…`); live installed binary is `1,059,040 B` (`dataoff=1032672`, `datasize=26368`, `sha256 fb27b384…`). The exact `17,984 B` delta is `codesign --force --sign -` enlarging `LC_CODE_SIGNATURE` on macOS 15. Still verify matching hash of the first `1032672` bytes (pre-signature) on final install.
3. **[ ] Fix `ioSurfaceId()` / `ioPlane()` vs `ioOwner()` inconsistency (`NVPascalMTL/include/NVPascalVkMetal.hpp`):**
   - Factor `isFullBaseView()` (`isView_ && parentTex_ && baseMipLevel_ == 0U && baseArrayLayer_ == 0U && width_ == parentTex_->width_ && height_ == parentTex_->height_`) and use it for `ioOwner()`, `ioSurfaceId()`, `ioPlane()`, and `syncFromIOSurfaceIfNeeded()` so sub-mip/sub-layer/smaller views cannot pollute `latestIoWrite_` under the parent's `IOSurface` ID.
4. **[ ] Remove unused helpers:**
   - Drop unused `hasIOSurfaceBacking()` and no-arg `flushIOSurface()` wrapper from `NVPascalVkMetal.hpp`.
5. **[ ] Document remaining thread-safety assumptions accurately:**
   - `PendingFlush` fixes completion-vs-recording on the dirty rect, **not** concurrent multi-threaded recording into the same `NvMtlTexture` (`dirtyX_/Y_/X1_/Y1_/hasDirtyRect_` remain plain fields) or multi-queue overlapping GPU blits into the shared `ioStaging_` buffer. Either synchronize them or state the single-recording-thread / in-order-queue assumption explicitly instead of saying "race fixed".
6. **[ ] Remove (or gate cleanly) the temporary `NVTR:` trace in `NVPascalMTL/src/NVMTLPlugin.mm`:**
   - Note the 250-line cap is shared across all tags and can be exhausted by startup traffic. Remove before committing/releasing (once black-trail diagnosis is done).
7. **[ ] Check `T5` test coverage into git:**
   - Move `/tmp/chk_ws_repro.mm` (especially `T5 srgb-view-write`, plus scissor/blit/blend/replaceRegion cases) into `NVPascalMTL/tests/` so it permanently protects against regressions.
8. **[ ] Re-run full regression suite on final installed build:**
   - `nv_full_metal_test`, `nv_fm2`, `nv_wg_test`, `nv_p3_live_test --system`, `chk_daily_metal`, `chk_blit_rows`, `chk_vram_spill`, `chk_ws_repro` (`8/8`), and 3-worker soak (because the flush path changed for every `IOSurface` render target).
9. **[ ] Reconcile docs with softened causality & consistent live state:**
   - Soften `PLAN.md` from "fixed" to "likely root cause / no crashes in short window since `22:35`" for zero-copy `IOSurface` crashes until confirmed across longer desktop sessions (remember the `22:43` video was already on zero-copy OFF, so the black trail and login crash are separate problems).
   - Update stale Sections 1, 6, and 7 of this file (`WINDOWSERVER_CRASH_NOTES.md`) so they match the actual current live binary/PID instead of `22:35` / PID `1659`.
10. **[ ] Follow-up perf fix (separate commit):**
    - Pool `VkDescriptorPool` per command buffer in `bindShaderDescriptors()` (currently allocates a kernel BO + `mmap` per draw; `WindowServer` logged `failed to respond: [1796]` / `[1823]`).
11. **[ ] Commit & push:**
    - Only after items 1–9 are done; remind user to run `gh auth refresh -h github.com` and `git push origin main` outside sandbox.

---

## 1. TL;DR — Current Live State

- **Newest `WindowServer` crash on disk:** `WindowServer-2026-12-29-223241.ips` (`22:32:41`). **No new `WindowServer-*.ips` has been written since `22:32:41`.**
- **Currently installed live (`/Library/GPUBundles/NVMTLDriver.bundle`):**
  - `NVMTLDriver` — **`1,036,288 B`, `29 Dec 22:35`** (Run 22y + A/B gate: zero-copy `IOSurface` import disabled unless `NVMTL_ENABLE_ZC_IOSURF` is set; safe `IOSurfaceLock` staging fallback active).
  - `libdrm.2.dylib` — **`60,016 B`, `29 Dec 22:35`** (`MAP_FIXED | MAP_ANONYMOUS` stale `g_mappedRegions` cleanup via `IOConnectUnmapMemory64`).
  - `codesign --verify --deep --strict` passed. Backup of previous Dec 27 Run 22x bundle kept at `~/gt1030_stage/NVMTLDriver.bundle.bak22x`.
- **Current live processes at `22:41 IST` (after the `22:35` `killall -9 WindowServer` restart):**
  - `WindowServer` **PID `1659`** (alive since `22:35`, idle `0.0%` CPU, ~`119 MB` RSS)
  - `Finder` PID `1808`, `Dock` PID `1796`, `com.apple.dock.extra` PID `1852`, `ControlCenter` PID `1797`, `WallpaperAgent` PID `1807`, `WallpaperSequoiaExtension` PID `1830`, `WallpaperIntentsExtension` PID `2015`, `ControlCenterSettingsIntents` PID `2012` — **all started cleanly at `22:39–22:40` and are still running with zero new `.ips` crashes.**
- **Why you saw "windowserver crash" after logging in:**
  1. No crash report exists after `22:32:41`, so either macOS popped up the **delayed Crash Reporter dialog** from the `22:32:24` / `22:32:41` crashes after login, **or** there was a visual glitch/freeze without a `.ips` dump, **or** `killall -9 WindowServer` at `22:35` hadn't cleared a prior login failure message.
  2. Note that `nvfb-hpd-connected = No` in `NVPascalFB` `ioreg` throughout this session.
- **Important mistake made during this session (recorded honestly):**
  - When Run 22y was first "installed" around `21:54`, piping `printf ... | sudo -S bash -s` with a heredoc caused `sudo` to consume stdin instead of running the script body, so `/Library/GPUBundles/NVMTLDriver.bundle` **was never actually overwritten** — it remained the old **Dec 27 Run 22x** binary (`982,192 B`).
  - Therefore, **all three** `rebuild_one_menu_bar` crashes (`21:43:47`, `22:32:24`, `22:32:41`) happened on the **old Run 22x bundle with zero-copy `IOSurface` (`extBoImportIOSurface`) enabled**.
  - The actual install verified by file size + timestamp happened at **`22:35`** via `/tmp/install_nvmtl.sh`.

---

## 2. Full `WindowServer` Crash History (Dec 27–29)

| Timestamp | Exception | Faulting Stack / Detail | Binary Running | Status |
| :--- | :--- | :--- | :--- | :--- |
| `2026-12-27 16:43:06` | `EXC_CRASH` (`abort_with_payload`) | `CA::OGL::MetalContext::create_pipeline_state` | Pre-22x | Fixed earlier |
| `2026-12-27 17:20:49` | `EXC_CRASH` (`abort_with_payload`) | `CA::OGL::MetalContext::create_pipeline_state` | Pre-22x | Fixed earlier |
| `2026-12-27 17:29:23` | `EXC_CRASH` (`abort_with_payload`) | `CA::OGL::MetalContext::create_pipeline_state` | Pre-22x | Fixed earlier |
| `2026-12-27 18:42:39` | `EXC_CRASH` (`SIGABRT`) | `MetalTiledBacking::PrepareForUse` — missing `newTiledTextureWithDescriptor:` | Run 22m | Fixed in Run 22n |
| `2026-12-27 18:48:44` | `EXC_CRASH` (`SIGABRT`) | Same as above | Run 22m | Fixed in Run 22n |
| `2026-12-27 22:18:09` | `EXC_CRASH` (`SIGABRT`) | `MPSLibrary::MPSKey_Compile` (`MPSImageIntegral` `sum_rgba_columns`) | Run 22w | Fixed in Run 22x |
| `2026-12-27 22:18:25` | `EXC_CRASH` (`SIGABRT`) | Same as above | Run 22w | Fixed in Run 22x |
| `2026-12-27 22:31:49` | **`EXC_GUARD` `GUARD_TYPE_VIRT_MEMORY` `DEALLOC_GAP`** at `0x180c2c000` | `IOSurfaceClientRelease -> IOConnectTrap1` (`CompositorSW::CompositeLayersToDestination -> CARenderOGLRender -> CA::OGL::Context::collect -> -[IOSurface dealloc]`). Thread 8 was inside `NVMTLDriver` `translateParsedModuleToSpirv`. | Run 22x (`982,192 B`, zero-copy `IOSurface` **ON**) | **Active investigation** |
| `2026-12-29 21:43:47` | **`EXC_BAD_ACCESS` `SIGSEGV`** (`err=6`, `trap=14`, unmapped write) at `0x12958b000` | `SkyLight::rebuild_one_menu_bar (+8537) -> _platform_memmove$VARIANT$Haswell (+41)`, `rdi=0x12958b000`, `rsi=0x1294ff000`, `rdx=0x2d000` (`libvulkan_nouveau` at `0x129de0000`) | Run 22x (`982,192 B`, zero-copy `IOSurface` **ON**) | **Active investigation** |
| `2026-12-29 22:32:24` | **`EXC_BAD_ACCESS` `SIGSEGV`** (`err=6`, `trap=14`, unmapped write) at `0x1258db000` | Same exact instruction: `rebuild_one_menu_bar (+8537)`, `rdi=0x1258db000`, `rsi=0x12584f000`, `rdx=0x2d000` (`libvulkan_nouveau` at `0x125bf8000`) | Run 22x (`982,192 B` — accidental non-install!) | **Active investigation** |
| `2026-12-29 22:32:41` | **`EXC_BAD_ACCESS` `SIGSEGV`** (`err=6`, `trap=14`, unmapped write) at `0x129071000` | Same exact instruction: `rebuild_one_menu_bar (+8537)`, `rdi=0x129071000`, `rsi=0x128dcc000`, `rdx=0x2d000` (`libvulkan_nouveau` at `0x1290cb000`) | Run 22x (`982,192 B` — accidental non-install!) | **Active investigation** |

Other non-`WindowServer` crashes observed:
- `ScreenTimeAgent-2026-12-27-223155.ips` & `ScreenTimeAgent-2026-12-29-214351.ips`: `SIGILL` (`libswiftCore` `_assertionFailure` in `DeviceActivity` / `FamilyControlsAgent`) — unrelated to GPU.
- `ExcUserFault_bluetoothd-*.ips`: recurring Bluetooth user fault — unrelated to GPU.
- `audiomxd_2026-12-29-223422_*.cpu_resource.diag`: audio CPU diagnostic — unrelated to GPU.
- `chk_daily_metal-2026-12-29-215612.ips`: our own test passing `RGBA8` dst instead of `RGBA32Float` to `MPSImageIntegral` (fixed immediately in `/tmp/chk_daily_metal.mm`).

Kernel `dmesg` during all `WindowServer` crashes showed **zero** `NVPascalCore` MMU faults, **zero** TDRs, and **zero** panics (only normal `opened/closing user client` messages).

---

## 3. Disassembly of `SkyLight::rebuild_one_menu_bar` Crash Site

From `lldb` on `WindowServer` (`SkyLight` base `0x7ff807b44000`, `rebuild_one_menu_bar` at `0x7ff807c65bf0`, crash at `<+8537>` = `0x7ff807c67d49` return address after `memcpy`):

```asm
0x7ff807c67c61: leaq  "Menubar text", %rsi
0x7ff807c67c6d: callq WSIOSurfaceCreate          ; allocates/returns "Menubar text" IOSurface
0x7ff807c67c72: movq  %rax, -0x2c0(%rbp)
...
0x7ff807c67d1e: callq IOSurfaceLock(surf, 0, 0)  ; return value NOT checked
0x7ff807c67d2a: callq IOSurfaceGetBaseAddress(surf)
0x7ff807c67d2f: imulq -0x320(%rbp), %rbx         ; 0x2d000 = 184,320 B (1920x24x4 BGRA8)
0x7ff807c67d37: movq  %rax, %rdi                 ; dst (0x12958b000 / 0x1258db000 / 0x129071000)
0x7ff807c67d3a: movq  -0x2d8(%rbp), %rsi         ; src
0x7ff807c67d41: movq  %rbx, %rdx                 ; 0x2d000
0x7ff807c67d44: callq memcpy                     ; -> _platform_memmove$VARIANT$Haswell+41: SIGSEGV write to [rdi]!
```

Key facts from the crash registers:
- `err=6` (write + page **not present**), `trap=14` (`no mapping for user data write`).
- `rdi` is page-aligned (`0x...000`) and faults on the **very first byte** written.
- `rdi` is **consistently right below `libvulkan_nouveau.dylib`** in `WindowServer`'s virtual address space:
  - `21:43:47`: `rdi=0x12958b000`, `libvulkan_nouveau=0x129de0000`
  - `22:32:24`: `rdi=0x1258db000`, `libvulkan_nouveau=0x125bf8000`
  - `22:32:41`: `rdi=0x129071000`, `libvulkan_nouveau=0x1290cb000`

---

## 4. Why I Think It Crashed (Ranked Hypotheses)

### Hypothesis 1 (PRIMARY — Highest Probability): `extBoImportIOSurface` + shared `IOSurface` `IOMemoryDescriptor` corrupts `WindowServer` `IOSurface` VM mappings / `prepare`/`complete` state
- **Timing matches 100%:** Zero `DEALLOC_GAP` or `rebuild_one_menu_bar` crashes existed before Run 22t/22u (`8a7824c`, `2026-12-27 21:56`), which enabled zero-copy `IOSurface` import (`importIOSurfaceBuffer`) in `NVMTLPlugin.mm`. Every single crash since (`22:31:49`, `21:43:47`, `22:32:24`, `22:32:41`) hit `WindowServer`'s `IOSurface` mapping layer.
- **Exact code path (`NVPascalCore` + `NVPascalDrmShim` + `NVMTLDriver`):**
  1. `NVMTLPlugin.mm:2474` called `_dev->importIOSurfaceBuffer(surfId, surfStride * h, &importedRowBytes)` for every single-plane `IOSurface` wrapped as an `NVMTLTexture`.
  2. `nvp_drm_import_iosurface_fd()` (`NVPascalDrmShim/src/nvpascal_drm_shim.cpp:1250`) calls `kNvUcBoImportIOSurface` on `g_devicesByFd.begin()->second` (note: does not match caller's `fd` if >1 `VkDevice`/fd exists).
  3. `NVPascalUserClient::extBoImportIOSurface()` (`NVPascalCore/NVPascalUserClient.cpp:1167`) looks up the `IOSurface` via `IOSurfaceRoot::lookupSurface(id, fTask)`, grabs **`surf->getMemoryDescriptor()`** (Apple's own `IOMemoryDescriptor` owned by `IOSurface`), and calls `NVGartBuffer::initFromExternalDescriptor(md, false)`.
  4. `NVGartBuffer::initFromExternalDescriptor()` (`NVPascalCore/NVPascalMemory.cpp:400`) calls `extMem->retain()` and **`mem->prepare(kIODirectionInOut)`**.
  5. `NVPascalUserClient::clientMemoryForType()` (`NVPascalCore/NVPascalUserClient.cpp:218`) returns that **exact same `IOSurface` `IOMemoryDescriptor`** to `IOConnectMapMemory64()`.
  6. When `NvMtlBuffer` is destroyed, `vkUnmapMemory()` calls `IOConnectUnmapMemory64(reg.conn, reg.boHandle, mach_task_self(), addr)`, and `extBoClose()` calls `md->complete(kIODirectionInOut)` + `md->release()`.
  7. Additionally, `WindowServer` calls `WSIOSurfaceCreate` -> `IOSurfaceLock` -> `IOSurfaceGetBaseAddress` -> `memcpy(dst, src, 0x2d000)` right next to `libvulkan_nouveau.dylib` (where `kIOMapAnywhere` / `IOSurface` VM mappings live). If `extBoImportIOSurface` / `IOConnectUnmapMemory64` / `prepare`/`complete` upsets `IOSurfaceClient`'s cached mapping or leaves a `DEALLOC_GAP` in the VM map, both crashes follow naturally:
     - `DEALLOC_GAP` inside `IOSurfaceClientRelease` (`22:31:49`) when releasing a guarded `IOSurface` mapping.
     - `SIGSEGV` write to an unmapped `rdi` (`21:43:47`, `22:32:24`, `22:32:41`) when `IOSurfaceLock` fails silently or `IOSurfaceGetBaseAddress` returns a stale/unmapped VA.
- **Current status of this hypothesis:** Zero-copy `IOSurface` is now **actually disabled** (`NVMTL_ENABLE_ZC_IOSURF` unset) as of `22:35`. `WindowServer` PID `1659` **survived login** and `Finder`/`Dock`/`ControlCenter`/`WallpaperAgent` are all currently running with zero new `.ips` crashes.

### Hypothesis 2 (Secondary — Real Bug, Already Fixed): `nvp_drm_mmap` + `nvkmd_nouveau_mem_overmap` stale `g_mappedRegions`
- Mesa's `nvkmd_nouveau_mem_overmap()` (`mesa/src/nouveau/vulkan/nvkmd/nouveau/nvkmd_nouveau_mem.c:277`) calls `mmap(map, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0)`.
- Previously, `nvp_drm_mmap()` forwarded `MAP_ANONYMOUS` straight to `::mmap()` without calling `IOConnectUnmapMemory64()` or erasing `addr` from `g_mappedRegions`. Later, `nvp_drm_munmap(addr)` could invoke `IOConnectUnmapMemory64()` on an already-replaced/guarded VM range.
- **Fixed** in `NVPascalDrmShim/src/nvpascal_drm_shim.cpp:987-1012` and installed at `22:35` (`libdrm.2.dylib` `60,016 B`).

### Hypothesis 3 (Secondary — Needs Audit If Crashes Recur): `nvp_drm_import_iosurface_fd` multi-fd device selection & `drmCloseBufferHandle` global prime map erase
- `nvp_drm_import_iosurface_fd()` always picks `g_devicesByFd.begin()->second` instead of the caller's `fd` / `VkDevice`.
- `drmCloseBufferHandle(fd, handle)` erases `g_primeByInode` entries matching `handle` across **all** devices/connections, not just the owning `conn`.
- If >1 `io_connect_t` exists in `WindowServer`, `boHandle` from connection A could be mapped/unmapped/closed on connection B.

### Hypothesis 4 (Unproven Alternative): `WindowServer` / `SkyLight` bug unrelated to `extBoImportIOSurface` (e.g., `nvfb-hpd-connected=No` or `IOSurface` lock/size mismatch)
- Right now `NVPascalFB` reports `nvfb-hpd-connected = No` (no active HPD on HDMI), `nvfb-width = 1920`, `nvfb-height = 1080`, `nvfb-modeset-ok = Yes`.
- Wait: if a **new** `WindowServer` crash still happens on `22:35` (with zero-copy `IOSurface` OFF and `nvp_drm_mmap` fixed), then check:
  1. Whether `IOSurfaceLock` returns non-zero in `WindowServer` (`dtrace`/hook or inspect `IOSurfaceRootUserClient` memory limits).
  2. Whether `nvp_drm_mmap` / `IOConnectUnmapMemory64` ever passes a mismatched `size` or wrong `conn`.
  3. Whether the `22:32:41`-style crash happens even with `NVMTLDriver.bundle` moved out of `/Library/GPUBundles/`.

---

## 5. What Was Changed Locally in This Session

### Committed (`68b2e76`, not yet pushed — `gh` token expired/read-only in sandbox)
1. **`NVPascalDrmShim/src/nvpascal_drm_shim.cpp`** (`+17` lines): `MAP_FIXED | MAP_ANONYMOUS` cleanup of stale `g_mappedRegions` via `IOConnectUnmapMemory64` before `::mmap`.
2. **`NVPascalMTL/src/NVPascalAir.cpp`** (`+670/-?` lines):
   - Single-exit loop normalization pre-pass before `gatePass`.
   - Post-`gatePass` small void-`Ret` block cloning (skips loop-exit targets).
   - Split-loop-header `isBreakToJoin` + trampoline fallback.
   - Outside-loop `OpKill` early-exit selection merge handling (with trampoline even when non-dominating).
   - Type-checked `v2f32Ty` coord scan in `6sampleE` + `7samplerE` C++ wrapper helper.
3. **`NVPascalMTL/src/NVPascalVkMetal.cpp`**: bumped SPIR-V disk cache tag `nvair_v22x_1` -> `nvair_v22y_1`.
4. **`NVPascalCore/PLAN.md`**: added Run 22y snapshot.

### Uncommitted local edits (installed live at `23:03` — includes `22:35` gate)
5. **`NVPascalMTL/src/NVMTLPlugin.mm`**:
   - Gated zero-copy `IOSurface` import (`importIOSurfaceBuffer`) behind `getenv("NVMTL_ENABLE_ZC_IOSURF")` (from `22:35` A/B test; still OFF).
   - Added temporary capped 250-line `_windowserver` (`geteuid() == 88`) `NVTR:` `os_log` trace for `ioTex`, `rPSO`, `RP begin/end`, `sc`, `blitT2T`, `replaceIO`, and `texView` (`23:03`).
6. **`NVPascalMTL/include/NVPascalVkMetal.hpp`** (`+52/-8`, `23:03`): `ioOwner()` / `hasIOSurfaceBacking()` / view-delegating `ioSurfaceId()` / `ioPlane()`, `flushIOSurfaceRect()`, and `PendingFlush` per-CB dirty-rect snapshot struct.
7. **`NVPascalMTL/src/NVPascalVkMetal.cpp`** (`+93/-66`, `23:03`): `syncFromIOSurfaceIfNeeded()` view delegation, `ioOwner()` routing in render/compute/blit paths, per-CB rect snapshot union in `enqueueFlushTexture()`, and `flushIOSurfaceRect()` on completion.

---

## 6. Test Results Summary (All Verified Today)

- **Offline `spirv-val --target-env vulkan1.3`:**
  - `CoreImage` `ci_default.metallib`: **`59/59 PASS`**
  - `SkyLightShaders.air64.metallib`: **`36/36 PASS`**
  - `VideoToolbox` `vt.metallib`: **`8/8 PASS`**
  - `RenderBox` `default.metallib`: **`51/60 -> 58/60 PASS`** (remaining: `resolve_sample_fragment`, `uber_fragment`)
  - `MPSImage.framework/default.metallib`: **`1831/1836 -> 1832/1836 PASS`** (remaining: `traceEdges_lines`, `dogConv`, `MIBox_Transpose`, `image_rg_normalized_histogram_local_atomics_2x2`)
  - `MPSRayIntersector`: **`64/65 PASS`** (remaining: `raytraceKernel`, 136k words)
  - `MPSMatrix`: **`88/158 PASS`** (70 early-return selection exits — not yet fixed)
- **Live on target (verified against the `22:35` installed bundle):**
  - `nv_full_metal_test`: **`12/12 PASS`**
  - `nv_fm2`: **`12/12 PASS`**
  - `nv_wg_test`: **`256/256 OK`**
  - `nv_p3_live_test --system`: **`ALL PASS`**
  - `/tmp/chk_daily_metal`: **`MPSImageIntegral`**, `MPSImageGaussianBlur r=4`, `MPSImageBox 5x5`, `MPSImageTranspose`, `MPSImageSobel`, `MPSImageLaplacian`, `MPSImageMedian 3x3`, `MPSImageAreaMax 3x3` all **`PASS`**; `CI 1920x24 BGRA8 menu-bar IOSurface` **`40/40 PASS`**; **`CI solid red` `R=255 G=0 B=0 A=255 PASS`**
  - Earlier 3-worker soak (on pre-gate bundle, 30 rounds / 1,200 `1920x24` `IOSurface` cycles): **`30/30 PASS, 0 FAIL`**, `vram=1945/2048 MB`, `faults=0`, `tdr=2` (exact 2 intentional `nv_m3_test` TDRs).
- **Important note on `WindowServer` right now:**
  - `WindowServer` PID **`1659`** is **still alive** since `22:35` with `Finder`, `Dock`, `ControlCenter`, `WallpaperAgent`, and `WallpaperSequoiaExtension` all running, and **no new `WindowServer-*.ips`** after `22:32:41`.

---

## 7. Exact Next Steps

1. **Confirm what happened on screen at `22:39–22:41`:** check if the desktop is actually live right now (`Finder`/`Dock`/`ControlCenter`/`WallpaperAgent` are all running under `WindowServer` PID `1659`), or if you saw a delayed Crash Reporter dialog from `22:32:24`/`22:32:41` or a visual freeze/black screen.
2. **If `WindowServer` PID `1659` stays stable with zero-copy `IOSurface` OFF:**
   - We have confirmed `extBoImportIOSurface` (sharing `IOSurface`'s `IOMemoryDescriptor`) was the root cause of `rebuild_one_menu_bar` (`SIGSEGV`) and `IOSurfaceClientRelease` (`DEALLOC_GAP`).
   - Either keep safe `IOSurfaceLock` staging (or dirty-rect staging, already implemented!) as the default for daily-driver stability, **or** re-implement zero-copy safely without mutating `IOSurface`'s `IOMemoryDescriptor` `prepare`/`complete` state (and fix multi-fd `nvp_drm_import_iosurface_fd` + `drmCloseBufferHandle`).
   - Commit the `NVMTLPlugin.mm` change, update `PLAN.md`, and push after refreshing `gh auth`.
3. **If a *new* `WindowServer-*.ips` appears after `22:35`:**
   - Decode it immediately and compare with `22:32:41`.
   - Test with `NVMTLDriver.bundle` temporarily moved aside to confirm whether the crash is in `NVMTLDriver`/`libdrm` or `NVPascalCore`/`NVPascalFB`/OpenCore.
4. **Remaining shader coverage follow-ups (separate from the crash):**
   - Fix last 2 `RenderBox` shaders (`resolve_sample_fragment`, `uber_fragment`).
   - Fix last 4 `MPSImage` shaders (`traceEdges_lines`, `dogConv`, `MIBox_Transpose`, `image_rg_normalized_histogram_local_atomics_2x2`).
   - Fix `MPSMatrix` 70 early-return selection exits.
5. **Remaining hardware items (require physical monitor / interactive test):**
   - `1920x1080@75Hz/100Hz` HDMI flicker (Issue #8).
   - S3 sleep/wake with `SleepDisabled=0` (Issue #9).
6. **Git push:** run `gh auth refresh -h github.com` outside sandbox and `git push origin main`.
