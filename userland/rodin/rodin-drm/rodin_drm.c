/*
 * The libdrm of xf86drm.h (see there): Linux's DRM requests to RodinMaliGPU as calls of its IOKit user
 * client. A request's number (the low byte of the ioctl code) is the call's selector; its structure
 * (the size in the ioctl code) goes in and comes back. A buffer's memory is the client memory of the type
 * that is its handle (BO_MMAP_OFFSET answers handle << 12); panthor's USER_FLUSH_ID page is type
 * 0xffff0001. Sync object timeouts go to the kernel relative (DRM's are absolute, CLOCK_MONOTONIC).
 *
 * panfrost knows its device by a file descriptor: it gets a dup of the read end of our private pipe,
 * which means nothing else, and there is one GPU connection in a process. Mesa dups it again
 * (panfrost_drm_screen_create: os_dupfd_cloexec), so a descriptor is ours when it is that same pipe
 * (fstat: device and inode, cached in a lock-free per-fd bitmap), not by a single number. The driver
 * answers as panthor 1.5. Failed requests are told on stderr (RODIN DRM: ...).
 */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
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

#define RODIN_GPU_SERVICE          "RodinMaliGPU"
#define RODIN_USER_MMIO            0xffff0001u
#define RODIN_SURFACE_DESCRIBE     0xffffffffu
#define RODIN_SURFACE_SELECTOR     0x7eu

#define RODIN_MAX_HANDLES          4096u
#define RODIN_ADDR_HASH_SIZE       8192u
#define RODIN_SURF_HASH_SIZE       1024u
#define RODIN_MAX_SYNCOBJS         1024u
#define RODIN_FD_CACHE_BITS        256u
#define RODIN_DEV_QUERY_SLOTS      5u
#define RODIN_DEV_QUERY_MAX_BYTES  256u

static io_connect_t connection;
static int connection_fd = -1;
static dev_t connection_dev;
static ino_t connection_ino;
static uint64_t gpu_fd_bits[RODIN_FD_CACHE_BITS / 64u];
static uint64_t user_mmio_offset = DRM_PANTHOR_USER_MMIO_OFFSET;

static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t map_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t map_cv = PTHREAD_COND_INITIALIZER;
static uint32_t map_waiters;

/* Direct O(1) BO handle -> CPU mapping cache (kept mapped until GEM_CLOSE). */
struct rodin_bo_map {
	mach_vm_address_t address;
	mach_vm_size_t size;
	uint32_t refs;
	uint8_t busy;
};
static struct rodin_bo_map bo_maps[RODIN_MAX_HANDLES];
static uint32_t bo_surface_id[RODIN_MAX_HANDLES];

/* Cached read-only USER_FLUSH_ID MMIO page for this process's connection. */
static mach_vm_address_t user_mmio_va;
static mach_vm_size_t user_mmio_size;
static uint8_t user_mmio_busy;

/* Open-addressed O(1) VA -> handle/type table (Knuth backward-shift deletion). */
struct rodin_addr_entry {
	mach_vm_address_t address;
	mach_vm_size_t size;
	uint32_t type;
};
static struct rodin_addr_entry addr_table[RODIN_ADDR_HASH_SIZE];
static uint32_t addr_count;

/* Open-addressed O(1) live IOSurface ID -> surface metadata & GEM handle cache. */
static struct rodin_drm_surface surf_table[RODIN_SURF_HASH_SIZE];
static uint32_t surf_count;

/* Userspace cache of immutable DRM_IOCTL_PANTHOR_DEV_QUERY results. */
struct rodin_dev_query_cache {
	uint32_t valid;
	uint32_t size;
	uint8_t data[RODIN_DEV_QUERY_MAX_BYTES];
};
static struct rodin_dev_query_cache dev_queries[RODIN_DEV_QUERY_SLOTS];

/* Monotonic timeline points confirmed reached (and CPU-cache synced) by kernel wait. */
static uint64_t sync_known[RODIN_MAX_SYNCOBJS];

static inline void
fd_cache_set(int fd)
{
	if (fd >= 0 && (unsigned)fd < RODIN_FD_CACHE_BITS) {
		uint64_t bit = 1ull << ((unsigned)fd & 63u);
		__atomic_fetch_or(&gpu_fd_bits[(unsigned)fd >> 6], bit, __ATOMIC_RELEASE);
	}
}

static void
fd_cache_flush(void)
{
	for (unsigned i = 0; i < RODIN_FD_CACHE_BITS / 64u; i++) {
		__atomic_store_n(&gpu_fd_bits[i], 0, __ATOMIC_RELEASE);
	}
	int cfd = __atomic_load_n(&connection_fd, __ATOMIC_ACQUIRE);
	if (cfd >= 0) {
		fd_cache_set(cfd);
	}
}

static int
dup_cloexec(int fd)
{
	int d;
#ifdef F_DUPFD_CLOEXEC
	d = fcntl(fd, F_DUPFD_CLOEXEC, 0);
	if (d >= 0) {
		return d;
	}
#endif
	d = dup(fd);
	if (d >= 0) {
		(void)fcntl(d, F_SETFD, FD_CLOEXEC);
	}
	return d;
}

int
drmOpenWithType(const char *name, const char *busid, int type)
{
	(void)busid;
	(void)type;
	if (!name || strcmp(name, "panthor") != 0) {
		errno = ENODEV;
		return -1;
	}
	pthread_mutex_lock(&init_lock);
	if (connection_fd < 0) {
		io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
		    IOServiceMatching(RODIN_GPU_SERVICE));
		io_connect_t c = 0;
		kern_return_t r = service ? IOServiceOpen(service, mach_task_self(), 0, &c) : kIOReturnNotFound;
		if (service) {
			IOObjectRelease(service);
		}
		if (r == KERN_SUCCESS) {
			int p[2];
			struct stat st;
			if (pipe(p) == 0) {
				close(p[1]);
				(void)fcntl(p[0], F_SETFD, FD_CLOEXEC);
				if (fstat(p[0], &st) == 0) {
					connection = c;
					connection_dev = st.st_dev;
					connection_ino = st.st_ino;
					__atomic_store_n(&connection_fd, p[0], __ATOMIC_RELEASE);
					fd_cache_set(p[0]);
				} else {
					close(p[0]);
					IOServiceClose(c);
				}
			} else {
				IOServiceClose(c);
			}
		}
		fprintf(stderr, "RODIN DRM: %s: open 0x%x, fd %d\n", RODIN_GPU_SERVICE, r, connection_fd);
	}
	int master_fd = connection_fd;
	pthread_mutex_unlock(&init_lock);
	if (master_fd < 0) {
		errno = ENODEV;
		return -1;
	}
	int fd = dup_cloexec(master_fd);
	if (fd < 0) {
		return -1;
	}
	fd_cache_set(fd);
	return fd;
}

static bool
ours_slow(int fd)
{
	struct stat st;
	if (fstat(fd, &st) != 0 || st.st_dev != connection_dev || st.st_ino != connection_ino) {
		return false;
	}
	fd_cache_set(fd);
	return true;
}

/* fd is the device: our pipe, under any number (dups included). */
static inline bool
ours(int fd)
{
	if (fd < 0 || __atomic_load_n(&connection_fd, __ATOMIC_ACQUIRE) < 0) {
		return false;
	}
	if ((unsigned)fd < RODIN_FD_CACHE_BITS) {
		uint64_t bit = 1ull << ((unsigned)fd & 63u);
		if (__atomic_load_n(&gpu_fd_bits[(unsigned)fd >> 6], __ATOMIC_ACQUIRE) & bit) {
			return true;
		}
	}
	return ours_slow(fd);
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
	case kIOReturnNotFound: return ENOENT;
#ifdef kIOReturnAborted
	case kIOReturnAborted: return ECANCELED;
#endif
#ifdef kIOReturnNotPermitted
	case kIOReturnNotPermitted: return EACCES;
#endif
#ifdef kIOReturnNotPrivileged
	case kIOReturnNotPrivileged: return EPERM;
#endif
	default: return EIO;
	}
}

static int
call(unsigned number, void *data, size_t size)
{
	size_t out = size;
	kern_return_t r = IOConnectCallStructMethod(connection, number, data, size, data, &out);
	if (r != kIOReturnSuccess) {
		int e = error_of(r);
		/* sync object waits time out as part of their work: not told */
		if (!(r == kIOReturnTimeout && (number == 0xc3u || number == 0xcau))) {
			fprintf(stderr, "RODIN DRM: request 0x%02x (%zu bytes) failed: 0x%x\n", number, size, r);
		}
		errno = e;
		return -1;
	}
	return 0;
}

static inline uint32_t
addr_slot(mach_vm_address_t a)
{
	uint64_t x = (uint64_t)a >> 12;
	x ^= x >> 17;
	x *= 0xbf58476d1ce4e5b9ULL;
	x ^= x >> 31;
	return (uint32_t)x & (RODIN_ADDR_HASH_SIZE - 1u);
}

static void
addr_table_insert(mach_vm_address_t a, mach_vm_size_t s, uint32_t type)
{
	if (!a || addr_count >= RODIN_ADDR_HASH_SIZE - 1u) {
		return;
	}
	const uint32_t mask = RODIN_ADDR_HASH_SIZE - 1u;
	uint32_t i = addr_slot(a);
	while (addr_table[i].address) {
		if (addr_table[i].address == a) {
			addr_table[i].size = s;
			addr_table[i].type = type;
			return;
		}
		i = (i + 1u) & mask;
	}
	addr_table[i].address = a;
	addr_table[i].size = s;
	addr_table[i].type = type;
	addr_count++;
}

static struct rodin_addr_entry *
addr_table_find(mach_vm_address_t a, uint32_t *index_out)
{
	if (!a) {
		return NULL;
	}
	const uint32_t mask = RODIN_ADDR_HASH_SIZE - 1u;
	uint32_t i = addr_slot(a);
	while (addr_table[i].address) {
		if (addr_table[i].address == a) {
			if (index_out) {
				*index_out = i;
			}
			return &addr_table[i];
		}
		i = (i + 1u) & mask;
	}
	return NULL;
}

static void
addr_table_erase_at(uint32_t i)
{
	const uint32_t mask = RODIN_ADDR_HASH_SIZE - 1u;
	uint32_t j = i;
	for (;;) {
		j = (j + 1u) & mask;
		if (!addr_table[j].address) {
			break;
		}
		uint32_t k = addr_slot(addr_table[j].address);
		if (i <= j ? (k <= i || k > j) : (k <= i && k > j)) {
			addr_table[i] = addr_table[j];
			i = j;
		}
	}
	addr_table[i].address = 0;
	addr_table[i].size = 0;
	addr_table[i].type = 0;
	if (addr_count) {
		addr_count--;
	}
}

static void
addr_table_remove(mach_vm_address_t a)
{
	uint32_t idx = 0;
	if (addr_table_find(a, &idx)) {
		addr_table_erase_at(idx);
	}
}

static inline uint32_t
surf_slot(uint32_t sid)
{
	return ((sid * 0x9e3779b1u) >> 22) & (RODIN_SURF_HASH_SIZE - 1u);
}

static struct rodin_drm_surface *
surf_table_find(uint32_t sid)
{
	if (!sid) {
		return NULL;
	}
	const uint32_t mask = RODIN_SURF_HASH_SIZE - 1u;
	uint32_t i = surf_slot(sid);
	while (surf_table[i].surface) {
		if (surf_table[i].surface == sid) {
			return &surf_table[i];
		}
		i = (i + 1u) & mask;
	}
	return NULL;
}

static void
surf_table_insert(const struct rodin_drm_surface *s)
{
	if (!s || !s->surface) {
		return;
	}
	const uint32_t mask = RODIN_SURF_HASH_SIZE - 1u;
	uint32_t i = surf_slot(s->surface);
	while (surf_table[i].surface) {
		if (surf_table[i].surface == s->surface) {
			surf_table[i] = *s;
			return;
		}
		i = (i + 1u) & mask;
	}
	if (surf_count >= (RODIN_SURF_HASH_SIZE * 3u) / 4u) {
		return;
	}
	surf_table[i] = *s;
	surf_count++;
}

static void
surf_table_remove(uint32_t sid)
{
	if (!sid) {
		return;
	}
	const uint32_t mask = RODIN_SURF_HASH_SIZE - 1u;
	uint32_t i = surf_slot(sid);
	while (surf_table[i].surface) {
		if (surf_table[i].surface == sid) {
			uint32_t j = i;
			for (;;) {
				j = (j + 1u) & mask;
				if (!surf_table[j].surface) {
					break;
				}
				uint32_t k = surf_slot(surf_table[j].surface);
				if (i <= j ? (k <= i || k > j) : (k <= i && k > j)) {
					surf_table[i] = surf_table[j];
					i = j;
				}
			}
			memset(&surf_table[i], 0, sizeof(surf_table[i]));
			if (surf_count) {
				surf_count--;
			}
			return;
		}
		i = (i + 1u) & mask;
	}
}

static void
bo_close_cleanup(uint32_t handle)
{
	if (!handle || handle >= RODIN_MAX_HANDLES) {
		return;
	}
	if (__atomic_load_n(&bo_maps[handle].address, __ATOMIC_ACQUIRE) == 0 &&
	    __atomic_load_n(&bo_surface_id[handle], __ATOMIC_ACQUIRE) == 0) {
		return;
	}
	pthread_mutex_lock(&map_lock);
	while (bo_maps[handle].busy) {
		map_waiters++;
		pthread_cond_wait(&map_cv, &map_lock);
		map_waiters--;
	}
	mach_vm_address_t old_addr = bo_maps[handle].address;
	if (old_addr) {
		addr_table_remove(old_addr);
		__atomic_store_n(&bo_maps[handle].address, 0, __ATOMIC_RELEASE);
		bo_maps[handle].size = 0;
		bo_maps[handle].refs = 0;
	}
	uint32_t sid = bo_surface_id[handle];
	if (sid) {
		surf_table_remove(sid);
		__atomic_store_n(&bo_surface_id[handle], 0, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&map_lock);
	if (old_addr) {
		(void)IOConnectUnmapMemory64(connection, handle, mach_task_self(), old_addr);
	}
}

static bool
bo_evict_idle_maps(uint32_t skip_handle)
{
	struct {
		uint32_t handle;
		mach_vm_address_t addr;
	} batch[64];
	bool evicted_any = false;

	for (;;) {
		uint32_t n = 0;
		pthread_mutex_lock(&map_lock);
		for (uint32_t h = 1; h < RODIN_MAX_HANDLES && n < 64u; h++) {
			if (h != skip_handle && bo_maps[h].address && bo_maps[h].refs == 0 && !bo_maps[h].busy) {
				batch[n].handle = h;
				batch[n].addr = bo_maps[h].address;
				addr_table_remove(bo_maps[h].address);
				__atomic_store_n(&bo_maps[h].address, 0, __ATOMIC_RELEASE);
				bo_maps[h].size = 0;
				n++;
			}
		}
		pthread_mutex_unlock(&map_lock);
		if (!n) {
			break;
		}
		evicted_any = true;
		for (uint32_t i = 0; i < n; i++) {
			(void)IOConnectUnmapMemory64(connection, batch[i].handle, mach_task_self(), batch[i].addr);
		}
	}
	return evicted_any;
}

static inline bool
dev_query_is_immutable(uint32_t type)
{
	return type == DRM_PANTHOR_DEV_QUERY_GPU_INFO ||
	       type == DRM_PANTHOR_DEV_QUERY_CSIF_INFO ||
	       type == DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO ||
	       type == DRM_PANTHOR_DEV_QUERY_MMU_INFO;
}

static int
dev_query_cached(struct drm_panthor_dev_query *q)
{
	if (!dev_query_is_immutable(q->type) || q->type >= RODIN_DEV_QUERY_SLOTS) {
		return call(0x40u, q, sizeof(*q));
	}
	struct rodin_dev_query_cache *e = &dev_queries[q->type];
	if (__atomic_load_n(&e->valid, __ATOMIC_ACQUIRE) == 0) {
		pthread_mutex_lock(&init_lock);
		if (__atomic_load_n(&e->valid, __ATOMIC_RELAXED) == 0) {
			uint8_t buf[RODIN_DEV_QUERY_MAX_BYTES];
			memset(buf, 0, sizeof(buf));
			struct drm_panthor_dev_query kq = {
				.type = q->type,
				.size = sizeof(buf),
				.pointer = (uint64_t)(uintptr_t)buf,
			};
			if (call(0x40u, &kq, sizeof(kq)) != 0) {
				pthread_mutex_unlock(&init_lock);
				return -1;
			}
			uint32_t actual = kq.size <= sizeof(buf) ? kq.size : (uint32_t)sizeof(buf);
			memcpy(e->data, buf, actual);
			e->size = actual;
			__atomic_store_n(&e->valid, 1u, __ATOMIC_RELEASE);
		}
		pthread_mutex_unlock(&init_lock);
	}
	if (!q->pointer) {
		q->size = e->size;
		return 0;
	}
	uint32_t copy_len = q->size < e->size ? q->size : e->size;
	if (copy_len > 0) {
		memcpy((void *)(uintptr_t)q->pointer, e->data, copy_len);
	}
	q->size = copy_len;
	return 0;
}

static inline void
sync_raise(uint32_t h, uint64_t pt)
{
	if (!h || h >= RODIN_MAX_SYNCOBJS || !pt) {
		return;
	}
	uint64_t cur = __atomic_load_n(&sync_known[h], __ATOMIC_RELAXED);
	while (pt > cur && !__atomic_compare_exchange_n(&sync_known[h], &cur, pt, true,
	    __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
	}
}

static void
submit_note_syncs(const struct drm_panthor_group_submit *gs)
{
	if (!gs || !gs->queue_submits.array || gs->queue_submits.count > 8u ||
	    gs->queue_submits.stride < sizeof(struct drm_panthor_queue_submit)) {
		return;
	}
	const uint8_t *qbase = (const uint8_t *)(uintptr_t)gs->queue_submits.array;
	for (uint32_t i = 0; i < gs->queue_submits.count; i++) {
		const struct drm_panthor_queue_submit *qs =
		    (const struct drm_panthor_queue_submit *)(const void *)(qbase + (size_t)i * gs->queue_submits.stride);
		if (!qs->syncs.array || qs->syncs.count > 16u ||
		    qs->syncs.stride < sizeof(struct drm_panthor_sync_op)) {
			continue;
		}
		const uint8_t *sbase = (const uint8_t *)(uintptr_t)qs->syncs.array;
		for (uint32_t k = 0; k < qs->syncs.count; k++) {
			const struct drm_panthor_sync_op *op =
			    (const struct drm_panthor_sync_op *)(const void *)(sbase + (size_t)k * qs->syncs.stride);
			if ((op->flags & 0x80000000u) &&
			    (op->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK) == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_SYNCOBJ &&
			    op->handle < RODIN_MAX_SYNCOBJS) {
				__atomic_store_n(&sync_known[op->handle], 0, __ATOMIC_RELEASE);
			}
		}
	}
}

static inline int64_t
monotonic_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static inline int64_t
relative(int64_t absolute)
{
	if (absolute <= 0) {
		return 0;
	}
	if (absolute == INT64_MAX) {
		return INT64_MAX;
	}
	int64_t now = monotonic_ns();
	return absolute > now ? absolute - now : 0;
}

static int
syncobj_timeline_wait_fast(struct drm_syncobj_timeline_wait *uw)
{
	const uint32_t *handles = (const uint32_t *)(uintptr_t)uw->handles;
	const uint64_t *points = (const uint64_t *)(uintptr_t)uw->points;
	const uint32_t count = uw->count_handles;

	if (!count || count > 64u || !handles || !points) {
		errno = EINVAL;
		return -1;
	}
	bool wait_all = (uw->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
	if (wait_all || count == 1u) {
		bool all_reached = true;
		for (uint32_t i = 0; i < count; i++) {
			uint32_t h = handles[i];
			uint64_t pt = points[i];
			if (!h || h >= RODIN_MAX_SYNCOBJS || !pt ||
			    __atomic_load_n(&sync_known[h], __ATOMIC_ACQUIRE) < pt) {
				all_reached = false;
				break;
			}
		}
		if (all_reached) {
			uw->first_signaled = 0;
			return 0;
		}
	} else {
		uint32_t first_hit = count;
		bool all_valid = true;
		for (uint32_t i = 0; i < count; i++) {
			uint32_t h = handles[i];
			uint64_t pt = points[i];
			if (!h || h >= RODIN_MAX_SYNCOBJS || !pt) {
				all_valid = false;
				break;
			}
			uint64_t known = __atomic_load_n(&sync_known[h], __ATOMIC_ACQUIRE);
			if (!known) {
				all_valid = false;
				break;
			}
			if (first_hit == count && known >= pt) {
				first_hit = i;
			}
		}
		if (all_valid && first_hit < count) {
			uw->first_signaled = first_hit;
			return 0;
		}
	}

	struct drm_syncobj_timeline_wait w = *uw;
	w.timeout_nsec = relative(w.timeout_nsec);
	int r = call(0xcau, &w, sizeof(w));
	uw->first_signaled = w.first_signaled;
	if (r == 0) {
		if (wait_all || count == 1u) {
			for (uint32_t i = 0; i < count; i++) {
				sync_raise(handles[i], points[i]);
			}
		} else if (w.first_signaled < count) {
			sync_raise(handles[w.first_signaled], points[w.first_signaled]);
		}
	}
	return r;
}

static int
dispatch_number(int fd, unsigned number, void *arg, size_t size)
{
	if (size > 0 && !arg) {
		errno = EFAULT;
		return -1;
	}
	/*
	 * Requests answered in userland without a Mach round-trip:
	 *   0x4d BO_SET_LABEL         - debug label ignored by kernel (6-9k/s on CoreAnimation)
	 *   0x46 BO_MMAP_OFFSET       - deterministic handle << 12
	 *   0x4e SET_USER_MMIO_OFFSET - user MMIO base for rodin_drm_mmap
	 *   0x4f BO_SYNC              - no-op on ACE-Lite coherent RodinMaliGPU
	 *   0x40 DEV_QUERY            - immutable GPU/CSIF/GROUP_PRIORITIES/MMU cached in userspace
	 */
	switch (number) {
	case 0x4du: /* DRM_IOCTL_PANTHOR_BO_SET_LABEL */
	case 0x4fu: /* DRM_IOCTL_PANTHOR_BO_SYNC */
		return 0;
	case 0x4eu: { /* DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET */
		struct drm_panthor_set_user_mmio_offset *mo = arg;
		if (!mo || (mo->offset != DRM_PANTHOR_USER_MMIO_OFFSET_32BIT &&
		    mo->offset != DRM_PANTHOR_USER_MMIO_OFFSET_64BIT)) {
			errno = EINVAL;
			return -1;
		}
		__atomic_store_n(&user_mmio_offset, mo->offset, __ATOMIC_RELEASE);
		return 0;
	}
	case 0x46u: { /* DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET */
		struct drm_panthor_bo_mmap_offset *m = arg;
		if (!m || !m->handle) {
			errno = EINVAL;
			return -1;
		}
		m->offset = (uint64_t)m->handle << 12;
		return 0;
	}
	case 0x40u: /* DRM_IOCTL_PANTHOR_DEV_QUERY */
		if (size < sizeof(struct drm_panthor_dev_query)) {
			errno = EINVAL;
			return -1;
		}
		return dev_query_cached((struct drm_panthor_dev_query *)arg);
	case 0x0cu: { /* DRM_IOCTL_GET_CAP */
		struct drm_get_cap *cap = arg;
		if (!cap || size < sizeof(*cap)) {
			errno = EINVAL;
			return -1;
		}
		uint64_t v = 0;
		int r = drmGetCap(fd, (uint64_t)cap->capability, &v);
		if (!r) {
			cap->value = v;
		}
		return r;
	}
	case 0x09u: { /* DRM_IOCTL_GEM_CLOSE */
		struct drm_gem_close *cl = arg;
		if (!cl || !cl->handle) {
			errno = EINVAL;
			return -1;
		}
		bo_close_cleanup(cl->handle);
		return call(number, arg, size);
	}
	case 0x42u: { /* DRM_IOCTL_PANTHOR_VM_DESTROY */
		int r = call(number, arg, size);
		fd_cache_flush();
		return r;
	}
	case 0x49u: /* DRM_IOCTL_PANTHOR_GROUP_SUBMIT */
		submit_note_syncs((const struct drm_panthor_group_submit *)arg);
		return call(number, arg, size);
	case 0xbfu: { /* DRM_IOCTL_SYNCOBJ_CREATE */
		struct drm_syncobj_create *sc = arg;
		int r = call(number, arg, size);
		if (r == 0 && sc && sc->handle < RODIN_MAX_SYNCOBJS) {
			__atomic_store_n(&sync_known[sc->handle], 0, __ATOMIC_RELEASE);
		}
		return r;
	}
	case 0xc0u: { /* DRM_IOCTL_SYNCOBJ_DESTROY */
		struct drm_syncobj_destroy *sd = arg;
		if (!sd || !sd->handle) {
			errno = EINVAL;
			return -1;
		}
		if (sd->handle < RODIN_MAX_SYNCOBJS) {
			__atomic_store_n(&sync_known[sd->handle], 0, __ATOMIC_RELEASE);
		}
		int r = call(number, arg, size);
		if (sd->handle < RODIN_MAX_SYNCOBJS) {
			__atomic_store_n(&sync_known[sd->handle], 0, __ATOMIC_RELEASE);
		}
		return r;
	}
	case 0xc3u: { /* DRM_IOCTL_SYNCOBJ_WAIT */
		struct drm_syncobj_wait *uw = arg;
		if (!uw || !uw->count_handles || uw->count_handles > 64u || !uw->handles) {
			errno = EINVAL;
			return -1;
		}
		struct drm_syncobj_wait w = *uw;
		w.timeout_nsec = relative(w.timeout_nsec);
		int r = call(number, &w, sizeof(w));
		uw->first_signaled = w.first_signaled;
		return r;
	}
	case 0xc4u: { /* DRM_IOCTL_SYNCOBJ_RESET */
		struct drm_syncobj_array *sa = arg;
		if (!sa || !sa->count_handles || sa->count_handles > 64u || !sa->handles) {
			errno = EINVAL;
			return -1;
		}
		const uint32_t *h = (const uint32_t *)(uintptr_t)sa->handles;
		for (uint32_t i = 0; i < sa->count_handles; i++) {
			if (h[i] < RODIN_MAX_SYNCOBJS) {
				__atomic_store_n(&sync_known[h[i]], 0, __ATOMIC_RELEASE);
			}
		}
		return call(number, arg, size);
	}
	case 0xcau: /* DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT */
		if (size < sizeof(struct drm_syncobj_timeline_wait)) {
			errno = EINVAL;
			return -1;
		}
		return syncobj_timeline_wait_fast((struct drm_syncobj_timeline_wait *)arg);
	case 0xccu: { /* DRM_IOCTL_SYNCOBJ_TRANSFER */
		struct drm_syncobj_transfer *st = arg;
		if (!st || !st->src_handle || !st->dst_handle) {
			errno = EINVAL;
			return -1;
		}
		if (st->dst_point == 0 && st->dst_handle < RODIN_MAX_SYNCOBJS) {
			__atomic_store_n(&sync_known[st->dst_handle], 0, __ATOMIC_RELEASE);
		}
		return call(number, arg, size);
	}
	default:
		return call(number, arg, size);
	}
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	if (!ours(fd)) {
		fprintf(stderr, "RODIN DRM: ioctl 0x%lx on fd %d: not the GPU\n", request, fd);
		errno = EBADF;
		return -1;
	}
	unsigned number = (unsigned)(request & 0xfful);
	size_t size = (size_t)((request >> 16) & 0x1ffful);
	return dispatch_number(fd, number, arg, size);
}

int
drmCommandWrite(int fd, unsigned long index, const void *data, unsigned long size)
{
	if (!ours(fd)) {
		errno = EBADF;
		return -1;
	}
	if (index >= DRM_COMMAND_END - DRM_COMMAND_BASE) {
		errno = EINVAL;
		return -1;
	}
	return dispatch_number(fd, (unsigned)(DRM_COMMAND_BASE + index), (void *)(uintptr_t)data, (size_t)size);
}

int
drmCommandWriteRead(int fd, unsigned long index, void *data, unsigned long size)
{
	if (!ours(fd)) {
		errno = EBADF;
		return -1;
	}
	if (index >= DRM_COMMAND_END - DRM_COMMAND_BASE) {
		errno = EINVAL;
		return -1;
	}
	return dispatch_number(fd, (unsigned)(DRM_COMMAND_BASE + index), data, (size_t)size);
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
	if (!v->name || !v->date || !v->desc) {
		drmFreeVersion(v);
		errno = ENOMEM;
		return NULL;
	}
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
	if (!ours(fd)) {
		errno = EBADF;
		return -1;
	}
	if (!value) {
		errno = EINVAL;
		return -1;
	}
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

static void *
map_user_mmio(size_t length)
{
	mach_vm_address_t cached = __atomic_load_n(&user_mmio_va, __ATOMIC_ACQUIRE);
	if (cached && length <= user_mmio_size) {
		return (void *)(uintptr_t)cached;
	}
	pthread_mutex_lock(&map_lock);
	while (user_mmio_busy) {
		map_waiters++;
		pthread_cond_wait(&map_cv, &map_lock);
		map_waiters--;
	}
	if (user_mmio_va && length <= user_mmio_size) {
		mach_vm_address_t a = user_mmio_va;
		pthread_mutex_unlock(&map_lock);
		return (void *)(uintptr_t)a;
	}
	user_mmio_busy = 1;
	pthread_mutex_unlock(&map_lock);

	mach_vm_address_t a = 0;
	mach_vm_size_t s = 0;
	kern_return_t r = IOConnectMapMemory64(connection, RODIN_USER_MMIO, mach_task_self(), &a, &s, kIOMapAnywhere);

	pthread_mutex_lock(&map_lock);
	user_mmio_busy = 0;
	if (r == KERN_SUCCESS) {
		user_mmio_size = s;
		__atomic_store_n(&user_mmio_va, a, __ATOMIC_RELEASE);
	}
	if (map_waiters) {
		pthread_cond_broadcast(&map_cv);
	}
	pthread_mutex_unlock(&map_lock);

	if (r != KERN_SUCCESS) {
		fprintf(stderr, "RODIN DRM: map of type 0x%x failed: 0x%x\n", RODIN_USER_MMIO, r);
		int e = error_of(r);
		errno = e ? e : ENOMEM;
		return MAP_FAILED;
	}
	return (void *)(uintptr_t)a;
}

void *
rodin_drm_mmap(void *addr, size_t length, int prot, int flags, int fd, int64_t offset)
{
	if (!ours(fd)) {
		return mmap(addr, length, prot, flags, fd, offset);
	}
	uint64_t uoff = (uint64_t)offset;
	if (uoff == DRM_PANTHOR_USER_MMIO_OFFSET_64BIT ||
	    uoff == DRM_PANTHOR_USER_MMIO_OFFSET_32BIT ||
	    uoff == __atomic_load_n(&user_mmio_offset, __ATOMIC_ACQUIRE)) {
		return map_user_mmio(length);
	}

	uint32_t type = (uint32_t)(uoff >> 12);
	if (!type) {
		errno = EINVAL;
		return MAP_FAILED;
	}

	bool cacheable = (type < RODIN_MAX_HANDLES && addr == NULL && !(flags & MAP_FIXED));
	if (cacheable) {
		pthread_mutex_lock(&map_lock);
		while (bo_maps[type].busy) {
			map_waiters++;
			pthread_cond_wait(&map_cv, &map_lock);
			map_waiters--;
		}
		if (bo_maps[type].address && length <= bo_maps[type].size) {
			mach_vm_address_t hit = bo_maps[type].address;
			bo_maps[type].refs++;
			pthread_mutex_unlock(&map_lock);
			return (void *)(uintptr_t)hit;
		}
		bo_maps[type].busy = 1;
		pthread_mutex_unlock(&map_lock);
	}

	mach_vm_address_t a = 0;
	mach_vm_size_t s = 0;
	kern_return_t r = IOConnectMapMemory64(connection, type, mach_task_self(), &a, &s, kIOMapAnywhere);
	if (r != KERN_SUCCESS &&
	    (r == kIOReturnNoMemory || r == kIOReturnNoResources || r == kIOReturnVMError) &&
	    bo_evict_idle_maps(cacheable ? type : 0u)) {
		a = 0;
		s = 0;
		r = IOConnectMapMemory64(connection, type, mach_task_self(), &a, &s, kIOMapAnywhere);
	}

	if (cacheable) {
		pthread_mutex_lock(&map_lock);
		bo_maps[type].busy = 0;
		if (r == KERN_SUCCESS) {
			bo_maps[type].size = s;
			bo_maps[type].refs = 1;
			__atomic_store_n(&bo_maps[type].address, a, __ATOMIC_RELEASE);
			addr_table_insert(a, s, type);
		}
		if (map_waiters) {
			pthread_cond_broadcast(&map_cv);
		}
		pthread_mutex_unlock(&map_lock);
	} else if (r == KERN_SUCCESS) {
		pthread_mutex_lock(&map_lock);
		addr_table_insert(a, s, type);
		pthread_mutex_unlock(&map_lock);
	}

	if (r != KERN_SUCCESS) {
		fprintf(stderr, "RODIN DRM: map of type 0x%x failed: 0x%x\n", type, r);
		int e = error_of(r);
		errno = e ? e : ENOMEM;
		return MAP_FAILED;
	}
	return (void *)(uintptr_t)a;
}

int
rodin_drm_munmap(void *addr, size_t length)
{
	mach_vm_address_t target = (mach_vm_address_t)(uintptr_t)addr;
	if (!target) {
		errno = EINVAL;
		return -1;
	}
	mach_vm_address_t mmio = __atomic_load_n(&user_mmio_va, __ATOMIC_ACQUIRE);
	if (mmio && target == mmio) {
		fd_cache_flush();
		return 0;
	}

	uint32_t type = 0;
	bool found = false;
	bool defer_unmap = false;

	pthread_mutex_lock(&map_lock);
	uint32_t idx = 0;
	struct rodin_addr_entry *entry = addr_table_find(target, &idx);
	if (entry) {
		found = true;
		type = entry->type;
		if (type > 0 && type < RODIN_MAX_HANDLES && bo_maps[type].address == target) {
			if (bo_maps[type].refs > 0) {
				bo_maps[type].refs--;
			}
			/* Keep mapping cached in task VM until GEM_CLOSE(type). */
			defer_unmap = true;
		} else {
			addr_table_erase_at(idx);
		}
	}
	pthread_mutex_unlock(&map_lock);

	if (!found) {
		return munmap(addr, length);
	}
	if (defer_unmap) {
		return 0;
	}
	kern_return_t r = IOConnectUnmapMemory64(connection, type, mach_task_self(), target);
	if (r != KERN_SUCCESS) {
		errno = error_of(r);
		return -1;
	}
	return 0;
}

static int
none(void)
{
	errno = ENOSYS;
	return -1;
}

int
drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
	(void)fd;
	(void)handle;
	(void)flags;
	(void)prime_fd;
	return none();
}

/* 0357: the "fd" is an IOSurface's ID; the kernel makes a buffer of the surface's memory (the same one again for the same
 * surface, as Mesa's handle table expects) */
int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	if (!handle) {
		errno = EINVAL;
		return -1;
	}
	*handle = 0;
	if (!ours(fd) || prime_fd <= 0) {
		return none();
	}

	uint32_t sid = (uint32_t)prime_fd;
	pthread_mutex_lock(&map_lock);
	struct rodin_drm_surface *cached = surf_table_find(sid);
	if (cached && cached->handle) {
		*handle = cached->handle;
		pthread_mutex_unlock(&map_lock);
		return 0;
	}
	pthread_mutex_unlock(&map_lock);

	struct rodin_drm_surface r;
	memset(&r, 0, sizeof(r));
	r.surface = sid;
	if (call(RODIN_SURFACE_SELECTOR, &r, sizeof(r))) {
		return -1;
	}

	if (r.handle > 0 && r.handle < RODIN_MAX_HANDLES) {
		pthread_mutex_lock(&map_lock);
		surf_table_insert(&r);
		__atomic_store_n(&bo_surface_id[r.handle], sid, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&map_lock);
	}
	*handle = r.handle;
	return 0;
}

int
rodin_drm_surface(struct rodin_drm_surface *s)
{
	if (!s) {
		errno = EINVAL;
		return -1;
	}
	if (__atomic_load_n(&connection_fd, __ATOMIC_ACQUIRE) < 0) {
		errno = ENODEV;
		return -1;
	}
	if (!s->surface) {
		errno = EINVAL;
		return -1;
	}
	pthread_mutex_lock(&map_lock);
	struct rodin_drm_surface *cached = surf_table_find(s->surface);
	if (cached) {
		*s = *cached;
		s->handle = 0;
		pthread_mutex_unlock(&map_lock);
		return 0;
	}
	pthread_mutex_unlock(&map_lock);

	s->handle = RODIN_SURFACE_DESCRIBE; /* only what it is */
	return call(RODIN_SURFACE_SELECTOR, s, sizeof(*s));
}

/* the size of what drmPrimeFDToHandle made of prime_fd (lseek on a dma-buf, on Linux) */
uint64_t
rodin_drm_import_size(int prime_fd)
{
	if (prime_fd <= 0 || __atomic_load_n(&connection_fd, __ATOMIC_ACQUIRE) < 0) {
		return 0;
	}
	uint32_t sid = (uint32_t)prime_fd;
	pthread_mutex_lock(&map_lock);
	struct rodin_drm_surface *cached = surf_table_find(sid);
	if (cached) {
		uint64_t sz = cached->size;
		pthread_mutex_unlock(&map_lock);
		return sz;
	}
	pthread_mutex_unlock(&map_lock);

	struct rodin_drm_surface s;
	memset(&s, 0, sizeof(s));
	s.surface = sid;
	return rodin_drm_surface(&s) ? 0 : s.size;
}

int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle) { (void)fd; (void)obj_fd; (void)handle; return none(); }
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd) { (void)fd; (void)handle; (void)obj_fd; return none(); }
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd) { (void)fd; (void)handle; (void)sync_file_fd; return none(); }
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd) { (void)fd; (void)handle; (void)sync_file_fd; return none(); }

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	if (!handle) {
		errno = EINVAL;
		return -1;
	}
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
syncobj_binary_array(int fd, unsigned long request, const uint32_t *handles, uint32_t count)
{
	if (!handles || !count || count > 64u) {
		errno = EINVAL;
		return -1;
	}
	struct drm_syncobj_array a = {
		.handles = (uintptr_t)handles,
		.count_handles = count,
	};
	return drmIoctl(fd, request, &a);
}

static int
syncobj_timeline_array_op(int fd, unsigned long request, const uint32_t *handles, uint64_t *points,
    uint32_t count, uint32_t flags)
{
	if (!handles || !points || !count || count > 64u) {
		errno = EINVAL;
		return -1;
	}
	struct drm_syncobj_timeline_array a = {
		.handles = (uintptr_t)handles,
		.points = (uintptr_t)points,
		.count_handles = count,
		.flags = flags,
	};
	return drmIoctl(fd, request, &a);
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count)
{
	return syncobj_binary_array(fd, DRM_IOCTL_SYNCOBJ_RESET, handles, count);
}

int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t count)
{
	return syncobj_binary_array(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, handles, count);
}

int
drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t count)
{
	return syncobj_timeline_array_op(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, handles, points, count, 0);
}

int
drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t count)
{
	return syncobj_timeline_array_op(fd, DRM_IOCTL_SYNCOBJ_QUERY, handles, points, count, 0);
}

int
drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t count, uint32_t flags)
{
	return syncobj_timeline_array_op(fd, DRM_IOCTL_SYNCOBJ_QUERY, handles, points, count, flags);
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t timeout, unsigned flags, uint32_t *first)
{
	if (!handles || !count || count > 64u) {
		errno = EINVAL;
		return -EINVAL;
	}
	struct drm_syncobj_wait w = {
		.handles = (uintptr_t)handles,
		.timeout_nsec = timeout,
		.count_handles = count,
		.flags = flags,
	};
	int r = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &w);
	if (!r && first) {
		*first = w.first_signaled;
	}
	/* libdrm returns -errno here (Mesa checks for -ETIME): not -1 */
	return r ? -errno : 0;
}

int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count, int64_t timeout,
    unsigned flags, uint32_t *first)
{
	if (!handles || !points || !count || count > 64u) {
		errno = EINVAL;
		return -EINVAL;
	}
	struct drm_syncobj_timeline_wait w = {
		.handles = (uintptr_t)handles,
		.points = (uintptr_t)points,
		.timeout_nsec = timeout,
		.count_handles = count,
		.flags = flags,
	};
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
	struct drm_syncobj_transfer t = {
		.src_handle = src,
		.dst_handle = dst,
		.src_point = src_point,
		.dst_point = dst_point,
		.flags = flags,
	};
	return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &t);
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	struct drm_gem_close c = { .handle = handle };
	return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}
