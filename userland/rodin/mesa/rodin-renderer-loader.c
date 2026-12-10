/*
 * The renderer loader of the rodin GPU root, /sweet/lib/libSweetRendererLoader.dylib on the renderer RAM disk:
 * loaded into backboardd by the root's wrapper (sweetcagpu=1) and into SpringBoard by the kernel (0200).
 * Made from sweet's userland/gpu/sweet-renderer-loader.c.
 *
 *   SpringBoard: CoreImage contexts on the CPU renderer (as sweet: there is no OpenGL ES of Apple's behind them).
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

static void
ci_image_loaded(const struct mach_header *header)
{
	(void)header;
	ci_on_cpu();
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
			ci_on_cpu();
			objc_addLoadImageFunc(ci_image_loaded);   /* (also called for images already loaded) */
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
	/* rodinmetal=3: CoreAnimation on Metal alone, no OpenGL ES library beside it in this process (the tests still run) */
	if (bootarg("rodinmetal", value, sizeof(value)) && strcmp(value, "3") == 0) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, metal_tests, NULL) == 0) {
			pthread_detach(thread);
		}
		fputs("RODIN METAL: rodinmetal=3: no EAGL, CoreAnimation on Metal; tests in 20 s\n", stderr);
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
