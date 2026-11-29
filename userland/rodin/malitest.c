/*
 * RodinMaliGPU's interface, tested from user space without Mesa: the same requests Mesa's panfrost makes
 * (panthor's DRM interface), ending in step 8's job (a command stream that stores two words) submitted
 * through GROUP_SUBMIT and waited for on a sync object.
 *
 * Built as /sweet/lib/libSweetRendererLoader.dylib on a renderer RAM disk (tools/build-rodin-malitest.sh):
 * the GPU root's backboardd wrapper loads it into backboardd (root) when the kernel was booted with
 * sweetcagpu=1. It runs once, in backboardd only, on a thread of its own that waits (up to 3 minutes) for the
 * service (the kernel brings the GPU up ~30 s after boot, backboardd starts earlier), and writes its
 * lines to /dev/console (the kernel's log).
 * The structures are panthor_drm.h's and drm.h's (MIT, Collabora and others), written out.
 */
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct obj_array { uint32_t stride, count; uint64_t array; };
struct sync_op { uint32_t flags, handle; uint64_t timeline_value; };
struct dev_query { uint32_t type, size; uint64_t pointer; };
struct gpu_info {
	uint32_t gpu_id, gpu_rev, csf_id, l2_features, tiler_features, mem_features, mmu_features,
	    thread_features, max_threads, thread_max_workgroup_size, thread_max_barrier_size,
	    coherency_features, texture_features[4], as_present, selected_coherency;
	uint64_t shader_present, l2_present, tiler_present;
	uint32_t core_features, pad;
	uint64_t gpu_features;
};
struct csif_info { uint32_t csg_slot_count, cs_slot_count, cs_reg_count, scoreboard_slot_count,
	                   unpreserved_cs_reg_count, pad; };
struct vm_create { uint32_t flags, id; uint64_t user_va_range; };
struct vm_bind_op { uint32_t flags, bo_handle; uint64_t bo_offset, va, size; struct obj_array syncs; };
struct vm_bind { uint32_t vm_id, flags; struct obj_array ops; };
struct bo_create { uint64_t size; uint32_t flags, exclusive_vm_id, handle, pad; };
struct bo_mmap_offset { uint32_t handle, pad; uint64_t offset; };
struct queue_create { uint8_t priority, pad[3]; uint32_t ringbuf_size; };
struct group_create { struct obj_array queues; uint8_t max_compute_cores, max_fragment_cores, max_tiler_cores,
	                      priority; uint32_t pad; uint64_t compute_core_mask, fragment_core_mask,
	                      tiler_core_mask; uint32_t vm_id, group_handle; };
struct queue_submit { uint32_t queue_index, stream_size; uint64_t stream_addr; uint32_t latest_flush, pad;
	                      struct obj_array syncs; };
struct group_submit { uint32_t group_handle, pad; struct obj_array queue_submits; };
struct group_get_state { uint32_t group_handle, state, fatal_queues, pad; };
struct group_destroy { uint32_t group_handle, pad; };
struct gem_close { uint32_t handle, pad; };
struct syncobj_create { uint32_t handle, flags; };
struct syncobj_wait { uint64_t handles; int64_t timeout_nsec; uint32_t count_handles, flags, first_signaled,
	                      pad; uint64_t deadline_nsec; };
struct vm_destroy { uint32_t id, pad; };

static int console = -1;

static void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line) - 1, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	/* stderr: backboardd's goes to the console (the root's launchd plist); /dev/console as opened in the
	 * constructor may be closed by backboardd by the time the thread writes */
	(void)write(2, line, n);
	if (console >= 0 && write(console, line, n) < 0) {
		console = -1;
	}
}

static io_connect_t gpu;

static kern_return_t
req(uint32_t nr, void *data, size_t size)
{
	size_t out = size;
	return IOConnectCallStructMethod(gpu, nr, data, size, data, &out);
}

static void
malitest(void)
{
	io_service_t s = 0;
	int waited = 0;
	for (; waited < 180 && !s; waited++) {
		s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RodinMaliGPU"));
		if (!s) {
			sleep(1);
		}
	}
	if (!s) {
		say("RODIN MALITEST: no RodinMaliGPU service after %d s", waited);
		return;
	}
	say("RODIN MALITEST: RodinMaliGPU found after %d s", waited);
	kern_return_t kr = IOServiceOpen(s, mach_task_self(), 0, &gpu);
	IOObjectRelease(s);
	if (kr) {
		say("RODIN MALITEST: open failed 0x%x", kr);
		return;
	}
	struct gpu_info gi = { 0 };
	struct dev_query dq = { 0, sizeof(gi), (uint64_t)(uintptr_t)&gi };
	kr = req(0x40, &dq, sizeof(dq));
	say("RODIN MALITEST: DEV_QUERY gpu: 0x%x size %u: GPU_ID 0x%08x csf 0x%08x shaders 0x%llx tiler 0x%llx mmu 0x%x "
	    "coherency %u", kr, dq.size, gi.gpu_id, gi.csf_id, gi.shader_present, gi.tiler_present, gi.mmu_features,
	    gi.selected_coherency);
	struct csif_info ci = { 0 };
	dq = (struct dev_query){ 1, sizeof(ci), (uint64_t)(uintptr_t)&ci };
	kr = req(0x40, &dq, sizeof(dq));
	say("RODIN MALITEST: DEV_QUERY csif: 0x%x: %u groups x %u queues, %u regs (%u unpreserved), %u scoreboards", kr,
	    ci.csg_slot_count, ci.cs_slot_count, ci.cs_reg_count, ci.unpreserved_cs_reg_count, ci.scoreboard_slot_count);
	struct vm_create vc = { 0, 0, 1ULL << 32 };
	kr = req(0x41, &vc, sizeof(vc));
	say("RODIN MALITEST: VM_CREATE 0x%x id %u", kr, vc.id);
	struct bo_create bc = { 0x10000, 0, 0, 0, 0 };
	kr = req(0x45, &bc, sizeof(bc));
	struct bo_mmap_offset bm = { bc.handle, 0, 0 };
	kern_return_t kr2 = req(0x46, &bm, sizeof(bm));
	mach_vm_address_t cpu = 0;
	mach_vm_size_t len = 0;
	kern_return_t kr3 = IOConnectMapMemory64(gpu, (uint32_t)(bm.offset >> 12), mach_task_self(), &cpu, &len,
	    kIOMapAnywhere);
	say("RODIN MALITEST: BO_CREATE 0x%x handle %u size 0x%llx, MMAP_OFFSET 0x%x 0x%llx, map 0x%x at 0x%llx + 0x%llx", kr,
	    bc.handle, bc.size, kr2, bm.offset, kr3, cpu, len);
	if (kr || kr3 || !vc.id) {
		return;
	}
	/* the GPU's USER page: LATEST_FLUSH_ID at 0, passed with each job so its cache flush is not skipped */
	mach_vm_address_t user = 0;
	mach_vm_size_t user_len = 0;
	kr = IOConnectMapMemory64(gpu, 0xffff0001u, mach_task_self(), &user, &user_len, kIOMapAnywhere);
	volatile uint32_t *flush_id = kr ? NULL : (volatile uint32_t *)user;
	say("RODIN MALITEST: USER page map 0x%x at 0x%llx + 0x%llx: LATEST_FLUSH_ID 0x%x", kr, user, user_len,
	    flush_id ? *flush_id : 0);
	const uint64_t va = 0x10000000;
	struct vm_bind_op op = { 0 << 28, bc.handle, 0, va, 0x10000, { 0, 0, 0 } };
	struct vm_bind vb = { vc.id, 0, { sizeof(op), 1, (uint64_t)(uintptr_t)&op } };
	kr = req(0x43, &vb, sizeof(vb));
	say("RODIN MALITEST: VM_BIND 0x%x", kr);
	/* the stream: MOVE48 d0 = target; MOVE32 r2, r3; STORE_MULTIPLE r2-r3 -> [d0]; WAIT slot 0 */
	volatile uint64_t *stream = (volatile uint64_t *)cpu;
	volatile uint32_t *target = (volatile uint32_t *)(cpu + 0x8000);
	target[0] = 0x11111111u;
	target[1] = 0x22222222u;
	stream[0] = (va + 0x8000) | 0ULL << 48 | 1ULL << 56;
	stream[1] = 0xfeedf00dULL | 2ULL << 48 | 2ULL << 56;
	stream[2] = 0x600dcafeULL | 3ULL << 48 | 2ULL << 56;
	stream[3] = 0x3ULL << 16 | 0ULL << 40 | 2ULL << 48 | 21ULL << 56;
	stream[4] = 0x1ULL << 16 | 3ULL << 56;
	struct syncobj_create sc = { 0, 0 };
	kr = req(0xbf, &sc, sizeof(sc));
	say("RODIN MALITEST: SYNCOBJ_CREATE 0x%x handle %u", kr, sc.handle);
	struct queue_create qc = { 1, { 0 }, 4096 };
	struct group_create gc = { { sizeof(qc), 1, (uint64_t)(uintptr_t)&qc }, 8, 8, 1, 1, 0, ~0ULL, ~0ULL, ~0ULL, vc.id, 0 };
	kr = req(0x47, &gc, sizeof(gc));
	say("RODIN MALITEST: GROUP_CREATE 0x%x handle %u", kr, gc.group_handle);
	if (kr) {
		return;
	}
	struct sync_op so = { 0x80000000u, sc.handle, 0 };
	struct queue_submit qs = { 0, 5 * 8, va, flush_id ? *flush_id : 0, 0, { sizeof(so), 1, (uint64_t)(uintptr_t)&so } };
	struct group_submit gs = { gc.group_handle, 0, { sizeof(qs), 1, (uint64_t)(uintptr_t)&qs } };
	kr = req(0x49, &gs, sizeof(gs));
	uint32_t h = sc.handle;
	struct syncobj_wait sw = { (uint64_t)(uintptr_t)&h, 1000000000LL, 1, 1, 0, 0, 0 };
	kr2 = req(0xc3, &sw, sizeof(sw));
	struct group_get_state gg = { gc.group_handle, 0, 0, 0 };
	kr3 = req(0x4a, &gg, sizeof(gg));
	say("RODIN MALITEST: GROUP_SUBMIT 0x%x, SYNCOBJ_WAIT 0x%x, target %08x %08x (%s), group state 0x%x fatal 0x%x", kr, kr2,
	    target[0], target[1], target[0] == 0xfeedf00du && target[1] == 0x600dcafeu ? "DONE" : "not seen", gg.state,
	    gg.fatal_queues);
	/* a second job on the same queue: the ring wraps around jobs, sequence numbers advance */
	target[0] = 0;
	stream[1] = 0x0badbeefULL | 2ULL << 48 | 2ULL << 56;
	qs.latest_flush = flush_id ? *flush_id : 0;
	kr = req(0x49, &gs, sizeof(gs));
	kr2 = req(0xc3, &sw, sizeof(sw));
	say("RODIN MALITEST: second job (flush id 0x%x): submit 0x%x wait 0x%x target %08x (%s)", qs.latest_flush, kr, kr2,
	    target[0], target[0] == 0x0badbeefu ? "DONE" : "not seen");
	struct group_destroy gd = { gc.group_handle, 0 };
	struct gem_close cl = { bc.handle, 0 };
	struct vm_destroy vd = { vc.id, 0 };
	kr = req(0x48, &gd, sizeof(gd));
	if (flush_id) {
		(void)IOConnectUnmapMemory64(gpu, 0xffff0001u, mach_task_self(), user);
	}
	(void)IOConnectUnmapMemory64(gpu, bc.handle, mach_task_self(), cpu);
	kr2 = req(0x09, &cl, sizeof(cl));
	kr3 = req(0x42, &vd, sizeof(vd));
	say("RODIN MALITEST: GROUP_DESTROY 0x%x GEM_CLOSE 0x%x VM_DESTROY 0x%x: end", kr, kr2, kr3);
	IOServiceClose(gpu);
}

static void *
malitest_thread(void *arg)
{
	(void)arg;
	malitest();
	if (console >= 0) {
		close(console);
	}
	return NULL;
}

__attribute__((constructor)) static void
rodin_malitest(void)
{
	if (strcmp(getprogname(), "backboardd") != 0) {
		return;
	}
	console = open("/dev/console", O_WRONLY);
	say("RODIN MALITEST: in %s (pid %d, uid %d): waiting for the GPU on a thread", getprogname(), getpid(), getuid());
	pthread_t t;
	if (pthread_create(&t, NULL, malitest_thread, NULL) == 0) {
		pthread_detach(t);
	}
}
