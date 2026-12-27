#ifndef NV_PASCAL_DRM_SHIM_H
#define NV_PASCAL_DRM_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int   nvp_drm_open(const char *path, int flags);
int   nvp_drm_close(int fd);
void *nvp_drm_mmap(void *addr, size_t len, int prot, int flags, int fd, uint64_t offset);
int   nvp_drm_munmap(void *addr, size_t len);

#ifdef __cplusplus
}
#endif

#endif
