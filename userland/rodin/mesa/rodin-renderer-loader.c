/*
 * The renderer loader of the rodin GPU root, /sweet/lib/libSweetRendererLoader.dylib on the renderer RAM disk:
 * loaded into backboardd by the root's wrapper (sweetcagpu=1) and into SpringBoard by the kernel (0200).
 * Made from sweet's userland/gpu/sweet-renderer-loader.c.
 *
 *   SpringBoard: CoreImage contexts on the CPU renderer (as sweet: there is no OpenGL ES of Apple's behind them).
 *   SpringBoard also: the flashlight's button (kern.rodin_torch, kernel 0379).
 *   backboardd, with sweetcagpu=1 and the 20H392 shared cache:
 *     gltestenv=NAME:VALUE/NAME:VALUE ('+' in a value is ',') from the boot-args into the environment first,
 *       so Mesa's options (PAN_MESA_DEBUG=linear, ...) reach it;
 *     rodingltest=1: the GL test (libRodinGLTest.dylib) instead of the renderer;
 *     otherwise wait for RodinMaliGPU, then load libSweetEAGL.dylib, which puts Mesa behind CoreAnimation's
 *       OpenGL ES renderer. The kernel has the GPU up some 30 s after boot, later than backboardd starts; a
 *       context made before would be softpipe's, so the wait holds backboardd (up to rodincawait seconds,
 *       default 90) and gives up on the GPU after that (CoreAnimation stays on the CPU).
 * Lines on stderr ("RODIN CA:"), which backboardd's wrapper sends to the console log.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>

static char bootargs[1024];

static void
read_bootargs(void)
{
	size_t size = sizeof(bootargs) - 1;
	if (sysctlbyname("kern.bootargs", bootargs, &size, NULL, 0) != 0 || size >= sizeof(bootargs)) {
		bootargs[0] = 0;
		return;
	}
	bootargs[size] = 0;
}

/* the value of NAME= in the boot-args (copied into out), or NULL */
static const char *
bootarg(const char *name, char *out, size_t outsize)
{
	size_t n = strlen(name);
	for (const char *p = bootargs; *p;) {
		while (*p == ' ') {
			p++;
		}
		const char *end = strchr(p, ' ');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		if (len > n && strncmp(p, name, n) == 0 && p[n] == '=') {
			size_t v = len - n - 1;
			if (v >= outsize) {
				v = outsize - 1;
			}
			memcpy(out, p + n + 1, v);
			out[v] = 0;
			return out;
		}
		p += len;
	}
	return NULL;
}

static void
bootarg_env(void)
{
	char value[512];
	if (!bootarg("gltestenv", value, sizeof(value))) {
		return;
	}
	char *save = NULL;
	for (char *v = strtok_r(value, "/", &save); v; v = strtok_r(NULL, "/", &save)) {
		char *colon = strchr(v, ':');
		if (!colon) {
			continue;
		}
		*colon = 0;
		for (char *c = colon + 1; *c; c++) {
			if (*c == '+') {
				*c = ',';
			}
		}
		setenv(v, colon + 1, 1);
		fprintf(stderr, "RODIN CA: env %s=%s\n", v, colon + 1);
	}
}

static bool
supported_shared_cache(void)
{
	/* iPhone X iOS 16.7.16 (20H392): EAGL's function table is private ABI. */
	static const uuid_t supported = {
		0x8f, 0x97, 0x04, 0x52, 0xc9, 0xe3, 0x3e, 0x88,
		0xb1, 0x14, 0xfe, 0xb1, 0x86, 0x4b, 0xc9, 0xe0,
	};
	bool (*cache_uuid)(uuid_t) = (bool (*)(uuid_t))dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_uuid");
	uuid_t actual;
	return cache_uuid && cache_uuid(actual) && memcmp(actual, supported, sizeof(actual)) == 0;
}

/* SpringBoard: kCIContextUseSoftwareRenderer for every CoreImage context (sweet's reason: CI::GLContext::init
 * calls into an OpenGL ES that has no driver here) */
static IMP ci_original_init;

static id
ci_init_with_options(id self, SEL cmd, CFDictionaryRef options)
{
	CFMutableDictionaryRef forced = options ? CFDictionaryCreateMutableCopy(NULL, 0, options) :
	    CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (forced) {
		CFDictionarySetValue(forced, CFSTR("software_renderer"), kCFBooleanTrue);
	}
	id context = ((id (*)(id, SEL, CFDictionaryRef))ci_original_init)(self, cmd, forced ? forced : options);
	if (forced) {
		CFRelease(forced);
	}
	return context;
}

static void
ci_on_cpu(void)
{
	if (ci_original_init) {
		return;
	}
	Class cls = objc_getClass("CIContext");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("initWithOptions:")) : NULL;
	if (!method) {
		return;
	}
	ci_original_init = method_setImplementation(method, (IMP)ci_init_with_options);
	fputs("RODIN CA: CoreImage contexts of SpringBoard use the CPU renderer\n", stderr);
}

/*
 * SpringBoard: the flashlight. AVFlashlight asks mediaserverd, which asks the camera for its LED; there is no camera here. The
 * kernel has the LED itself (kern.rodin_torch: 0 off, 1..4), so AVFlashlight's methods go there. Control Center shows the button
 * only where MobileGestalt says "camera-flash": the module is asked for its needs without that one.
 * Nothing is changed on the disk, and only if the kernel has the sysctl. Every method is replaced only if it is there.
 */
static float torch_level;
static int torch_hooks = -1;            /* methods replaced; -1: no flashlight in the kernel */
static IMP torch_original_needs;
static IMP torch_original_enabled;

static bool
torch_set(float level)
{
	int value = level <= 0 ? 0 : level >= 1 ? 4 : 1 + (int)(level * 4);
	if (value > 4) {
		value = 4;
	}
	if (sysctlbyname("kern.rodin_torch", NULL, NULL, &value, sizeof(value)) != 0) {
		perror("RODIN TORCH: kern.rodin_torch");
		return false;
	}
	torch_level = value ? level : 0;
	return true;
}

static void
torch_change(id self, float level)
{
	/* the button follows it by key-value observing */
	((void (*)(id, SEL, CFStringRef))objc_msgSend)(self, sel_registerName("willChangeValueForKey:"), CFSTR("flashlightLevel"));
	(void)torch_set(level);
	((void (*)(id, SEL, CFStringRef))objc_msgSend)(self, sel_registerName("didChangeValueForKey:"), CFSTR("flashlightLevel"));
}

static BOOL torch_yes(id self, SEL cmd) { (void)self; (void)cmd; return YES; }
static BOOL torch_no(id self, SEL cmd) { (void)self; (void)cmd; return NO; }
static float torch_get_level(id self, SEL cmd) { (void)self; (void)cmd; return torch_level; }

static id
torch_init(id self, SEL cmd)
{
	struct objc_super super = { self, objc_getClass("NSObject") };
	return ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&super, cmd);
}

/* its own dealloc takes apart what its own init made, which torch_init does not */
static void
torch_dealloc(id self, SEL cmd)
{
	struct objc_super super = { self, objc_getClass("NSObject") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&super, cmd);
}

static BOOL
torch_set_level(id self, SEL cmd, float level, id *error)
{
	(void)cmd;
	if (error) {
		*error = nil;
	}
	torch_change(self, level);
	return YES;
}

static BOOL
torch_on(id self, SEL cmd, id *error)
{
	return torch_set_level(self, cmd, 1, error);
}

static void
torch_off(id self, SEL cmd)
{
	(void)cmd;
	torch_change(self, 0);
}

/* a set of the module's needs, without the camera's flash */
static id
torch_needs(id self, SEL cmd, id info)
{
	id needs = ((id (*)(id, SEL, id))torch_original_needs)(self, cmd, info);
	SEL has = sel_registerName("containsObject:"), copy = sel_registerName("mutableCopy");
	if (!needs || !class_respondsToSelector(object_getClass(needs), has) ||
	    !((BOOL (*)(id, SEL, CFStringRef))objc_msgSend)(needs, has, CFSTR("camera-flash"))) {
		return needs;
	}
	id fewer = ((id (*)(id, SEL))objc_msgSend)(needs, copy);
	((void (*)(id, SEL, CFStringRef))objc_msgSend)(fewer, sel_registerName("removeObject:"), CFSTR("camera-flash"));
	fputs("RODIN TORCH: the flashlight's button is let into Control Center\n", stderr);
	return ((id (*)(id, SEL))objc_msgSend)(fewer, sel_registerName("autorelease"));
}

/*
 * Control Center's list of the user's modules was made on the first boot, when the flashlight's module was not
 * allowed (no "camera-flash"), so it is not on it, and Settings cannot add it (its own process has no hook).
 * SpringBoard's settings provider gives the list with the flashlight at its end when it is missing.
 */
static id
torch_enabled(id self, SEL cmd)
{
	id ids = ((id (*)(id, SEL))torch_original_enabled)(self, cmd);
	CFStringRef light = CFSTR("com.apple.control-center.FlashlightModule");
	if (!ids || !class_respondsToSelector(object_getClass(ids), sel_registerName("arrayByAddingObject:")) ||
	    ((BOOL (*)(id, SEL, CFStringRef))objc_msgSend)(ids, sel_registerName("containsObject:"), light)) {
		return ids;
	}
	static bool told;
	if (!told) {
		told = true;
		fputs("RODIN TORCH: the flashlight's module is put on Control Center's list\n", stderr);
	}
	return ((id (*)(id, SEL, CFStringRef))objc_msgSend)(ids, sel_registerName("arrayByAddingObject:"), light);
}

static IMP
torch_replace(Class cls, const char *name, IMP imp)
{
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName(name)) : NULL;
	if (!method) {
		return NULL;
	}
	/* the class's own method, not one it has from its parent */
	if (class_getSuperclass(cls) && method == class_getInstanceMethod(class_getSuperclass(cls), sel_registerName(name))) {
		return NULL;
	}
	torch_hooks++;
	return method_setImplementation(method, imp);
}

static void
torch_hook(void)
{
	static bool light, center, settings;
	if (torch_hooks < 0) {
		return;
	}
	Class cls = light ? Nil : objc_getClass("AVFlashlight");
	if (cls) {
		light = true;
		torch_hooks = 0;
		torch_replace(object_getClass((id)cls), "hasFlashlight", (IMP)torch_yes);
		torch_replace(cls, "init", (IMP)torch_init);
		torch_replace(cls, "dealloc", (IMP)torch_dealloc);
		torch_replace(cls, "isAvailable", (IMP)torch_yes);
		torch_replace(cls, "isOverheated", (IMP)torch_no);
		torch_replace(cls, "flashlightLevel", (IMP)torch_get_level);
		torch_replace(cls, "setFlashlightLevel:withError:", (IMP)torch_set_level);
		torch_replace(cls, "turnPowerOnWithError:", (IMP)torch_on);
		torch_replace(cls, "turnPowerOff", (IMP)torch_off);
		fprintf(stderr, "RODIN TORCH: AVFlashlight drives the kernel's flashlight (%d of 9 methods)\n", torch_hooks);
	}
	cls = center ? Nil : objc_getClass("CCSModuleMetadata");
	if (cls) {
		center = true;
		torch_original_needs = torch_replace(object_getClass((id)cls), "_requiredCapabilitiesForInfoDictionary:", (IMP)torch_needs);
		fprintf(stderr, "RODIN TORCH: Control Center's list of needs %s\n", torch_original_needs ? "found" : "NOT FOUND");
	}
	cls = settings ? Nil : objc_getClass("CCSModuleSettingsProvider");
	if (cls) {
		settings = true;
		torch_original_enabled = torch_replace(cls, "orderedUserEnabledModuleIdentifiers", (IMP)torch_enabled);
		fprintf(stderr, "RODIN TORCH: Control Center's list of modules %s\n", torch_original_enabled ? "found" : "NOT FOUND");
	}
}

static int vib_hooks = -1;
static IMP vib_original_play;
static uint64_t vib_last_ns;

static void
vib_marker(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
}

static void
vib_play_feedback(id self, SEL cmd, id feedback, double minInterval, double *since, BOOL regularPace)
{
	if (vib_original_play) {
		((void (*)(id, SEL, id, double, double *, BOOL))vib_original_play)(
		    self, cmd, feedback, minInterval, since, regularPace);
	}
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
		uint64_t prev = __atomic_load_n(&vib_last_ns, __ATOMIC_RELAXED);
		if (now_ns - prev >= 25000000ull &&
		    __atomic_compare_exchange_n(&vib_last_ns, &prev, now_ns, false,
			__ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
			Class selCls = objc_lookUpClass("UISelectionFeedbackGenerator");
			Class notCls = objc_lookUpClass("UINotificationFeedbackGenerator");
			int mode = 2;
			if (selCls && ((BOOL (*)(id, SEL, Class))objc_msgSend)(self, sel_registerName("isKindOfClass:"), selCls)) {
				mode = 1;
			} else if (notCls && ((BOOL (*)(id, SEL, Class))objc_msgSend)(self, sel_registerName("isKindOfClass:"), notCls)) {
				mode = 3;
			}
			(void)sysctlbyname("kern.rodin_vib", NULL, NULL, &mode, sizeof(mode));
		}
	}
}

static void
vib_hook(void)
{
	static bool done;
	if (vib_hooks < 0 || done) {
		return;
	}
	Class cls = objc_lookUpClass("UIFeedbackGenerator");
	if (!cls) {
		return;
	}
	done = true;
	SEL mark = sel_registerName("rodinVibHooked");
	if (class_getInstanceMethod(cls, mark) != NULL) {
		return;
	}
	SEL sel = sel_registerName("_playFeedback:withMinimumIntervalPassed:since:prefersRegularPace:");
	Method m = class_getInstanceMethod(cls, sel);
	if (m && class_addMethod(cls, mark, (IMP)vib_marker, "v@:")) {
		vib_original_play = method_setImplementation(m, (IMP)vib_play_feedback);
		vib_hooks = 1;
		fputs("RODIN VIB: UIFeedbackGenerator drives kern.rodin_vib\n", stderr);
	}
}

static bool sb_want_ci_cpu;

static void
image_loaded(const struct mach_header *header)
{
	(void)header;
	if (sb_want_ci_cpu) {
		ci_on_cpu();
	}
	torch_hook();
	vib_hook();
}

static double
now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static bool
wait_for_gpu(int seconds)
{
	double t0 = now();
	for (;;) {
		io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RodinMaliGPU"));
		if (s) {
			IOObjectRelease(s);
			fprintf(stderr, "RODIN CA: RodinMaliGPU after %.1f s\n", now() - t0);
			return true;
		}
		if (now() - t0 >= seconds) {
			fprintf(stderr, "RODIN CA: no RodinMaliGPU in %d s: CoreAnimation stays on the CPU\n", seconds);
			return false;
		}
		usleep(250000);
	}
}

/*
 * Boot-arg rodinmetal=2 (1: the kernel's IOAcceleratorES only): hakios-klimt's Metal tests, one process each, 20 s after CoreAnimation's renderer is up:
 * libhakios-air on panfrost directly (compute, then a triangle), then the compute kernel through Metal.framework (its
 * device is shown to it by metal_procs=mtest). Their lines ("mali-metal: ok=...") go to backboardd's
 * stderr, the console log.
 */
extern char **environ;

static void
run_test(char *const argv[])
{
	pid_t pid = 0;
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	/* their lines straight to the console, which the kernel's log keeps (backboardd's own stderr did not reach it) */
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/console", O_WRONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	int e = posix_spawn(&pid, argv[0], &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	if (e) {
		fprintf(stderr, "RODIN METAL: %s did not start: %s\n", argv[0], strerror(e));
		return;
	}
	int status = 0;
	for (int i = 0; i < 600 && waitpid(pid, &status, WNOHANG) == 0; i++) {
		usleep(100000);
	}
	if (waitpid(pid, &status, WNOHANG) == 0) {
		kill(pid, SIGKILL);
		waitpid(pid, &status, 0);
		fprintf(stderr, "RODIN METAL: %s killed after 60 s\n", argv[0]);
		return;
	}
	fprintf(stderr, "RODIN METAL: %s ended: %s %d\n", argv[0], WIFEXITED(status) ? "exit" : "signal",
	    WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
}

static void *
metal_tests(void *arg)
{
	(void)arg;
	sleep(20);
	char *compute[] = { "/sweet/lib/metal_compute_test", "/sweet/lib/metal/buffer_compare.bc", NULL };
	char *render[] = { "/sweet/lib/metal_render_test", "/sweet/lib/metal/rast_tri.bc", "/sweet/lib/metal/rast_frag.bc", NULL };
	char *framework[] = { "/sweet/lib/mtest", "/sweet/lib/metal/buffer_compare.metallib", NULL };
	run_test(compute);
	run_test(render);
	run_test(framework);
	return NULL;
}

__attribute__((constructor)) static void
load_rodin_renderer(void)
{
	const char *name = getprogname();
	char value[64];
	read_bootargs();
	bool requested = strstr(bootargs, "sweetcagpu=1") != NULL;
	if (name && strcmp(name, "SpringBoard") == 0) {
		if (requested) {
			/* Keep SpringBoard CoreImage on CPU by default unless sweetcigpu=1 is explicitly set. */
			bool force_gpu = bootarg("sweetcigpu", value, sizeof(value)) && strcmp(value, "1") == 0;
			bool force_cpu = bootarg("sweetcicpu", value, sizeof(value)) && strcmp(value, "1") == 0;
			bool metal_on = bootarg("rodinmetal", value, sizeof(value)) &&
			    (strcmp(value, "3") == 0 || strcmp(value, "4") == 0);
			bool sb_has_metal = metal_on && (!strstr(bootargs, "metal_procs=") || strstr(bootargs, "SpringBoard") != NULL);
			sb_want_ci_cpu = force_cpu || !force_gpu || !sb_has_metal;
			if (sb_want_ci_cpu) {
				ci_on_cpu();
			} else {
				fputs("RODIN CA: SpringBoard CoreImage using Metal (sweetcicpu=1 for CPU)\n", stderr);
			}
			int value = 0;
			size_t size = sizeof(value);
			if (sysctlbyname("kern.rodin_torch", &value, &size, NULL, 0) == 0) {
				torch_hooks = 0;
				torch_hook();
			}
			size = sizeof(value);
			if (sysctlbyname("kern.rodin_vib", &value, &size, NULL, 0) == 0) {
				vib_hooks = 0;
				vib_hook();
			}
			/*
			 * Do NOT call objc_addLoadImageFunc() when libSweetRendererLoader is the only
			 * DYLD_INSERT_LIBRARIES entry: dyld runs our constructor before CoreImage /
			 * AVFlashlight are initialized, and objc_addLoadImageFunc() triggers an uncached
			 * _look_up_class -> realizeClass -> dyld lock recursion (__os_unfair_lock_recursive_abort).
			 * All three target classes live in the dyld shared cache and are already registered
			 * in the Objective-C runtime class map when our constructor runs!
			 */
			const char *ins = getenv("DYLD_INSERT_LIBRARIES");
			if (ins && strchr(ins, ':') != NULL) {
				objc_addLoadImageFunc(image_loaded);
			}
		}
		return;
	}
	if (!name || strcmp(name, "backboardd") != 0 || !requested) {
		return;
	}
	if (!supported_shared_cache()) {
		fputs("RODIN CA: unsupported shared cache\n", stderr);
		return;
	}
	bootarg_env();
	if (bootarg("rodingltest", value, sizeof(value)) && strcmp(value, "1") == 0) {
		void *test = dlopen("/sweet/lib/libRodinGLTest.dylib", RTLD_NOW | RTLD_LOCAL);
		fprintf(stderr, "RODIN CA: GL test %s%s\n", test ? "loaded" : "load failed: ", test ? "" : dlerror());
		return;
	}
	int seconds = 90;
	if (bootarg("rodincawait", value, sizeof(value))) {
		seconds = atoi(value);
	}
	if (!wait_for_gpu(seconds)) {
		return;
	}
	/* rodinmetal=3 or 4: CoreAnimation on Metal alone, no OpenGL ES library beside it (4 skips boot tests) */
	if (bootarg("rodinmetal", value, sizeof(value)) &&
	    (strcmp(value, "3") == 0 || strcmp(value, "4") == 0)) {
		if (strcmp(value, "3") == 0) {
			pthread_t thread;
			if (pthread_create(&thread, NULL, metal_tests, NULL) == 0) {
				pthread_detach(thread);
			}
			fputs("RODIN METAL: rodinmetal=3: no EAGL, CoreAnimation on Metal; tests in 20 s\n", stderr);
		} else {
			fputs("RODIN METAL: rodinmetal=4: no EAGL, CoreAnimation on Metal\n", stderr);
		}
		return;
	}
	void *library = dlopen("/sweet/lib/libSweetEAGL.dylib", RTLD_NOW | RTLD_LOCAL);
	if (!library) {
		fprintf(stderr, "RODIN CA: EAGL load failed: %s\n", dlerror());
		return;
	}
	fputs("RODIN CA: EAGL library loaded (Mesa behind CoreAnimation's OpenGL ES renderer)\n", stderr);
	if (bootarg("rodinmetal", value, sizeof(value)) && strcmp(value, "2") == 0) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, metal_tests, NULL) == 0) {
			pthread_detach(thread);
			fputs("RODIN METAL: tests in 20 s (rodinmetal=2)\n", stderr);
		}
	}
}
