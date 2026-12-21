/*
 * What Mesa's panfrost (on the panthor kmod) takes from libdrm's xf86drm.h, for a system without Linux's
 * DRM: the declarations here, the functions in rodin_drm.c, which carry the requests to the kernel's GPU
 * driver (the IOKit service RodinMaliGPU, iokit/Kernel/arm/RodinMali.cpp) as calls of its user client.
 * The request numbers and their structures are Linux's (Mesa's include/drm-uapi). In the shape of the
 * HakiOS project's redwood-drm (MIT), written for panthor.
 */
#ifndef RODIN_XF86DRM_H
#define RODIN_XF86DRM_H

#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "drm-uapi/drm.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DRM_NODE_PRIMARY        0
#define DRM_NODE_RENDER         2
#define DRM_CLOEXEC             O_CLOEXEC
#define DRM_RDWR                O_RDWR

typedef struct _drmVersion {
	int version_major, version_minor, version_patchlevel;
	int name_len;
	char *name;
	int date_len;
	char *date;
	int desc_len;
	char *desc;
} drmVersion, *drmVersionPtr;

int drmOpenWithType(const char *name, const char *busid, int type);
int drmIoctl(int fd, unsigned long request, void *arg);
int drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size);
int drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size);
drmVersionPtr drmGetVersion(int fd);
void drmFreeVersion(drmVersionPtr version);
int drmGetCap(int fd, uint64_t capability, uint64_t *value);

/* Buffers and fences as file descriptors: none here (these fail with ENOSYS). */
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle);
int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle);
int drmSyncobjDestroy(int fd, uint32_t handle);
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count);
int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count);
int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t count);
int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t count);
int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t count, uint32_t flags);
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle);
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd);
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd);
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd);
int drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t timeout, unsigned flags, uint32_t *first);
int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count, int64_t timeout,
    unsigned flags, uint32_t *first);
int drmSyncobjTransfer(int fd, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point, uint32_t flags);
int drmCloseBufferHandle(int fd, uint32_t handle);

/*
 * Not libdrm's: mmap() on the device, which has no file here. offset is what BO_MMAP_OFFSET answered (a
 * buffer: handle << 12) or panthor's USER_FLUSH_ID page; the whole buffer is mapped, from its start.
 * Other descriptors go to the system's mmap/munmap.
 */
void *rodin_drm_mmap(void *addr, size_t length, int prot, int flags, int fd, int64_t offset);
int rodin_drm_munmap(void *addr, size_t length);

/*
 * Not libdrm's: an IOSurface as a buffer (RodinMaliGPU's request 0x7e, kernel patch 0357). The "dma-buf fd" Mesa
 * imports (drmPrimeFDToHandle) is the surface's ID; rodin_drm_surface() only describes it (handle out 0).
 */
struct rodin_drm_surface {
	uint32_t surface, handle;
	uint64_t size;
	uint32_t offset, row_bytes, width, height, pixel_format, planes;
};
int rodin_drm_surface(struct rodin_drm_surface *s);
uint64_t rodin_drm_import_size(int prime_fd);

#ifdef __cplusplus
}
#endif

#endif
