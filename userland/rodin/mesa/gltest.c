/*
 * OpenGL on the Mali through Mesa's panfrost (OSMesa, RodinMaliGPU): a context, a clear, a triangle, the
 * pixels read back. Built as /sweet/lib/libRodinGLTest.dylib next to libOSMesa.8.dylib on a renderer RAM
 * disk (tools/build-rodin-mesa.sh); the renderer loader (rodin-renderer-loader.c, which the GPU root's
 * backboardd wrapper injects with sweetcagpu=1) loads it instead of EAGL when booted with rodingltest=1.
 * It waits for RodinMaliGPU on a thread of its own and writes to stderr (backboardd's goes to the console).
 * Boot-args read from kern.bootargs, so an experiment needs only a new image, not a Mesa build:
 *   gltestenv=NAME:VALUE/NAME:VALUE  environment for Mesa, set before the context ('+' in a value is ','),
 *                                    e.g. gltestenv=PAN_MESA_DEBUG:linear+sync/PANDECODE_DUMP_FILE:stderr
 *   gltestframes=N                   frames (default 3); frame 0 is a clear only, the others clear + triangle
 */
#include <GL/osmesa.h>
#include <GL/gl.h>
#include <IOKit/IOKitLib.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line) - 2, fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	(void)write(2, line, n);
}

static double
now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* gltestenv= and gltestframes= from the boot-args */
static void
bootargs(int *frames)
{
	char ba[1024] = { 0 };
	size_t len = sizeof(ba) - 1;
	if (sysctlbyname("kern.bootargs", ba, &len, NULL, 0) != 0) {
		say("RODIN GLTEST: kern.bootargs not readable");
		return;
	}
	char *save = NULL;
	for (char *tok = strtok_r(ba, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
		if (!strncmp(tok, "gltestframes=", 13)) {
			*frames = atoi(tok + 13);
			continue;
		}
		if (strncmp(tok, "gltestenv=", 10)) {
			continue;
		}
		char *save2 = NULL;
		for (char *v = strtok_r(tok + 10, "/", &save2); v; v = strtok_r(NULL, "/", &save2)) {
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
			say("RODIN GLTEST: env %s=%s", v, colon + 1);
		}
	}
}

/* bytes of a w x h RGBA image that are not 0 */
static int
nonzero(const unsigned char *p, int w, int h)
{
	int n = 0;
	for (int i = 0; i < w * h * 4; i++) {
		n += p[i] != 0;
	}
	return n;
}

static void *
gltest(void *arg)
{
	(void)arg;
	int waited = 0;
	for (; waited < 180; waited++) {
		io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RodinMaliGPU"));
		if (s) {
			IOObjectRelease(s);
			break;
		}
		sleep(1);
	}
	say("RODIN GLTEST: RodinMaliGPU after %d s", waited);
	int frames = 3;
	bootargs(&frames);
	const int w = 256, h = 256;
	unsigned char *buf = calloc(w * h, 4), *rp = calloc(w * h, 4);
	double t0 = now();
	OSMesaContext ctx = OSMesaCreateContextExt(OSMESA_RGBA, 24, 0, 0, NULL);
	if (!ctx || !OSMesaMakeCurrent(ctx, buf, GL_UNSIGNED_BYTE, w, h)) {
		say("RODIN GLTEST: no OSMesa context");
		return NULL;
	}
	say("RODIN GLTEST: context in %.0f ms: GL_RENDERER %s, GL_VERSION %s", (now() - t0) * 1000,
	    (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
	for (int frame = 0; frame < frames; frame++) {
		t0 = now();
		glViewport(0, 0, w, h);
		glClearColor(frame == 1 ? 0.0f : 1.0f, 0.5f, frame == 1 ? 1.0f : 0.0f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		if (frame) {
			glColor3f(0.0f, 0.0f, 1.0f);
			glBegin(GL_TRIANGLES);
			glVertex2f(-1, -1);
			glVertex2f(1, -1);
			glVertex2f(-1, 1);
			glEnd();
		}
		say("RODIN GLTEST: frame %d (%s): drawn in %.1f ms, glFinish", frame, frame ? "clear + triangle" : "clear only",
		    (now() - t0) * 1000);
		glFinish();
		unsigned char *c = buf + ((h - 2) * w + (w - 2)) * 4, *t = buf + (2 * w + 2) * 4;
		say("RODIN GLTEST: frame %d in %.1f ms: corner %d %d %d %d, triangle %d %d %d %d, glGetError 0x%x; "
		    "OSMesa buffer: %d of %d bytes not 0", frame, (now() - t0) * 1000, c[0], c[1], c[2], c[3], t[0], t[1], t[2],
		    t[3], glGetError(), nonzero(buf, w, h), w * h * 4);
		memset(rp, 0, w * h * 4);
		glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rp);
		c = rp + ((h - 2) * w + (w - 2)) * 4;
		t = rp + (2 * w + 2) * 4;
		say("RODIN GLTEST: frame %d glReadPixels: corner %d %d %d %d, triangle %d %d %d %d, %d bytes not 0, "
		    "glGetError 0x%x", frame, c[0], c[1], c[2], c[3], t[0], t[1], t[2], t[3], nonzero(rp, w, h), glGetError());
	}
	OSMesaDestroyContext(ctx);
	say("RODIN GLTEST: end");
	return NULL;
}

__attribute__((constructor)) static void
rodin_gltest(void)
{
	if (strcmp(getprogname(), "backboardd") != 0) {
		return;
	}
	say("RODIN GLTEST: in backboardd (pid %d, uid %d): waiting for the GPU on a thread", getpid(), getuid());
	pthread_t t;
	if (pthread_create(&t, NULL, gltest, NULL) == 0) {
		pthread_detach(t);
	}
}
