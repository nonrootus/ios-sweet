/*
 * The libdrm of xf86drm.h (see there): Linux's DRM requests to RodinMaliGPU as calls of its IOKit user
 * client. A request's number (the low byte of the ioctl code) is the call's selector; its structure
 * (the size in the ioctl code) goes in and comes back. A buffer's memory is the client memory of the type
 * that is its handle (BO_MMAP_OFFSET answers handle << 12); panthor's USER_FLUSH_ID page is type
 * 0xffff0001. Sync object timeouts go to the kernel relative (DRM's are absolute, CLOCK_MONOTONIC).
 *
 * panfrost knows its device by a file descriptor: it gets one that means nothing (/dev/null), and there
 * is one GPU connection in a process. The driver answers as panthor 1.5.
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include "xf86drm.h"

#define RODIN_GPU_SERVICE       "RodinMaliGPU"
#define RODIN_USER_MMIO         0xffff0001u
#define PANTHOR_FLUSH_ID_OFFSET (1ull << 56)

static io_connect_t connection;
static int connection_fd = -1;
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
		if (service && IOServiceOpen(service, mach_task_self(), 0, &c) == KERN_SUCCESS) {
			connection = c;
			connection_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
		}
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
	if (fd != connection_fd || fd < 0) {
		errno = EBADF;
		return -1;
	}
	unsigned number = request & 0xff;
	size_t size = (request >> 16) & 0x1fff;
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
	if (fd != connection_fd || fd < 0) {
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
	if (fd != connection_fd || fd < 0) {
		return mmap(addr, length, prot, flags, fd, offset);
	}
	uint32_t type = (uint64_t)offset == PANTHOR_FLUSH_ID_OFFSET ? RODIN_USER_MMIO : (uint32_t)((uint64_t)offset >> 12);
	mach_vm_address_t a = 0;
	mach_vm_size_t s = 0;
	kern_return_t r = IOConnectMapMemory64(connection, type, mach_task_self(), &a, &s, kIOMapAnywhere);
	if (r != KERN_SUCCESS) {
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
int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle) { (void)fd; (void)prime_fd; (void)handle; return none(); }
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
	return r;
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
	return r;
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
