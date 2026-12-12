/*
 * The libdrm of xf86drm.h (see there): Linux's DRM requests to RodinMaliGPU as calls of its IOKit user
 * client. A request's number (the low byte of the ioctl code) is the call's selector; its structure
 * (the size in the ioctl code) goes in and comes back. A buffer's memory is the client memory of the type
 * that is its handle (BO_MMAP_OFFSET answers handle << 12); panthor's USER_FLUSH_ID page is type
 * 0xffff0001. Sync object timeouts go to the kernel relative (DRM's are absolute, CLOCK_MONOTONIC).
 *
 * panfrost knows its device by a file descriptor: it gets the read end of a pipe of its own, which means
 * nothing else, and there is one GPU connection in a process. Mesa dups it (panfrost_drm_screen_create:
 * os_dupfd_cloexec), so a descriptor is ours when it is that same pipe (fstat: device and inode), not by
 * its number. The driver answers as panthor 1.5. Failed requests are told on stderr (RODIN DRM: ...).
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include "xf86drm.h"
#include "drm-uapi/panthor_drm.h"

#define RODIN_GPU_SERVICE       "RodinMaliGPU"
#define RODIN_USER_MMIO         0xffff0001u
#define PANTHOR_FLUSH_ID_OFFSET (1ull << 56)

static io_connect_t connection;
static int connection_fd = -1;
static dev_t connection_dev;
static ino_t connection_ino;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static struct {
	mach_vm_address_t address;
	mach_vm_size_t size;
	uint32_t type;
} maps[4096];

int
drmOpenWithType(const char *name, const char *busid, int type)
{
	(void)busid;
	(void)type;
	if (!name || strcmp(name, "panthor") != 0) {
		errno = ENODEV;
		return -1;
	}
	pthread_mutex_lock(&lock);
	if (connection_fd < 0) {
		io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(RODIN_GPU_SERVICE));
		io_connect_t c = 0;
		kern_return_t r = service ? IOServiceOpen(service, mach_task_self(), 0, &c) : kIOReturnNotFound;
		int p[2];
		struct stat st;
		if (r == KERN_SUCCESS && pipe(p) == 0) {
			close(p[1]);
			(void)fcntl(p[0], F_SETFD, FD_CLOEXEC);
			if (fstat(p[0], &st) == 0) {
				connection = c;
				connection_fd = p[0];
				connection_dev = st.st_dev;
				connection_ino = st.st_ino;
			} else {
				close(p[0]);
			}
		}
		fprintf(stderr, "RODIN DRM: %s: open 0x%x, fd %d\n", RODIN_GPU_SERVICE, r, connection_fd);
		if (service) {
			IOObjectRelease(service);
		}
	}
	int fd = connection_fd;
	pthread_mutex_unlock(&lock);
	if (fd < 0) {
		errno = ENODEV;
	}
	return fd;
}

/* fd is the device: our pipe, under any number (dups included) */
static bool
ours(int fd)
{
	if (fd < 0 || connection_fd < 0) {
		return false;
	}
	if (fd == connection_fd) {
		return true;
	}
	struct stat st;
	return fstat(fd, &st) == 0 && st.st_dev == connection_dev && st.st_ino == connection_ino;
}

static int
error_of(kern_return_t r)
{
	switch (r) {
	case kIOReturnSuccess: return 0;
	case kIOReturnTimeout: return ETIME;
	case kIOReturnBadArgument: return EINVAL;
	case kIOReturnNoMemory: return ENOMEM;
	case kIOReturnNoResources: return ENOSPC;
	case kIOReturnBusy: return EBUSY;
	case kIOReturnUnsupported: return EINVAL;
	case kIOReturnVMError: return EFAULT;
	default: return EIO;
	}
}

static int
call(unsigned number, void *data, size_t size)
{
	size_t out = size;
	kern_return_t r = IOConnectCallStructMethod(connection, number, data, size, data, &out);
	int e = error_of(r);
	if (e) {
		/* sync object waits time out as part of their work: not told */
		if (!(r == kIOReturnTimeout && (number == 0xc3 || number == 0xca))) {
			fprintf(stderr, "RODIN DRM: request 0x%02x (%zu bytes) failed: 0x%x\n", number, size, r);
		}
		errno = e;
		return -1;
	}
	return 0;
}

static int64_t
monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int64_t
relative(int64_t absolute)
{
	if (absolute == INT64_MAX) {
		return INT64_MAX;
	}
	int64_t rel = absolute - monotonic_ns();
	return rel > 0 ? rel : 0;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	if (!ours(fd)) {
		fprintf(stderr, "RODIN DRM: ioctl 0x%lx on fd %d: not the GPU\n", request, fd);
		errno = EBADF;
		return -1;
	}
	unsigned number = request & 0xff;
	size_t size = (request >> 16) & 0x1fff;
	/*
	 * Two requests the kernel has nothing to do for, asked 6-9 thousand times a second by xnu124's CoreAnimation on
	 * Metal, each a Mach message there and back: BO_SET_LABEL (a name for debugging, dropped by the kernel) and
	 * BO_MMAP_OFFSET (the handle times 4096, RodinMali.cpp; a handle that is none fails at the mapping).
	 */
	if (number == 0x4d) {
		return 0;
	}
	if (number == 0x46) {
		struct drm_panthor_bo_mmap_offset *m = arg;
		m->offset = (uint64_t)m->handle << 12;
		return 0;
	}
	if (number == 0xc3) {                   /* SYNCOBJ_WAIT */
		struct drm_syncobj_wait w = *(struct drm_syncobj_wait *)arg;
		w.timeout_nsec = relative(w.timeout_nsec);
		int r = call(number, &w, sizeof(w));
		((struct drm_syncobj_wait *)arg)->first_signaled = w.first_signaled;
		return r;
	}
	if (number == 0xca) {                   /* SYNCOBJ_TIMELINE_WAIT */
		struct drm_syncobj_timeline_wait w = *(struct drm_syncobj_timeline_wait *)arg;
		w.timeout_nsec = relative(w.timeout_nsec);
		int r = call(number, &w, sizeof(w));
		((struct drm_syncobj_timeline_wait *)arg)->first_signaled = w.first_signaled;
		return r;
	}
	return call(number, arg, size);
}

int
drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size)
{
	(void)fd;
	return call(0x40 + index, (void *)data, size);
}

int
drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size)
{
	(void)fd;
	return call(0x40 + index, data, size);
}

drmVersionPtr
drmGetVersion(int fd)
{
	if (!ours(fd)) {
		fprintf(stderr, "RODIN DRM: drmGetVersion on fd %d: not the GPU\n", fd);
		errno = EBADF;
		return NULL;
	}
	drmVersionPtr v = calloc(1, sizeof(*v));
	if (!v) {
		return NULL;
	}
	v->version_major = 1;
	v->version_minor = 5;
	v->name = strdup("panthor");
	v->name_len = 7;
	v->date = strdup("20231122");
	v->date_len = 8;
	v->desc = strdup("RodinMaliGPU");
	v->desc_len = 12;
	return v;
}

void
drmFreeVersion(drmVersionPtr version)
{
	if (version) {
		free(version->name);
		free(version->date);
		free(version->desc);
		free(version);
	}
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
	(void)fd;
	switch (capability) {
	case DRM_CAP_SYNCOBJ:
	case DRM_CAP_SYNCOBJ_TIMELINE:
		*value = 1;
		return 0;
	default:
		*value = 0;
		return 0;
	}
}

void *
rodin_drm_mmap(void *addr, size_t length, int prot, int flags, int fd, int64_t offset)
{
	if (!ours(fd)) {
		return mmap(addr, length, prot, flags, fd, offset);
	}
	uint32_t type = (uint64_t)offset == PANTHOR_FLUSH_ID_OFFSET ? RODIN_USER_MMIO : (uint32_t)((uint64_t)offset >> 12);
	mach_vm_address_t a = 0;
	mach_vm_size_t s = 0;
	kern_return_t r = IOConnectMapMemory64(connection, type, mach_task_self(), &a, &s, kIOMapAnywhere);
	if (r != KERN_SUCCESS) {
		fprintf(stderr, "RODIN DRM: map of type 0x%x failed: 0x%x\n", type, r);
		errno = error_of(r) ? error_of(r) : ENOMEM;
		return MAP_FAILED;
	}
	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) {
		if (!maps[i].address) {
			maps[i].address = a;
			maps[i].size = s;
			maps[i].type = type;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	(void)length;
	return (void *)(uintptr_t)a;
}

int
rodin_drm_munmap(void *addr, size_t length)
{
	uint32_t type = 0;
	bool ours = false;
	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) {
		if (maps[i].address == (mach_vm_address_t)(uintptr_t)addr) {
			type = maps[i].type;
			maps[i].address = 0;
			ours = true;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	if (!ours) {
		return munmap(addr, length);
	}
	return IOConnectUnmapMemory64(connection, type, mach_task_self(), (mach_vm_address_t)(uintptr_t)addr) ? -1 : 0;
}

static int
none(void)
{
	errno = ENOSYS;
	return -1;
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd) { (void)fd; (void)handle; (void)flags; (void)prime_fd; return none(); }
/* 0357: the "fd" is an IOSurface's ID; the kernel makes a buffer of the surface's memory (the same one again for the same
 * surface, as Mesa's handle table expects) */
int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	struct rodin_drm_surface r = { .surface = (uint32_t)prime_fd, .handle = 0 };

	*handle = 0;
	if (!ours(fd) || prime_fd <= 0) {
		return none();
	}
	if (call(0x7e, &r, sizeof(r))) {
		return -1;
	}
	*handle = r.handle;
	return 0;
}

int
rodin_drm_surface(struct rodin_drm_surface *s)
{
	if (connection_fd < 0) {
		errno = ENODEV;
		return -1;
	}
	s->handle = 0xffffffffu;        /* only what it is */
	return call(0x7e, s, sizeof(*s));
}

/* the size of what drmPrimeFDToHandle made of prime_fd (lseek on a dma-buf, on Linux) */
uint64_t
rodin_drm_import_size(int prime_fd)
{
	struct rodin_drm_surface s = { .surface = (uint32_t)prime_fd };

	return rodin_drm_surface(&s) ? 0 : s.size;
}
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle) { (void)fd; (void)obj_fd; (void)handle; return none(); }
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd) { (void)fd; (void)handle; (void)obj_fd; return none(); }
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd) { (void)fd; (void)handle; (void)sync_file_fd; return none(); }
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd) { (void)fd; (void)handle; (void)sync_file_fd; return none(); }

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	struct drm_syncobj_create c = { .flags = flags };
	int r = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &c);
	if (!r) {
		*handle = c.handle;
	}
	return r;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
	struct drm_syncobj_destroy d = { .handle = handle };
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d);
}

static int
syncobj_array(int fd, unsigned long request, const uint32_t *handles, uint64_t *points, uint32_t count)
{
	if (points) {
		struct drm_syncobj_timeline_array a = { .handles = (uintptr_t)handles, .points = (uintptr_t)points,
			                                    .count_handles = count };
		return drmIoctl(fd, request, &a);
	}
	struct drm_syncobj_array a = { .handles = (uintptr_t)handles, .count_handles = count };
	return drmIoctl(fd, request, &a);
}

int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count) { return syncobj_array(fd, DRM_IOCTL_SYNCOBJ_RESET, handles, NULL, count); }
int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count) { return syncobj_array(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, handles, NULL, count); }
int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t count) { return syncobj_array(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, handles, points, count); }
int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t count) { return syncobj_array(fd, DRM_IOCTL_SYNCOBJ_QUERY, handles, points, count); }

int
drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t count, uint32_t flags)
{
	struct drm_syncobj_timeline_array a = { .handles = (uintptr_t)handles, .points = (uintptr_t)points,
		                                    .count_handles = count, .flags = flags };
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &a);
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t timeout, unsigned flags, uint32_t *first)
{
	struct drm_syncobj_wait w = { .handles = (uintptr_t)handles, .timeout_nsec = timeout, .count_handles = count,
		                          .flags = flags };
	int r = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w);
	if (!r && first) {
		*first = w.first_signaled;
	}
	/* libdrm returns -errno here (Mesa checks for -ETIME): not -1 */
	return r ? -errno : 0;
}

int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count, int64_t timeout, unsigned flags,
    uint32_t *first)
{
	struct drm_syncobj_timeline_wait w = { .handles = (uintptr_t)handles, .points = (uintptr_t)points,
		                                   .timeout_nsec = timeout, .count_handles = count, .flags = flags };
	int r = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &w);
	if (!r && first) {
		*first = w.first_signaled;
	}
	/* libdrm returns -errno here (Mesa checks for -ETIME): not -1 */
	return r ? -errno : 0;
}

int
drmSyncobjTransfer(int fd, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point, uint32_t flags)
{
	struct drm_syncobj_transfer t = { .src_handle = src, .dst_handle = dst, .src_point = src_point,
		                              .dst_point = dst_point, .flags = flags };
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &t);
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	struct drm_gem_close c = { .handle = handle };
	return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}
