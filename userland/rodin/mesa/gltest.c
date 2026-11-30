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
#define GL_GLEXT_PROTOTYPES 1
#include <GL/osmesa.h>
#include <GL/gl.h>
#include <IOKit/IOKitLib.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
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

/*
 * CoreAnimation's way of drawing, from EAGL's trace (xnu53): an OpenGL ES 3 context, client-side arrays of
 * 48-byte vertices (position 4 floats at +0, two texture places of 2 floats at +16 and +24, colour 4 half
 * floats normalized at +32), a mat4 uniform from pixels to clip space, glDrawElements with 16-bit indices
 * from client memory. Four quads, one colour each (red, green, blue, white), in the four corners of a
 * 256x256 buffer; each case draws over a clear to black and reads the middle of every quad back.
 */
#define OSMESA_ES_PROFILE_ 0x38
struct ca_vertex {
	float pos[4], tex0[2], tex1[2];
	uint16_t color[4];
	uint8_t pad[8];
};

static GLuint
ca_shader(GLenum type, const char *text)
{
	GLuint s = glCreateShader(type);
	GLint ok = 0;
	glShaderSource(s, 1, &text, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[256] = "";
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		say("RODIN GLTEST CA: shader failed: %s", log);
	}
	return s;
}

static void
ca_report(const char *name, const unsigned char *rp, int w, const char *expect)
{
	const int cx[4] = { 64, 192, 64, 192 }, cy[4] = { 64, 64, 192, 192 };
	char line[400];
	int n = snprintf(line, sizeof(line), "RODIN GLTEST CA: %-34s", name);
	for (int q = 0; q < 4; q++) {
		const unsigned char *p = rp + (cy[q] * w + cx[q]) * 4;
		n += snprintf(line + n, sizeof(line) - n, " q%d %3d %3d %3d %3d |", q, p[0], p[1], p[2], p[3]);
	}
	say("%s want %s, glGetError 0x%x", line, expect, glGetError());
}

static void
ca_test(void)
{
	const int w = 256, h = 256;
	unsigned char *buf = calloc(w * h, 4), *rp = calloc(w * h, 4);
	const int attributes[] = { OSMESA_FORMAT, OSMESA_RGBA, OSMESA_DEPTH_BITS, 24, OSMESA_STENCIL_BITS, 8,
		OSMESA_PROFILE, OSMESA_ES_PROFILE_, OSMESA_CONTEXT_MAJOR_VERSION, 3, OSMESA_CONTEXT_MINOR_VERSION, 0, 0 };
	OSMesaContext ctx = OSMesaCreateContextAttribs(attributes, NULL);
	if (!ctx || !OSMesaMakeCurrent(ctx, buf, GL_UNSIGNED_BYTE, w, h)) {
		say("RODIN GLTEST CA: no OpenGL ES 3 context");
		return;
	}
	say("RODIN GLTEST CA: %s, %s", (const char *)glGetString(GL_VERSION), (const char *)glGetString(GL_RENDERER));
	GLuint prog = glCreateProgram();
	glAttachShader(prog, ca_shader(GL_VERTEX_SHADER,
	    "#version 300 es\nuniform mat4 m;\nin vec4 pos;\nin vec4 color;\nin vec2 tex0;\nin vec2 tex1;\nout vec4 c;\n"
	    "void main() { gl_Position = m * pos; c = color + vec4(tex0 * 0.0, tex1 * 0.0); }\n"));
	glAttachShader(prog, ca_shader(GL_FRAGMENT_SHADER,
	    "#version 300 es\nprecision mediump float;\nin vec4 c;\nout vec4 f;\nvoid main() { f = c; }\n"));
	glBindAttribLocation(prog, 0, "pos");
	glBindAttribLocation(prog, 1, "color");
	glBindAttribLocation(prog, 2, "tex0");
	glBindAttribLocation(prog, 3, "tex1");
	glLinkProgram(prog);
	GLint linked = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	say("RODIN GLTEST CA: program linked %d", linked);
	glUseProgram(prog);
	/* pixels to clip space, column-major, as CoreAnimation's matrix */
	const float m[16] = { 2.0f / w, 0, 0, 0, 0, 2.0f / h, 0, 0, 0, 0, 0, 0, -1, -1, 0, 1 };
	glUniformMatrix4fv(glGetUniformLocation(prog, "m"), 1, GL_FALSE, m);
	glViewport(0, 0, w, h);

	static struct ca_vertex v[16];
	const uint16_t one = 0x3c00;
	const uint16_t colors[4][4] = { { one, 0, 0, one }, { 0, one, 0, one }, { 0, 0, one, one }, { one, one, one, one } };
	for (int q = 0; q < 4; q++) {
		float x0 = (q & 1) ? 136 : 8, y0 = (q & 2) ? 136 : 8, x1 = x0 + 112, y1 = y0 + 112;
		const float corners[4][2] = { { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } };
		for (int k = 0; k < 4; k++) {
			struct ca_vertex *p = &v[q * 4 + k];
			p->pos[0] = corners[k][0];
			p->pos[1] = corners[k][1];
			p->pos[2] = 0;
			p->pos[3] = 1;
			memcpy(p->color, colors[q], sizeof(p->color));
		}
	}
	static uint16_t idx[24];
	for (int q = 0; q < 4; q++) {
		const uint16_t b = (uint16_t)(q * 4);
		const uint16_t six[6] = { b, (uint16_t)(b + 1), (uint16_t)(b + 2), (uint16_t)(b + 2), (uint16_t)(b + 3), b };
		memcpy(idx + q * 6, six, sizeof(six));
	}
	GLuint vbo = 0, ibo = 0;
	glGenBuffers(1, &vbo);
	glGenBuffers(1, &ibo);

	for (int c = 0; c < 8; c++) {
		bool use_vbo = c == 4 || c == 5, use_ibo = c == 5;
		const char *name = "", *expect = "";
		const void *base = v;
		glBindBuffer(GL_ARRAY_BUFFER, 0);
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
		if (use_vbo) {
			glBindBuffer(GL_ARRAY_BUFFER, vbo);
			glBufferData(GL_ARRAY_BUFFER, sizeof(v), v, GL_STREAM_DRAW);
			base = NULL;
		}
		if (use_ibo) {
			glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(idx), idx, GL_STREAM_DRAW);
		}
		const char *b = (const char *)base;
		glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 48, b + 0);
		glVertexAttribPointer(1, 4, GL_HALF_FLOAT, GL_TRUE, 48, b + 32);
		glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, 48, b + 16);
		glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, 48, b + 24);
		for (int a = 0; a < 4; a++) {
			glEnableVertexAttribArray(a);
		}
		glClearColor(0, 0, 0, 1);
		glClear(GL_COLOR_BUFFER_BIT);
		const void *ip = use_ibo ? NULL : (const void *)idx;
		switch (c) {
		case 0:
			name = "client, indices 0-3 (quad 0)";
			expect = "q0 red";
			glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, ip);
			break;
		case 1:
			name = "client, indices 4-7 (quad 1)";
			expect = "q1 green";
			glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const uint16_t *)ip + 6);
			break;
		case 2:
			name = "client, indices 12-15 (quad 3)";
			expect = "q3 white";
			glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const uint16_t *)ip + 18);
			break;
		case 3:
			name = "client, all 4 quads in one draw";
			expect = "red green blue white";
			glDrawElements(GL_TRIANGLES, 24, GL_UNSIGNED_SHORT, ip);
			break;
		case 4:
			name = "VBO + client indices 4-7";
			expect = "q1 green";
			glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const uint16_t *)idx + 6);
			break;
		case 5:
			name = "VBO + IBO, indices 4-7";
			expect = "q1 green";
			glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const void *)(6 * sizeof(uint16_t)));
			break;
		case 6:
			name = "client, glDrawArrays fan first 4";
			expect = "q1 green";
			glDrawArrays(GL_TRIANGLE_FAN, 4, 4);
			break;
		case 7:
			name = "client, 4 draws (one per quad)";
			expect = "red green blue white";
			for (int q = 0; q < 4; q++) {
				glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, (const uint16_t *)idx + 6 * q);
			}
			break;
		}
		glFinish();
		memset(rp, 0, w * h * 4);
		glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rp);
		ca_report(name, rp, w, expect);
	}
	OSMesaDestroyContext(ctx);
	free(buf);
	free(rp);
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
	ca_test();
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
