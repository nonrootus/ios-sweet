/*
 * rodin_cam_ios.c: In-process iOS 16 camera stack (AVFoundation / AVFCapture / UIImagePickerController)
 * over /dev/hakios-cam for Poco X7 Pro (rodin, iOS 16.7.16 / 20H392).
 *
 * Built into /sweet/lib/libSweetRendererLoader.dylib WITHOUT linking UIKit, AVFoundation, CoreMedia,
 * CoreVideo, CoreGraphics, or ImageIO so system daemons (backboardd, mediaserverd, SpringBoard) never
 * pull UI or media frameworks into memory. Activated strictly inside GUI app processes, neutralizing
 * RodinNoCam.dylib and bypassing dead mediaserverd FigCapture XPC (fixing -[AVCaptureSession _buildAndRunGraph:]
 * crashes in Nagram/Telegram while serving live 30 fps IOSurface preview, CMSampleBuffer video frames,
 * JPEG/CGImage still photos, and UIImagePickerController camera capture).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

/* ---- /dev/hakios-cam shared memory ABI (exact match with bsd/dev/rodin_cam.h) ---- */

#define RODIN_CAM_DEV_PATH              "/dev/hakios-cam"
#define RODIN_CAM_MAGIC                 0x4d414352u     /* 'RCAM' LE */
#define RODIN_CAM_VERSION               1u

#define RODIN_CAM_WIDTH                 640u
#define RODIN_CAM_HEIGHT                480u
#define RODIN_CAM_BPP                   4u              /* BGRA8888 */
#define RODIN_CAM_STRIDE                2560u           /* 640 * 4 */
#define RODIN_CAM_FRAME_BYTES           1228800u        /* 2560 * 480 */
#define RODIN_CAM_SLOTS                 2u

#define RODIN_CAM_HDR_BYTES             4096u
#define RODIN_CAM_SLOT0_OFFSET          4096u
#define RODIN_CAM_SLOT1_OFFSET          (RODIN_CAM_SLOT0_OFFSET + RODIN_CAM_FRAME_BYTES)
#define RODIN_CAM_SHM_BYTES             (RODIN_CAM_HDR_BYTES + (RODIN_CAM_SLOTS * RODIN_CAM_FRAME_BYTES))

struct rodin_cam_hdr {
	uint32_t        magic;                  /* RODIN_CAM_MAGIC ('RCAM' = 0x4d414352u) */
	uint32_t        version;                /* RODIN_CAM_VERSION (1) */
	uint32_t        width;                  /* 640 */
	uint32_t        height;                 /* 480 */
	uint32_t        stride;                 /* 2560 */
	uint32_t        frame_bytes;            /* 1228800 */
	volatile uint32_t active_slot;          /* 0 or 1 (release-ordered) */
	uint32_t        source_mode;            /* enum rodin_cam_source_mode */
	volatile uint64_t seq;                  /* monotonic frame counter (release-ordered) */
	uint64_t        timestamp_ns;           /* monotonic Mach time in nanoseconds */
	uint32_t        sensor_id;              /* active sensor ID (0x8202 / 0xd154 / 0) */
	uint32_t        fps_x10;                /* measured FPS * 10 (e.g. 300 = 30.0 fps) */
	uint64_t        frames_ok;              /* total frames produced into slots[] */
	uint64_t        dma_irqs;               /* total ISP8 CAMSV1 DMA frame completions */
	uint32_t        slot_offsets[RODIN_CAM_SLOTS]; /* byte offsets from shm base: {4096, 1232896} */
	uint32_t        imx882_id;
	uint32_t        sc820cs_id;
	uint32_t        wl2866d_ok;
	uint32_t        camsv_status;
	uint32_t        outmux_status;
	uint32_t        csi_status;
	uint32_t        imx_frm_cnt;
	uint32_t        ae_shutter;
	uint32_t        ae_gain;
	uint32_t        awb_rgain_q8;
	uint32_t        awb_bgain_q8;
	uint32_t        avg_luma;
};

struct rodin_cam_map_info {
	uint64_t        addr;                   /* mapped userland virtual address (RO) */
	uint64_t        size;                   /* mapped byte length (>= RODIN_CAM_SHM_BYTES) */
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct rodin_cam_hdr) == 128u, "rodin_cam_hdr must be 128 bytes");
#endif

#define RODIN_CAM_IOC_GSTATUS           _IOR('C', 1, struct rodin_cam_hdr)
#define RODIN_CAM_IOC_SMODE             _IOW('C', 2, uint32_t)
#define RODIN_CAM_IOC_SSTREAM           _IOW('C', 3, uint32_t)
#define RODIN_CAM_IOC_WAIT_FRAME        _IOWR('C', 4, uint64_t)
#define RODIN_CAM_IOC_MAP               _IOR('C', 5, struct rodin_cam_map_info)

/* ---- Dynamically-resolved CoreVideo / CoreMedia / CoreGraphics / ImageIO ABI types ---- */

typedef struct __CVBuffer *RodinCVBufferRef;
typedef RodinCVBufferRef RodinCVImageBufferRef;
typedef RodinCVImageBufferRef RodinCVPixelBufferRef;
typedef const void *RodinCMFormatDescriptionRef;
typedef const void *RodinCMSampleBufferRef;
typedef struct CGColorSpace *RodinCGColorSpaceRef;
typedef struct CGContext *RodinCGContextRef;
typedef struct CGImage *RodinCGImageRef;
typedef struct CGImageDestination *RodinCGImageDestinationRef;

enum {
	kRodinPixelFormat32BGRA = 0x42475241u, /* 'BGRA' */
	kRodinPixelFormat420f   = 0x34323066u, /* '420f' full-range NV12 */
	kRodinPixelFormat420v   = 0x34323076u, /* '420v' video-range NV12 */
	kRodinCGBitmapBGRAOpaque = (2u << 12) | 6u, /* kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst */
};

typedef struct {
	int64_t value;
	int32_t timescale;
	uint32_t flags;
	int64_t epoch;
} rodin_cmtime;

typedef struct {
	rodin_cmtime start;
	rodin_cmtime duration;
} rodin_cmtimerange;

typedef struct {
	rodin_cmtime duration;
	rodin_cmtime presentationTimeStamp;
	rodin_cmtime decodeTimeStamp;
} rodin_sample_timing;

typedef struct {
	int32_t width;
	int32_t height;
} rodin_vdim;

typedef struct {
	double x;
	double y;
} rodin_pt;

typedef struct {
	double width;
	double height;
} rodin_sz;

typedef struct {
	rodin_pt origin;
	rodin_sz size;
} rodin_rect;

typedef struct {
	double a, b, c, d, tx, ty;
} rodin_xform;

/* Clang / Apple Block ABI layout + libSystem Block runtime */
extern void *_Block_copy(const void *aBlock);
extern void _Block_release(const void *aBlock);

struct rodin_objc_block {
	void *isa;
	int flags;
	int reserved;
	void (*invoke)(void *, ...);
	void *descriptor;
};

/* Resolved framework function pointers */
static struct {
	pthread_once_t once;
	int32_t (*CVPixelBufferCreateWithIOSurface)(CFAllocatorRef, IOSurfaceRef, CFDictionaryRef, RodinCVPixelBufferRef *);
	int32_t (*CVPixelBufferCreate)(CFAllocatorRef, size_t, size_t, uint32_t, CFDictionaryRef, RodinCVPixelBufferRef *);
	IOSurfaceRef (*CVPixelBufferGetIOSurface)(RodinCVPixelBufferRef);
	int32_t (*CVPixelBufferLockBaseAddress)(RodinCVPixelBufferRef, uint64_t);
	int32_t (*CVPixelBufferUnlockBaseAddress)(RodinCVPixelBufferRef, uint64_t);
	void *(*CVPixelBufferGetBaseAddress)(RodinCVPixelBufferRef);
	size_t (*CVPixelBufferGetBytesPerRow)(RodinCVPixelBufferRef);
	size_t (*CVPixelBufferGetWidth)(RodinCVPixelBufferRef);
	size_t (*CVPixelBufferGetHeight)(RodinCVPixelBufferRef);
	void *(*CVPixelBufferGetBaseAddressOfPlane)(RodinCVPixelBufferRef, size_t);
	size_t (*CVPixelBufferGetBytesPerRowOfPlane)(RodinCVPixelBufferRef, size_t);

	int32_t (*CMVideoFormatDescriptionCreate)(CFAllocatorRef, uint32_t, int32_t, int32_t, CFDictionaryRef, RodinCMFormatDescriptionRef *);
	int32_t (*CMVideoFormatDescriptionCreateForImageBuffer)(CFAllocatorRef, RodinCVImageBufferRef, RodinCMFormatDescriptionRef *);
	int32_t (*CMSampleBufferCreateReadyWithImageBuffer)(CFAllocatorRef, RodinCVImageBufferRef, RodinCMFormatDescriptionRef, const rodin_sample_timing *, RodinCMSampleBufferRef *);
	RodinCVImageBufferRef (*CMSampleBufferGetImageBuffer)(RodinCMSampleBufferRef);

	RodinCGColorSpaceRef (*CGColorSpaceCreateDeviceRGB)(void);
	void (*CGColorSpaceRelease)(RodinCGColorSpaceRef);
	RodinCGContextRef (*CGBitmapContextCreate)(void *, size_t, size_t, size_t, size_t, RodinCGColorSpaceRef, uint32_t);
	RodinCGImageRef (*CGBitmapContextCreateImage)(RodinCGContextRef);
	void (*CGContextRelease)(RodinCGContextRef);
	RodinCGImageRef (*CGImageRetain)(RodinCGImageRef);
	void (*CGImageRelease)(RodinCGImageRef);

	RodinCGImageDestinationRef (*CGImageDestinationCreateWithData)(CFMutableDataRef, CFStringRef, size_t, CFDictionaryRef);
	void (*CGImageDestinationAddImage)(RodinCGImageDestinationRef, RodinCGImageRef, CFDictionaryRef);
	bool (*CGImageDestinationFinalize)(RodinCGImageDestinationRef);
} g_api = { .once = PTHREAD_ONCE_INIT };

static void
rodin_cam_log(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(buf) - 2) {
		n = (int)sizeof(buf) - 2;
	}
	buf[n++] = '\n';
	(void)write(STDERR_FILENO, buf, (size_t)n);
}

static void
rodin_resolve_media_apis_once(void)
{
	(void)dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY | RTLD_LOCAL);
	(void)dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY | RTLD_LOCAL);
	(void)dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY | RTLD_LOCAL);
	(void)dlopen("/System/Library/Frameworks/ImageIO.framework/ImageIO", RTLD_LAZY | RTLD_LOCAL);
	(void)dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_LAZY | RTLD_LOCAL);

#define RESOLVE_SYM(field) g_api.field = (__typeof__(g_api.field))dlsym(RTLD_DEFAULT, #field)
	RESOLVE_SYM(CVPixelBufferCreateWithIOSurface);
	RESOLVE_SYM(CVPixelBufferCreate);
	RESOLVE_SYM(CVPixelBufferGetIOSurface);
	RESOLVE_SYM(CVPixelBufferLockBaseAddress);
	RESOLVE_SYM(CVPixelBufferUnlockBaseAddress);
	RESOLVE_SYM(CVPixelBufferGetBaseAddress);
	RESOLVE_SYM(CVPixelBufferGetBytesPerRow);
	RESOLVE_SYM(CVPixelBufferGetWidth);
	RESOLVE_SYM(CVPixelBufferGetHeight);
	RESOLVE_SYM(CVPixelBufferGetBaseAddressOfPlane);
	RESOLVE_SYM(CVPixelBufferGetBytesPerRowOfPlane);

	RESOLVE_SYM(CMVideoFormatDescriptionCreate);
	RESOLVE_SYM(CMVideoFormatDescriptionCreateForImageBuffer);
	RESOLVE_SYM(CMSampleBufferCreateReadyWithImageBuffer);
	RESOLVE_SYM(CMSampleBufferGetImageBuffer);

	RESOLVE_SYM(CGColorSpaceCreateDeviceRGB);
	RESOLVE_SYM(CGColorSpaceRelease);
	RESOLVE_SYM(CGBitmapContextCreate);
	RESOLVE_SYM(CGBitmapContextCreateImage);
	RESOLVE_SYM(CGContextRelease);
	RESOLVE_SYM(CGImageRetain);
	RESOLVE_SYM(CGImageRelease);

	RESOLVE_SYM(CGImageDestinationCreateWithData);
	RESOLVE_SYM(CGImageDestinationAddImage);
	RESOLVE_SYM(CGImageDestinationFinalize);
#undef RESOLVE_SYM
}

static inline void
rodin_ensure_apis(void)
{
	pthread_once(&g_api.once, rodin_resolve_media_apis_once);
}

/* ---- Boot-arg & Daemon Fast-Exit Helpers ---- */

static int g_forced_rot = -1; /* -1 = auto (90 CW when landscape source in portrait), or 0/90/180/270 */

static bool
rodin_cam_bootargs_allow(void)
{
	char ba[1024];
	size_t sz = sizeof(ba) - 1;
	if (sysctlbyname("kern.bootargs", ba, &sz, NULL, 0) != 0 || sz >= sizeof(ba)) {
		return true;
	}
	ba[sz] = '\0';
	const char *p = strstr(ba, "rodincam=");
	if (p && (p == ba || p[-1] == ' ') && p[9] == '0') {
		return false;
	}
	const char *r = strstr(ba, "rodincam_rot=");
	if (r && (r == ba || r[-1] == ' ')) {
		int v = atoi(r + 13);
		if (v == 0 || v == 90 || v == 180 || v == 270) {
			g_forced_rot = v;
		}
	}
	const char *env_rot = getenv("RODIN_CAM_ROT");
	if (env_rot) {
		int v = atoi(env_rot);
		if (v == 0 || v == 90 || v == 180 || v == 270) {
			g_forced_rot = v;
		}
	}
	return true;
}

static bool
rodin_is_gui_app_process(void)
{
	const char *prog = getprogname();
	if (!prog || !prog[0]) {
		return false;
	}
	/* Hard denylist: system daemons, servers, and SpringBoard (which uses AVFlashlight only) */
	static const char *const daemons[] = {
		"launchd", "backboardd", "SpringBoard", "mediaserverd", "wifid",
		"locationd", "dasd", "bluetoothd", "CommCenter", "configd",
		"symptomsd", "logd", "notifyd", "powerd", "runningboardd",
		"assertiond", "securityd", "trustd", "tccd", "installd",
		"lsd", "cfprefsd", "distnoted", "fseventsd", "apsd",
		"nsurlsessiond", "audiomxd", "cameracaptured", "applecamerad",
		"ptpd", "MTLCompilerService", "imagent", "identityservicesd",
		"amfid", "watchdogd", "thermalmonitord", "ReportCrash",
		"UserEventAgent", "fairplayd.H2", "keybagd", "mobileactivationd"
	};
	for (size_t i = 0; i < sizeof(daemons) / sizeof(daemons[0]); i++) {
		if (strcmp(prog, daemons[i]) == 0) {
			return false;
		}
	}

	/* Explicit allowlist of named target apps + WebKit GPU/Media XPC camera helper */
	static const char *const named_apps[] = {
		"Camera", "MobileSlideShow", "Telegram", "Swiftgram",
		"Nagram", "MobileSafari", "Preferences", "com.apple.WebKit.GPU"
	};
	for (size_t i = 0; i < sizeof(named_apps) / sizeof(named_apps[0]); i++) {
		if (strcmp(prog, named_apps[i]) == 0) {
			return true;
		}
	}

	char exe_path[1024];
	uint32_t exe_len = sizeof(exe_path);
	if (_NSGetExecutablePath(exe_path, &exe_len) == 0) {
		exe_path[sizeof(exe_path) - 1] = '\0';
		/* Skip CoreServices system bundles unless matched above, allow all .app/ and .appex/ */
		if (strstr(exe_path, "/System/Library/CoreServices/") != NULL) {
			return false;
		}
		if (strstr(exe_path, ".app/") != NULL || strstr(exe_path, ".appex/") != NULL) {
			return true;
		}
	}
	return false;
}

/* ---- Typed Objective-C Runtime Helpers ---- */

static inline id
msg_id_0(id obj, const char *sel)
{
	return obj ? ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel)) : nil;
}

static inline id
msg_id_1(id obj, const char *sel, id a0)
{
	return obj ? ((id (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName(sel), a0) : nil;
}

static inline id
msg_id_2(id obj, const char *sel, id a0, id a1)
{
	return obj ? ((id (*)(id, SEL, id, id))objc_msgSend)(obj, sel_registerName(sel), a0, a1) : nil;
}

static inline void
msg_void_0(id obj, const char *sel)
{
	if (obj) {
		((void (*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel));
	}
}

static inline void
msg_void_1(id obj, const char *sel, id a0)
{
	if (obj) {
		((void (*)(id, SEL, id))objc_msgSend)(obj, sel_registerName(sel), a0);
	}
}

static inline void
msg_void_bool(id obj, const char *sel, BOOL v)
{
	if (obj) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(obj, sel_registerName(sel), v);
	}
}

static inline BOOL
msg_bool_0(id obj, const char *sel)
{
	return obj ? ((BOOL (*)(id, SEL))objc_msgSend)(obj, sel_registerName(sel)) : NO;
}

static inline BOOL
msg_responds(id obj, SEL s)
{
	return obj && s ? ((BOOL (*)(id, SEL, SEL))objc_msgSend)(obj, sel_registerName("respondsToSelector:"), s) : NO;
}

static inline const char *
nsstr_utf8(id nsstr)
{
	if (!nsstr) {
		return NULL;
	}
	return ((const char *(*)(id, SEL))objc_msgSend)(nsstr, sel_registerName("UTF8String"));
}

static inline bool
is_video_or_mux_type(id mediaType)
{
	if (!mediaType) {
		return true;
	}
	const char *s = nsstr_utf8(mediaType);
	if (!s) {
		return false;
	}
	return strcmp(s, "vide") == 0 || strcmp(s, "muxx") == 0;
}

static id
make_nsarray_1(id obj0)
{
	Class cls = objc_getClass("NSArray");
	if (!cls || !obj0) {
		return cls ? msg_id_0((id)cls, "array") : nil;
	}
	return ((id (*)(id, SEL, id))objc_msgSend)((id)cls, sel_registerName("arrayWithObject:"), obj0);
}

static id
make_nsarray_2(id obj0, id obj1)
{
	Class cls = objc_getClass("NSArray");
	if (!cls) {
		return nil;
	}
	if (!obj0) {
		return msg_id_0((id)cls, "array");
	}
	if (!obj1) {
		return make_nsarray_1(obj0);
	}
	id objs[2] = { obj0, obj1 };
	return ((id (*)(id, SEL, const id *, unsigned long))objc_msgSend)(
	    (id)cls, sel_registerName("arrayWithObjects:count:"), objs, 2ul);
}

static id
make_nsnumber_int(long v)
{
	Class cls = objc_getClass("NSNumber");
	return cls ? ((id (*)(id, SEL, long))objc_msgSend)((id)cls, sel_registerName("numberWithInteger:"), v) : nil;
}

static uint64_t
rodin_now_ns(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
		return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	}
	return 0;
}

/* ---- IOSurface + CVPixelBuffer + CGImage + JPEG + NV12 Helpers ---- */

struct rodin_frame_slot {
	IOSurfaceRef surface;
	RodinCVPixelBufferRef pixel_buffer;
	uint32_t width;
	uint32_t height;
	uint32_t bytes_per_row;
};

static void
rodin_free_frame_slot(struct rodin_frame_slot *slot)
{
	if (!slot) {
		return;
	}
	if (slot->pixel_buffer) {
		CFRelease((CFTypeRef)slot->pixel_buffer);
		slot->pixel_buffer = NULL;
	}
	if (slot->surface) {
		CFRelease(slot->surface);
		slot->surface = NULL;
	}
	slot->width = 0;
	slot->height = 0;
	slot->bytes_per_row = 0;
}

static bool
rodin_alloc_frame_slot(struct rodin_frame_slot *slot, uint32_t width, uint32_t height)
{
	rodin_ensure_apis();
	if (slot->surface && slot->pixel_buffer && slot->width == width && slot->height == height) {
		return true;
	}
	rodin_free_frame_slot(slot);

	uint32_t bpe = 4;
	uint32_t bpr = (width * bpe + 63u) & ~63u;
	uint32_t alloc_sz = (bpr * height + 16383u) & ~16383u;
	uint32_t pixfmt = kRodinPixelFormat32BGRA;

	CFNumberRef n_w = CFNumberCreate(NULL, kCFNumberSInt32Type, &width);
	CFNumberRef n_h = CFNumberCreate(NULL, kCFNumberSInt32Type, &height);
	CFNumberRef n_bpe = CFNumberCreate(NULL, kCFNumberSInt32Type, &bpe);
	CFNumberRef n_bpr = CFNumberCreate(NULL, kCFNumberSInt32Type, &bpr);
	CFNumberRef n_sz = CFNumberCreate(NULL, kCFNumberSInt32Type, &alloc_sz);
	CFNumberRef n_fmt = CFNumberCreate(NULL, kCFNumberSInt32Type, &pixfmt);

	const void *keys[6] = {
		kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
		kIOSurfaceBytesPerRow, kIOSurfaceAllocSize, kIOSurfacePixelFormat
	};
	const void *vals[6] = { n_w, n_h, n_bpe, n_bpr, n_sz, n_fmt };
	CFDictionaryRef props = CFDictionaryCreate(NULL, keys, vals, 6,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	if (n_w) CFRelease(n_w);
	if (n_h) CFRelease(n_h);
	if (n_bpe) CFRelease(n_bpe);
	if (n_bpr) CFRelease(n_bpr);
	if (n_sz) CFRelease(n_sz);
	if (n_fmt) CFRelease(n_fmt);
	if (!props) {
		return false;
	}

	IOSurfaceRef surf = IOSurfaceCreate(props);
	CFRelease(props);
	if (!surf) {
		return false;
	}

	RodinCVPixelBufferRef pb = NULL;
	if (g_api.CVPixelBufferCreateWithIOSurface) {
		(void)g_api.CVPixelBufferCreateWithIOSurface(kCFAllocatorDefault, surf, NULL, &pb);
	}
	if (!pb && g_api.CVPixelBufferCreate) {
		(void)g_api.CVPixelBufferCreate(kCFAllocatorDefault, width, height,
		    kRodinPixelFormat32BGRA, NULL, &pb);
	}
	if (!pb) {
		CFRelease(surf);
		return false;
	}

	slot->surface = surf;
	slot->pixel_buffer = pb;
	slot->width = width;
	slot->height = height;
	slot->bytes_per_row = (uint32_t)IOSurfaceGetBytesPerRow(surf);
	return true;
}

static RodinCGImageRef
rodin_create_cgimage_from_pixelbuffer(RodinCVPixelBufferRef pb)
{
	rodin_ensure_apis();
	if (!pb || !g_api.CGColorSpaceCreateDeviceRGB || !g_api.CGBitmapContextCreate ||
	    !g_api.CGBitmapContextCreateImage) {
		return NULL;
	}

	IOSurfaceRef surf = g_api.CVPixelBufferGetIOSurface ? g_api.CVPixelBufferGetIOSurface(pb) : NULL;
	void *base = NULL;
	size_t w = 0, h = 0, bpr = 0;

	if (surf) {
		IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
		base = IOSurfaceGetBaseAddress(surf);
		w = IOSurfaceGetWidth(surf);
		h = IOSurfaceGetHeight(surf);
		bpr = IOSurfaceGetBytesPerRow(surf);
	} else if (g_api.CVPixelBufferLockBaseAddress && g_api.CVPixelBufferGetBaseAddress) {
		g_api.CVPixelBufferLockBaseAddress(pb, 1ull);
		base = g_api.CVPixelBufferGetBaseAddress(pb);
		w = g_api.CVPixelBufferGetWidth ? g_api.CVPixelBufferGetWidth(pb) : 0;
		h = g_api.CVPixelBufferGetHeight ? g_api.CVPixelBufferGetHeight(pb) : 0;
		bpr = g_api.CVPixelBufferGetBytesPerRow ? g_api.CVPixelBufferGetBytesPerRow(pb) : 0;
	}

	RodinCGImageRef img = NULL;
	if (base && w > 0 && h > 0 && bpr >= w * 4) {
		RodinCGColorSpaceRef cs = g_api.CGColorSpaceCreateDeviceRGB();
		if (cs) {
			RodinCGContextRef ctx = g_api.CGBitmapContextCreate(
			    base, w, h, 8, bpr, cs, kRodinCGBitmapBGRAOpaque);
			if (ctx) {
				img = g_api.CGBitmapContextCreateImage(ctx);
				g_api.CGContextRelease(ctx);
			}
			g_api.CGColorSpaceRelease(cs);
		}
	}

	if (surf) {
		IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
	} else if (g_api.CVPixelBufferUnlockBaseAddress) {
		g_api.CVPixelBufferUnlockBaseAddress(pb, 1ull);
	}
	return img;
}

static CFDataRef
rodin_encode_jpeg_from_cgimage(RodinCGImageRef cgImg)
{
	rodin_ensure_apis();
	if (!cgImg || !g_api.CGImageDestinationCreateWithData ||
	    !g_api.CGImageDestinationAddImage || !g_api.CGImageDestinationFinalize) {
		return NULL;
	}
	CFMutableDataRef data = CFDataCreateMutable(kCFAllocatorDefault, 0);
	if (!data) {
		return NULL;
	}
	RodinCGImageDestinationRef dest = g_api.CGImageDestinationCreateWithData(
	    data, CFSTR("public.jpeg"), 1, NULL);
	if (!dest) {
		CFRelease(data);
		return NULL;
	}
	float quality = 0.88f;
	CFNumberRef qnum = CFNumberCreate(NULL, kCFNumberFloatType, &quality);
	const void *k = CFSTR("kCGImageDestinationLossyCompressionQuality");
	const void *v = qnum;
	CFDictionaryRef opts = qnum ? CFDictionaryCreate(NULL, &k, &v, 1,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
	if (qnum) {
		CFRelease(qnum);
	}
	g_api.CGImageDestinationAddImage(dest, cgImg, opts);
	if (opts) {
		CFRelease(opts);
	}
	bool ok = g_api.CGImageDestinationFinalize(dest);
	CFRelease((CFTypeRef)dest);
	if (!ok || CFDataGetLength(data) == 0) {
		CFRelease(data);
		return NULL;
	}
	return data;
}

static RodinCVPixelBufferRef
rodin_convert_bgra_to_nv12(RodinCVPixelBufferRef bgra_pb, uint32_t nv12_fmt)
{
	rodin_ensure_apis();
	if (!bgra_pb || !g_api.CVPixelBufferCreate || !g_api.CVPixelBufferLockBaseAddress ||
	    !g_api.CVPixelBufferUnlockBaseAddress || !g_api.CVPixelBufferGetBaseAddressOfPlane ||
	    !g_api.CVPixelBufferGetBytesPerRowOfPlane) {
		return NULL;
	}
	IOSurfaceRef surf = g_api.CVPixelBufferGetIOSurface ? g_api.CVPixelBufferGetIOSurface(bgra_pb) : NULL;
	if (!surf) {
		return NULL;
	}
	IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
	const uint8_t *src = (const uint8_t *)IOSurfaceGetBaseAddress(surf);
	size_t w = IOSurfaceGetWidth(surf) & ~(size_t)1;
	size_t h = IOSurfaceGetHeight(surf) & ~(size_t)1;
	size_t src_bpr = IOSurfaceGetBytesPerRow(surf);

	RodinCVPixelBufferRef yuv = NULL;
	if (src && w >= 2 && h >= 2 &&
	    g_api.CVPixelBufferCreate(kCFAllocatorDefault, w, h, nv12_fmt, NULL, &yuv) == 0 && yuv) {
		if (g_api.CVPixelBufferLockBaseAddress(yuv, 0) == 0) {
			uint8_t *y_plane = (uint8_t *)g_api.CVPixelBufferGetBaseAddressOfPlane(yuv, 0);
			size_t y_bpr = g_api.CVPixelBufferGetBytesPerRowOfPlane(yuv, 0);
			uint8_t *uv_plane = (uint8_t *)g_api.CVPixelBufferGetBaseAddressOfPlane(yuv, 1);
			size_t uv_bpr = g_api.CVPixelBufferGetBytesPerRowOfPlane(yuv, 1);
			if (y_plane && uv_plane) {
				bool full_range = (nv12_fmt == kRodinPixelFormat420f);
				for (size_t py = 0; py < h; py++) {
					const uint8_t *srow = src + py * src_bpr;
					uint8_t *ydst = y_plane + py * y_bpr;
					uint8_t *uvdst = uv_plane + (py >> 1) * uv_bpr;
					for (size_t px = 0; px < w; px++) {
						int b = srow[px * 4 + 0];
						int g = srow[px * 4 + 1];
						int r = srow[px * 4 + 2];
						int y_val = full_range ?
						    ((77 * r + 150 * g + 29 * b + 128) >> 8) :
						    (((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
						if (y_val < 0) y_val = 0;
						if (y_val > 255) y_val = 255;
						ydst[px] = (uint8_t)y_val;
						if (((px | py) & 1u) == 0) {
							int cb = full_range ?
							    (((-43 * r - 85 * g + 128 * b + 128) >> 8) + 128) :
							    (((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
							int cr = full_range ?
							    (((128 * r - 107 * g - 21 * b + 128) >> 8) + 128) :
							    (((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
							if (cb < 0) cb = 0;
							if (cb > 255) cb = 255;
							if (cr < 0) cr = 0;
							if (cr > 255) cr = 255;
							uvdst[px + 0] = (uint8_t)cb;
							uvdst[px + 1] = (uint8_t)cr;
						}
					}
				}
			}
			g_api.CVPixelBufferUnlockBaseAddress(yuv, 0);
		}
	}
	IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
	return yuv;
}

/* ---- Synthetic Animated Fallback + /dev/hakios-cam Shared Pump ---- */

static void
rodin_render_fallback_bgra(uint8_t *dst, uint32_t w, uint32_t h, uint32_t dst_bpr,
    uint64_t frame_idx, bool mirror_x)
{
	uint32_t bar_y = (uint32_t)((frame_idx * 6u) % (h ? h : 1u));
	uint32_t pulse = (uint32_t)((frame_idx * 3u) & 0x3fu);
	uint32_t glow = (pulse < 32u) ? pulse * 2u : (63u - pulse) * 2u;

	for (uint32_t y = 0; y < h; y++) {
		uint32_t *row = (uint32_t *)(dst + (size_t)y * dst_bpr);
		uint32_t gy = (y * 140u) / (h ? h : 1u);
		bool on_bar = (y >= bar_y && y < bar_y + 6u);
		bool reticle_y = (y == h / 2u) || ((y > h / 3u && y < (2u * h) / 3u) && (y % 4u == 0));
		for (uint32_t x = 0; x < w; x++) {
			uint32_t mx = mirror_x ? (w - 1u - x) : x;
			uint32_t gx = (mx * 140u) / (w ? w : 1u);
			uint8_t r = (uint8_t)(24u + ((gx + glow) & 0x7fu));
			uint8_t g = (uint8_t)(36u + (gy & 0x7fu));
			uint8_t b = (uint8_t)(58u + (((gx ^ gy) + (uint32_t)frame_idx) & 0x5fu));
			if (on_bar) {
				r = 90u;
				g = 215u;
				b = 255u;
			} else if (reticle_y && (mx == w / 2u)) {
				r = 220u;
				g = 220u;
				b = 220u;
			}
			row[x] = 0xff000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
		}
	}
}

static void
rodin_blit_shm_frame(uint8_t *dst, uint32_t dst_w, uint32_t dst_h, uint32_t dst_bpr,
    const uint8_t *src, uint32_t src_w, uint32_t src_h, uint32_t src_stride,
    int rot_deg, bool mirror_x)
{
	if (rot_deg == 90 && dst_w == src_h && dst_h == src_w) {
		for (uint32_t dy = 0; dy < dst_h; dy++) {
			uint32_t *drow = (uint32_t *)(dst + (size_t)dy * dst_bpr);
			uint32_t sx = dy;
			for (uint32_t dx = 0; dx < dst_w; dx++) {
				uint32_t eff_dx = mirror_x ? (dst_w - 1u - dx) : dx;
				uint32_t sy = src_h - 1u - eff_dx;
				const uint32_t *sp = (const uint32_t *)(src + (size_t)sy * src_stride + (size_t)sx * 4u);
				drow[dx] = (*sp) | 0xff000000u;
			}
		}
		return;
	}
	if (rot_deg == 270 && dst_w == src_h && dst_h == src_w) {
		for (uint32_t dy = 0; dy < dst_h; dy++) {
			uint32_t *drow = (uint32_t *)(dst + (size_t)dy * dst_bpr);
			uint32_t sx = src_w - 1u - dy;
			for (uint32_t dx = 0; dx < dst_w; dx++) {
				uint32_t eff_dx = mirror_x ? (dst_w - 1u - dx) : dx;
				uint32_t sy = eff_dx;
				const uint32_t *sp = (const uint32_t *)(src + (size_t)sy * src_stride + (size_t)sx * 4u);
				drow[dx] = (*sp) | 0xff000000u;
			}
		}
		return;
	}
	uint32_t copy_w = (dst_w < src_w) ? dst_w : src_w;
	uint32_t copy_h = (dst_h < src_h) ? dst_h : src_h;
	for (uint32_t y = 0; y < copy_h; y++) {
		uint32_t sy = (rot_deg == 180) ? (copy_h - 1u - y) : y;
		const uint32_t *srow = (const uint32_t *)(src + (size_t)sy * src_stride);
		uint32_t *drow = (uint32_t *)(dst + (size_t)y * dst_bpr);
		bool flip_row = mirror_x ^ (rot_deg == 180);
		if (!flip_row) {
			for (uint32_t x = 0; x < copy_w; x++) {
				drow[x] = srow[x] | 0xff000000u;
			}
		} else {
			for (uint32_t x = 0; x < copy_w; x++) {
				drow[x] = srow[copy_w - 1u - x] | 0xff000000u;
			}
		}
	}
}

/* Forward declaration of session frame delivery */
static void rodin_deliver_frame_to_sessions(IOSurfaceRef surf, RodinCVPixelBufferRef pb,
    uint32_t w, uint32_t h, uint64_t pts_ns);
static bool rodin_any_session_wants_front(void);

static struct {
	pthread_mutex_t lock;
	pthread_t thread;
	bool thread_running;
	bool stop_requested;
	int dev_fd;
	const void *shm_map;
	size_t shm_size;
	bool shm_via_posix_mmap;
	struct rodin_frame_slot pool[3];
	uint32_t pool_idx;
	RodinCVPixelBufferRef latest_pb;
	IOSurfaceRef latest_surface;
	uint32_t latest_w;
	uint32_t latest_h;
	uint64_t latest_pts_ns;
	uint64_t synth_seq;
	CFMutableArrayRef active_sessions; /* non-retaining list of RodinSessionInfo * */
} g_pump = {
	.lock = PTHREAD_MUTEX_INITIALIZER,
	.dev_fd = -1,
};

static void
rodin_pump_open_device_locked(void)
{
	if (g_pump.dev_fd >= 0) {
		return;
	}
	int fd = open(RODIN_CAM_DEV_PATH, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fd = open(RODIN_CAM_DEV_PATH, O_RDONLY | O_CLOEXEC);
	}
	if (fd < 0) {
		rodin_cam_log("RODIN CAM [%s]: %s unavailable (%s), using animated viewfinder fallback",
		    getprogname(), RODIN_CAM_DEV_PATH, strerror(errno));
		return;
	}
	uint32_t one = 1;
	(void)ioctl(fd, RODIN_CAM_IOC_SSTREAM, &one);

	/* Match rodin_cam_map_shared() in bsd/dev/rodin_cam.h: try POSIX mmap first, then RODIN_CAM_IOC_MAP */
	bool via_mmap = false;
	size_t map_sz = 0;
	void *mapped = mmap(NULL, RODIN_CAM_SHM_BYTES, PROT_READ, MAP_SHARED, fd, 0);
	if (mapped != MAP_FAILED && mapped != NULL) {
		via_mmap = true;
		map_sz = RODIN_CAM_SHM_BYTES;
	} else {
		mapped = NULL;
		struct rodin_cam_map_info mi = { 0, 0 };
		if (ioctl(fd, RODIN_CAM_IOC_MAP, &mi) == 0 && mi.addr != 0 && mi.size >= sizeof(struct rodin_cam_hdr)) {
			mapped = (void *)(uintptr_t)mi.addr;
			map_sz = (size_t)mi.size;
		}
	}
	if (!mapped) {
		rodin_cam_log("RODIN CAM [%s]: /dev/hakios-cam map failed (%s), using animated fallback",
		    getprogname(), strerror(errno));
		close(fd);
		return;
	}
	g_pump.dev_fd = fd;
	g_pump.shm_map = mapped;
	g_pump.shm_size = map_sz;
	g_pump.shm_via_posix_mmap = via_mmap;
}

static void
rodin_pump_close_device_locked(void)
{
	if (g_pump.shm_map) {
		/* Both POSIX mmap and XNU mach_vm_map user regions unmap cleanly via munmap */
		(void)munmap((void *)(uintptr_t)g_pump.shm_map, g_pump.shm_size);
		g_pump.shm_map = NULL;
		g_pump.shm_size = 0;
		g_pump.shm_via_posix_mmap = false;
	}
	if (g_pump.dev_fd >= 0) {
		uint32_t zero = 0;
		(void)ioctl(g_pump.dev_fd, RODIN_CAM_IOC_SSTREAM, &zero);
		close(g_pump.dev_fd);
		g_pump.dev_fd = -1;
	}
}

static bool
rodin_pump_validate_offsets_locked(uint32_t src_w, uint32_t src_h, uint32_t stride,
    uint32_t slot0_off, uint32_t slot1_off, size_t *out_off0, size_t *out_off1)
{
	(void)src_w;
	size_t frame_bytes = (size_t)stride * (size_t)src_h;
	size_t off0 = (slot0_off >= sizeof(struct rodin_cam_hdr) && slot0_off <= (32u << 20)) ?
	    (size_t)slot0_off : (size_t)RODIN_CAM_SLOT0_OFFSET;
	size_t off1 = (slot1_off >= sizeof(struct rodin_cam_hdr) && slot1_off <= (64u << 20)) ?
	    (size_t)slot1_off : (off0 + frame_bytes);
	if (off0 + frame_bytes > g_pump.shm_size) {
		return false;
	}
	if (off1 + frame_bytes > g_pump.shm_size) {
		off1 = off0;
	}
	*out_off0 = off0;
	*out_off1 = off1;
	return true;
}

static void *
rodin_capture_pump_main(void *arg)
{
	(void)arg;
	pthread_setname_np("com.rodin.cam.pump");
	uint64_t last_hw_seq = 0;

	while (true) {
		uint64_t loop_start_ns = rodin_now_ns();
		IOSurfaceRef out_surf = NULL;
		RodinCVPixelBufferRef out_pb = NULL;
		uint32_t out_w = 480, out_h = 640;
		uint64_t pts_ns = loop_start_ns;
		bool front_mirror = rodin_any_session_wants_front();

		/* Optional kernel frame pacing when /dev/hakios-cam is open */
		int wait_fd = -1;
		pthread_mutex_lock(&g_pump.lock);
		if (g_pump.stop_requested) {
			pthread_mutex_unlock(&g_pump.lock);
			break;
		}
		wait_fd = g_pump.dev_fd;
		pthread_mutex_unlock(&g_pump.lock);

		if (wait_fd >= 0) {
			uint64_t wait_seq = last_hw_seq;
			if (ioctl(wait_fd, RODIN_CAM_IOC_WAIT_FRAME, &wait_seq) == 0) {
				last_hw_seq = wait_seq;
			}
		}

		pthread_mutex_lock(&g_pump.lock);
		if (g_pump.stop_requested) {
			pthread_mutex_unlock(&g_pump.lock);
			break;
		}

		bool got_hw_frame = false;
		uint32_t src_w = RODIN_CAM_WIDTH, src_h = RODIN_CAM_HEIGHT, src_stride = RODIN_CAM_STRIDE;
		const uint8_t *hw_pixels = NULL;

		if (g_pump.shm_map && g_pump.shm_size >= sizeof(struct rodin_cam_hdr)) {
			const struct rodin_cam_hdr *hdr = (const struct rodin_cam_hdr *)g_pump.shm_map;
			uint32_t magic = __atomic_load_n(&hdr->magic, __ATOMIC_ACQUIRE);
			uint32_t w = __atomic_load_n(&hdr->width, __ATOMIC_RELAXED);
			uint32_t h = __atomic_load_n(&hdr->height, __ATOMIC_RELAXED);
			uint32_t st = __atomic_load_n(&hdr->stride, __ATOMIC_RELAXED);
			uint32_t s0 = __atomic_load_n(&hdr->slot_offsets[0], __ATOMIC_RELAXED);
			uint32_t s1 = __atomic_load_n(&hdr->slot_offsets[1], __ATOMIC_RELAXED);
			if (magic == RODIN_CAM_MAGIC &&
			    w >= 64u && w <= 4096u && h >= 64u && h <= 4096u &&
			    st >= w * 4u && st <= 32768u) {
				size_t off0 = 0, off1 = 0;
				if (rodin_pump_validate_offsets_locked(w, h, st, s0, s1, &off0, &off1)) {
					uint64_t seq = __atomic_load_n(&hdr->seq, __ATOMIC_ACQUIRE);
					uint32_t slot = __atomic_load_n(&hdr->active_slot, __ATOMIC_ACQUIRE) & 1u;
					uint64_t ts = __atomic_load_n(&hdr->timestamp_ns, __ATOMIC_RELAXED);
					uint64_t ok = __atomic_load_n(&hdr->frames_ok, __ATOMIC_RELAXED);
					if (seq > 0 || ok > 0) {
						last_hw_seq = seq;
						hw_pixels = (const uint8_t *)g_pump.shm_map + (slot ? off1 : off0);
						src_w = w;
						src_h = h;
						src_stride = st;
						if (ts > 0) {
							pts_ns = ts;
						}
						got_hw_frame = true;
					}
				}
			}
		}

		int rot = g_forced_rot;
		if (rot < 0) {
			rot = (src_w > src_h) ? 90 : 0;
		}
		if (rot == 90 || rot == 270) {
			out_w = src_h;
			out_h = src_w;
		} else {
			out_w = src_w;
			out_h = src_h;
		}

		struct rodin_frame_slot *slot = &g_pump.pool[g_pump.pool_idx % 3u];
		g_pump.pool_idx++;
		if (rodin_alloc_frame_slot(slot, out_w, out_h)) {
			IOSurfaceLock(slot->surface, 0, NULL);
			uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddress(slot->surface);
			if (dst) {
				if (got_hw_frame && hw_pixels) {
					rodin_blit_shm_frame(dst, out_w, out_h, slot->bytes_per_row,
					    hw_pixels, src_w, src_h, src_stride, rot, front_mirror);
				} else {
					rodin_render_fallback_bgra(dst, out_w, out_h, slot->bytes_per_row,
					    g_pump.synth_seq++, front_mirror);
				}
			}
			IOSurfaceUnlock(slot->surface, 0, NULL);

			if (g_pump.latest_pb) {
				CFRelease((CFTypeRef)g_pump.latest_pb);
			}
			if (g_pump.latest_surface) {
				CFRelease(g_pump.latest_surface);
			}
			g_pump.latest_pb = (RodinCVPixelBufferRef)CFRetain((CFTypeRef)slot->pixel_buffer);
			g_pump.latest_surface = (IOSurfaceRef)CFRetain(slot->surface);
			g_pump.latest_w = out_w;
			g_pump.latest_h = out_h;
			g_pump.latest_pts_ns = pts_ns;

			out_pb = (RodinCVPixelBufferRef)CFRetain((CFTypeRef)slot->pixel_buffer);
			out_surf = (IOSurfaceRef)CFRetain(slot->surface);
		}
		pthread_mutex_unlock(&g_pump.lock);

		if (out_surf && out_pb) {
			rodin_deliver_frame_to_sessions(out_surf, out_pb, out_w, out_h, pts_ns);
			CFRelease((CFTypeRef)out_pb);
			CFRelease(out_surf);
		}

		uint64_t elapsed_ns = rodin_now_ns() - loop_start_ns;
		if (elapsed_ns < 33333333ull) {
			usleep((useconds_t)((33333333ull - elapsed_ns) / 1000ull));
		}
	}
	return NULL;
}

static RodinCVPixelBufferRef
rodin_copy_latest_or_instant_pixelbuffer(uint32_t *out_w, uint32_t *out_h, uint64_t *out_pts)
{
	/* Wait up to ~90 ms if pump just started and frame 0 is still in progress */
	for (int attempt = 0; attempt < 6; attempt++) {
		pthread_mutex_lock(&g_pump.lock);
		if (g_pump.latest_pb) {
			RodinCVPixelBufferRef pb = (RodinCVPixelBufferRef)CFRetain((CFTypeRef)g_pump.latest_pb);
			if (out_w) *out_w = g_pump.latest_w;
			if (out_h) *out_h = g_pump.latest_h;
			if (out_pts) *out_pts = g_pump.latest_pts_ns;
			pthread_mutex_unlock(&g_pump.lock);
			return pb;
		}
		bool running = g_pump.thread_running;
		pthread_mutex_unlock(&g_pump.lock);
		if (!running) {
			break;
		}
		usleep(15000);
	}

	/* Synthesize a single valid IOSurface-backed CVPixelBuffer if capturePhoto called while stopped */
	struct rodin_frame_slot temp = { 0 };
	if (!rodin_alloc_frame_slot(&temp, 480, 640)) {
		return NULL;
	}
	IOSurfaceLock(temp.surface, 0, NULL);
	uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddress(temp.surface);
	if (dst) {
		rodin_render_fallback_bgra(dst, 480, 640, temp.bytes_per_row, 1, false);
	}
	IOSurfaceUnlock(temp.surface, 0, NULL);
	RodinCVPixelBufferRef pb = (RodinCVPixelBufferRef)CFRetain((CFTypeRef)temp.pixel_buffer);
	rodin_free_frame_slot(&temp);
	if (out_w) *out_w = 480;
	if (out_h) *out_h = 640;
	if (out_pts) *out_pts = rodin_now_ns();
	return pb;
}

/* ---- Synthetic Runtime Classes (Device, Format, FrameRate, Port, Connection, Photo) ---- */

static Class g_cls_rate_range;
static Class g_cls_device_format;
static Class g_cls_pressure_state;
static Class g_cls_device;
static Class g_cls_input_port;
static Class g_cls_input;
static Class g_cls_connection;
static Class g_cls_resolved_photo;
static Class g_cls_photo;
static Class g_cls_picker_vc;

static const char kKeyDeviceIsFront;
static const char kKeyDeviceZoom;
static const char kKeyFormatDesc;
static const char kKeyInputIsRodin;
static const char kKeyInputDevice;
static const char kKeyInputPorts;
static const char kKeyPortInput;
static const char kKeyPortPos;
static const char kKeyConnOutput;
static const char kKeyConnPreview;
static const char kKeyConnPorts;
static const char kKeyConnOrient;
static const char kKeyConnEnabled;
static const char kKeyConnMirrored;
static const char kKeyConnAutoMirror;
static const char kKeyOutputConn;
static const char kKeyDiscPosition;
static const char kKeyResolvedUid;
static const char kKeyResolvedDimW;
static const char kKeyResolvedDimH;
static const char kKeyPhotoState;

struct rodin_photo_backing {
	RodinCVPixelBufferRef pb;
	RodinCGImageRef cg_img;
	CFDataRef jpeg_data;
	id resolved_settings;
	uint64_t pts_ns;
};

static id
rodin_super_nsobject_init(id self, SEL _cmd)
{
	(void)_cmd;
	struct objc_super sup = { self, objc_getClass("NSObject") };
	return ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("init"));
}

static void
rodin_super_nsobject_dealloc(id self, SEL _cmd)
{
	struct objc_super sup = { self, objc_getClass("NSObject") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

static id rodin_singleton_retain(id self, SEL _cmd) { (void)_cmd; return self; }
static void rodin_singleton_release(id self, SEL _cmd) { (void)self; (void)_cmd; }
static unsigned long rodin_singleton_retainCount(id self, SEL _cmd) { (void)self; (void)_cmd; return ~0ul; }
static id rodin_value_undef_key(id self, SEL _cmd, id key) { (void)self; (void)_cmd; (void)key; return nil; }
static void rodin_set_value_undef_key(id self, SEL _cmd, id val, id key) { (void)self; (void)_cmd; (void)val; (void)key; }

static BOOL rodin_ret_yes(id self, SEL _cmd) { (void)self; (void)_cmd; return YES; }
static BOOL rodin_ret_no(id self, SEL _cmd) { (void)self; (void)_cmd; return NO; }
static void rodin_ret_noop(id self, SEL _cmd) { (void)self; (void)_cmd; }
static void rodin_ret_noop_id(id self, SEL _cmd, id a) { (void)self; (void)_cmd; (void)a; }
static void rodin_ret_noop_1(id self, SEL _cmd, long a) { (void)self; (void)_cmd; (void)a; }
static void rodin_ret_noop_bool(id self, SEL _cmd, BOOL a) { (void)self; (void)_cmd; (void)a; }
static void rodin_ret_noop_pt(id self, SEL _cmd, rodin_pt p) { (void)self; (void)_cmd; (void)p; }
static void rodin_ret_noop_cmtime(id self, SEL _cmd, rodin_cmtime t) { (void)self; (void)_cmd; (void)t; }
static long rodin_ret_zero_long(id self, SEL _cmd) { (void)self; (void)_cmd; return 0; }
static long rodin_ret_one_long(id self, SEL _cmd) { (void)self; (void)_cmd; return 1; }
static long rodin_ret_two_long(id self, SEL _cmd) { (void)self; (void)_cmd; return 2; }
static double rodin_ret_0_0(id self, SEL _cmd) { (void)self; (void)_cmd; return 0.0; }
static double rodin_ret_1_0(id self, SEL _cmd) { (void)self; (void)_cmd; return 1.0; }
static double rodin_ret_2_0(id self, SEL _cmd) { (void)self; (void)_cmd; return 2.0; }
static double rodin_ret_4_0(id self, SEL _cmd) { (void)self; (void)_cmd; return 4.0; }
static double rodin_ret_30_0(id self, SEL _cmd) { (void)self; (void)_cmd; return 30.0; }
static float rodin_ret_0f(id self, SEL _cmd) { (void)self; (void)_cmd; return 0.0f; }
static float rodin_ret_half_f(id self, SEL _cmd) { (void)self; (void)_cmd; return 0.5f; }
static float rodin_ret_100f(id self, SEL _cmd) { (void)self; (void)_cmd; return 100.0f; }
static float rodin_ret_neg2f(id self, SEL _cmd) { (void)self; (void)_cmd; return -2.0f; }
static float rodin_ret_pos2f(id self, SEL _cmd) { (void)self; (void)_cmd; return 2.0f; }
static float rodin_ret_65f(id self, SEL _cmd) { (void)self; (void)_cmd; return 65.0f; }
static rodin_pt rodin_ret_center_pt(id self, SEL _cmd) { (void)self; (void)_cmd; return (rodin_pt){ 0.5, 0.5 }; }
static rodin_cmtime rodin_ret_cmtime_30fps(id self, SEL _cmd) { (void)self; (void)_cmd; return (rodin_cmtime){ 1, 30, 1, 0 }; }
static rodin_cmtime rodin_ret_cmtime_60fps(id self, SEL _cmd) { (void)self; (void)_cmd; return (rodin_cmtime){ 1, 60, 1, 0 }; }
static rodin_cmtime rodin_ret_cmtime_1fps(id self, SEL _cmd) { (void)self; (void)_cmd; return (rodin_cmtime){ 1, 1, 1, 0 }; }
static rodin_cmtime rodin_ret_cmtime_invalid(id self, SEL _cmd) { (void)self; (void)_cmd; return (rodin_cmtime){ 0, 0, 0, 0 }; }
static float rodin_ret_1600f(id self, SEL _cmd) { (void)self; (void)_cmd; return 1600.0f; }
static rodin_cmtime rodin_ret_cmtime_8000th(id self, SEL _cmd) { (void)self; (void)_cmd; return (rodin_cmtime){ 1, 8000, 1, 0 }; }
typedef struct { float red, green, blue; } rodin_gains;
static rodin_gains rodin_ret_unit_gains(id self, SEL _cmd) { (void)self; (void)_cmd; return (rodin_gains){ 1.0f, 1.0f, 1.0f }; }
static void *
rodin_host_clock(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	void *(*host)(void) = (void *(*)(void))dlsym(RTLD_DEFAULT, "CMClockGetHostTimeClock");
	return host ? host() : NULL;
}
static rodin_vdim rodin_ret_vdim_640x480(id self, SEL _cmd) { (void)self; (void)_cmd; return (rodin_vdim){ 640, 480 }; }
static id rodin_ret_vide_str(id self, SEL _cmd) { (void)self; (void)_cmd; return (id)CFSTR("vide"); }
static id rodin_ret_wide_type(id self, SEL _cmd) { (void)self; (void)_cmd; return (id)CFSTR("AVCaptureDeviceTypeBuiltInWideAngleCamera"); }
static id rodin_ret_empty_array(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	Class cls = objc_getClass("NSArray");
	return cls ? msg_id_0((id)cls, "array") : nil;
}

/* RodinAVCaptureDeviceFormat methods */
static id g_shared_rate_range;
static id g_shared_device_format;
static id g_shared_pressure_state;
static id g_shared_back_device;
static id g_shared_front_device;

static RodinCMFormatDescriptionRef
rodin_fmt_get_desc(id self, SEL _cmd)
{
	(void)_cmd;
	RodinCMFormatDescriptionRef desc = (RodinCMFormatDescriptionRef)objc_getAssociatedObject(self, &kKeyFormatDesc);
	if (!desc) {
		rodin_ensure_apis();
		if (g_api.CMVideoFormatDescriptionCreate) {
			(void)g_api.CMVideoFormatDescriptionCreate(kCFAllocatorDefault,
			    kRodinPixelFormat32BGRA, 640, 480, NULL, &desc);
			if (desc) {
				objc_setAssociatedObject(self, &kKeyFormatDesc, (id)desc, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
				CFRelease(desc);
			}
		}
	}
	return desc;
}

static id
rodin_fmt_rate_ranges(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return make_nsarray_1(g_shared_rate_range);
}

static BOOL
rodin_fmt_stab_supported(id self, SEL _cmd, long mode)
{
	(void)self;
	(void)_cmd;
	return (mode == 0) ? YES : NO;
}

static id
rodin_fmt_color_spaces(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return make_nsarray_1(make_nsnumber_int(0));
}

static id
rodin_pressure_level(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return (id)CFSTR("AVCaptureSystemPressureLevelNominal");
}

/* RodinAVCaptureDevice methods */
static bool
rodin_dev_is_front(id self)
{
	return objc_getAssociatedObject(self, &kKeyDeviceIsFront) != nil;
}

static id
rodin_dev_unique_id(id self, SEL _cmd)
{
	(void)_cmd;
	return rodin_dev_is_front(self) ? (id)CFSTR("com.rodin.camera.front") : (id)CFSTR("com.rodin.camera.back");
}

static id
rodin_dev_model_id(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return (id)CFSTR("Rodin Camera");
}

static id
rodin_dev_localized_name(id self, SEL _cmd)
{
	(void)_cmd;
	return rodin_dev_is_front(self) ? (id)CFSTR("Front Camera") : (id)CFSTR("Back Camera");
}

static id
rodin_dev_manufacturer(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return (id)CFSTR("Apple Inc.");
}

static long
rodin_dev_position(id self, SEL _cmd)
{
	(void)_cmd;
	return rodin_dev_is_front(self) ? 2 : 1;
}

static BOOL
rodin_dev_has_media_type(id self, SEL _cmd, id mediaType)
{
	(void)self;
	(void)_cmd;
	const char *s = nsstr_utf8(mediaType);
	return (s && (strcmp(s, "vide") == 0 || strcmp(s, "muxx") == 0)) ? YES : NO;
}

static BOOL
rodin_dev_supports_preset(id self, SEL _cmd, id preset)
{
	(void)self;
	(void)_cmd;
	return preset != nil ? YES : NO;
}

static id
rodin_dev_formats(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return make_nsarray_1(g_shared_device_format);
}

static id
rodin_dev_active_format(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return g_shared_device_format;
}

static void
rodin_dev_set_active_format(id self, SEL _cmd, id fmt)
{
	(void)self;
	(void)_cmd;
	(void)fmt;
}

static BOOL
rodin_dev_lock_config(id self, SEL _cmd, id *outErr)
{
	(void)self;
	(void)_cmd;
	if (outErr) {
		*outErr = nil;
	}
	return YES;
}

static BOOL
rodin_dev_mode_le2_supported(id self, SEL _cmd, long mode)
{
	(void)self;
	(void)_cmd;
	return (mode >= 0 && mode <= 2) ? YES : NO;
}

static BOOL
rodin_dev_mode_zero_supported(id self, SEL _cmd, long mode)
{
	(void)self;
	(void)_cmd;
	return (mode == 0) ? YES : NO;
}

static double
rodin_dev_get_zoom(id self, SEL _cmd)
{
	(void)_cmd;
	id num = objc_getAssociatedObject(self, &kKeyDeviceZoom);
	if (!num) {
		return 1.0;
	}
	return ((double (*)(id, SEL))objc_msgSend)(num, sel_registerName("doubleValue"));
}

static void
rodin_dev_set_zoom(id self, SEL _cmd, double z)
{
	(void)_cmd;
	if (z < 1.0) z = 1.0;
	if (z > 4.0) z = 4.0;
	Class cls = objc_getClass("NSNumber");
	if (cls) {
		id num = ((id (*)(id, SEL, double))objc_msgSend)((id)cls, sel_registerName("numberWithDouble:"), z);
		objc_setAssociatedObject(self, &kKeyDeviceZoom, num, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
}

static void
rodin_dev_ramp_zoom(id self, SEL _cmd, double z, float rate)
{
	(void)rate;
	rodin_dev_set_zoom(self, _cmd, z);
}

static id
rodin_dev_pressure_state(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return g_shared_pressure_state;
}

/* RodinAVCaptureInputPort methods */
static id
rodin_port_input(id self, SEL _cmd)
{
	(void)_cmd;
	return objc_getAssociatedObject(self, &kKeyPortInput);
}

static RodinCMFormatDescriptionRef
rodin_port_format_desc(id self, SEL _cmd)
{
	(void)self;
	return rodin_fmt_get_desc(g_shared_device_format, _cmd);
}

static long
rodin_port_source_pos(id self, SEL _cmd)
{
	(void)_cmd;
	id n = objc_getAssociatedObject(self, &kKeyPortPos);
	return n ? ((long (*)(id, SEL))objc_msgSend)(n, sel_registerName("integerValue")) : 1;
}

/* RodinAVCaptureConnection methods */
static id
rodin_conn_input_ports(id self, SEL _cmd)
{
	(void)_cmd;
	id p = objc_getAssociatedObject(self, &kKeyConnPorts);
	return p ? p : rodin_ret_empty_array(self, _cmd);
}

static id
rodin_conn_output(id self, SEL _cmd)
{
	(void)_cmd;
	return objc_getAssociatedObject(self, &kKeyConnOutput);
}

static id
rodin_conn_preview(id self, SEL _cmd)
{
	(void)_cmd;
	return objc_getAssociatedObject(self, &kKeyConnPreview);
}

static BOOL
rodin_conn_is_enabled(id self, SEL _cmd)
{
	(void)_cmd;
	id n = objc_getAssociatedObject(self, &kKeyConnEnabled);
	return n ? ((BOOL (*)(id, SEL))objc_msgSend)(n, sel_registerName("boolValue")) : YES;
}

static void
rodin_conn_set_enabled(id self, SEL _cmd, BOOL en)
{
	(void)_cmd;
	objc_setAssociatedObject(self, &kKeyConnEnabled, make_nsnumber_int(en ? 1 : 0), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static long
rodin_conn_get_orient(id self, SEL _cmd)
{
	(void)_cmd;
	id n = objc_getAssociatedObject(self, &kKeyConnOrient);
	return n ? ((long (*)(id, SEL))objc_msgSend)(n, sel_registerName("integerValue")) : 1; /* Portrait */
}

static void
rodin_conn_set_orient(id self, SEL _cmd, long orient)
{
	(void)_cmd;
	if (orient >= 1 && orient <= 4) {
		objc_setAssociatedObject(self, &kKeyConnOrient, make_nsnumber_int(orient), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
}

static BOOL
rodin_conn_get_auto_mirror(id self, SEL _cmd)
{
	(void)_cmd;
	id n = objc_getAssociatedObject(self, &kKeyConnAutoMirror);
	return n ? ((BOOL (*)(id, SEL))objc_msgSend)(n, sel_registerName("boolValue")) : YES;
}

static void
rodin_conn_set_auto_mirror(id self, SEL _cmd, BOOL v)
{
	(void)_cmd;
	objc_setAssociatedObject(self, &kKeyConnAutoMirror, make_nsnumber_int(v ? 1 : 0), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static BOOL
rodin_conn_get_mirrored(id self, SEL _cmd)
{
	(void)_cmd;
	id n = objc_getAssociatedObject(self, &kKeyConnMirrored);
	return n ? ((BOOL (*)(id, SEL))objc_msgSend)(n, sel_registerName("boolValue")) : NO;
}

static void
rodin_conn_set_mirrored(id self, SEL _cmd, BOOL v)
{
	(void)_cmd;
	objc_setAssociatedObject(self, &kKeyConnMirrored, make_nsnumber_int(v ? 1 : 0), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

static id
rodin_make_connection(id output, id preview_layer, id ports)
{
	if (!g_cls_connection) {
		return nil;
	}
	id conn = msg_id_0((id)g_cls_connection, "alloc");
	conn = rodin_super_nsobject_init(conn, sel_registerName("init"));
	if (!conn) {
		return nil;
	}
	if (output) {
		objc_setAssociatedObject(conn, &kKeyConnOutput, output, OBJC_ASSOCIATION_ASSIGN);
	}
	if (preview_layer) {
		objc_setAssociatedObject(conn, &kKeyConnPreview, preview_layer, OBJC_ASSOCIATION_ASSIGN);
	}
	if (ports) {
		objc_setAssociatedObject(conn, &kKeyConnPorts, ports, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	objc_setAssociatedObject(conn, &kKeyConnOrient, make_nsnumber_int(1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	objc_setAssociatedObject(conn, &kKeyConnEnabled, make_nsnumber_int(1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return msg_id_0(conn, "autorelease");
}

/* RodinAVCaptureResolvedPhotoSettings & RodinAVCapturePhoto methods */
static int64_t
rodin_resolved_uid(id self, SEL _cmd)
{
	(void)_cmd;
	id n = objc_getAssociatedObject(self, &kKeyResolvedUid);
	return n ? ((int64_t (*)(id, SEL))objc_msgSend)(n, sel_registerName("longLongValue")) : 1;
}

static rodin_vdim
rodin_resolved_dims(id self, SEL _cmd)
{
	(void)_cmd;
	id nw = objc_getAssociatedObject(self, &kKeyResolvedDimW);
	id nh = objc_getAssociatedObject(self, &kKeyResolvedDimH);
	int32_t w = nw ? (int32_t)((long (*)(id, SEL))objc_msgSend)(nw, sel_registerName("integerValue")) : 480;
	int32_t h = nh ? (int32_t)((long (*)(id, SEL))objc_msgSend)(nh, sel_registerName("integerValue")) : 640;
	return (rodin_vdim){ w, h };
}

static rodin_vdim
rodin_resolved_zero_dims(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return (rodin_vdim){ 0, 0 };
}

static rodin_cmtimerange
rodin_resolved_time_range(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return (rodin_cmtimerange){ { 0, 1000, 1, 0 }, { 0, 1000, 1, 0 } };
}

static struct rodin_photo_backing *
rodin_photo_get_backing(id self)
{
	id val = objc_getAssociatedObject(self, &kKeyPhotoState);
	if (!val) {
		return NULL;
	}
	return (struct rodin_photo_backing *)((void *(*)(id, SEL))objc_msgSend)(val, sel_registerName("pointerValue"));
}

static void
rodin_photo_dealloc(id self, SEL _cmd)
{
	struct rodin_photo_backing *b = rodin_photo_get_backing(self);
	if (b) {
		objc_setAssociatedObject(self, &kKeyPhotoState, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		if (b->jpeg_data) CFRelease(b->jpeg_data);
		if (b->cg_img && g_api.CGImageRelease) g_api.CGImageRelease(b->cg_img);
		if (b->pb) CFRelease((CFTypeRef)b->pb);
		if (b->resolved_settings) msg_void_0(b->resolved_settings, "release");
		free(b);
	}
	rodin_super_nsobject_dealloc(self, _cmd);
}

static id
rodin_photo_file_data(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_photo_backing *b = rodin_photo_get_backing(self);
	return (b && b->jpeg_data) ? (id)b->jpeg_data : nil;
}

static id
rodin_photo_file_data_cust(id self, SEL _cmd, id cust)
{
	(void)cust;
	return rodin_photo_file_data(self, _cmd);
}

static RodinCGImageRef
rodin_photo_cgimage(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_photo_backing *b = rodin_photo_get_backing(self);
	return b ? b->cg_img : NULL;
}

static RodinCVPixelBufferRef
rodin_photo_pixelbuffer(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_photo_backing *b = rodin_photo_get_backing(self);
	return b ? b->pb : NULL;
}

static id
rodin_photo_metadata(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	Class cls = objc_getClass("NSDictionary");
	if (!cls) {
		return nil;
	}
	return ((id (*)(id, SEL, id, id))objc_msgSend)((id)cls,
	    sel_registerName("dictionaryWithObject:forKey:"),
	    make_nsnumber_int(1), (id)CFSTR("Orientation"));
}

static rodin_cmtime
rodin_photo_timestamp(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_photo_backing *b = rodin_photo_get_backing(self);
	int64_t ns = b ? (int64_t)b->pts_ns : (int64_t)rodin_now_ns();
	return (rodin_cmtime){ ns, 1000000000, 1, 0 };
}

static id
rodin_photo_resolved(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_photo_backing *b = rodin_photo_get_backing(self);
	return b ? b->resolved_settings : nil;
}

static void
rodin_add_method(Class cls, const char *sel, IMP imp, const char *types)
{
	if (!cls) {
		return;
	}
	SEL s = sel_registerName(sel);
	if (!class_addMethod(cls, s, imp, types)) {
		Method m = class_getInstanceMethod(cls, s);
		if (m) {
			method_setImplementation(m, imp);
		}
	}
}

/*
 * The stand-in objects are subclasses of Apple's capture classes, made without Apple's initialisers: their _internal is
 * NULL, and nearly every method of the base class reads it. Camera.app died that way in +[AVCapturePhotoSettings
 * photoSettings] -> -[AVCaptureDeviceFormat figCaptureSourceVideoFormat]. So each instance method the framework itself
 * gives the base class, and which is not replaced, gets an answer of nothing: 0, nil, an empty struct. What NSObject has
 * too (isEqual:, description, addObserver:...) goes back to NSObject. Methods from other images (categories of CameraUI,
 * our own replacements) stay: they go through the public methods.
 */
static rodin_rect rodin_ret_zero_rect(id self, SEL _cmd) { (void)self; (void)_cmd; return (rodin_rect){ { 0, 0 }, { 0, 0 } }; }

static id
rodin_conn_source_input(id self, SEL _cmd)
{
	(void)_cmd;
	id port = msg_id_0(objc_getAssociatedObject(self, &kKeyConnPorts), "firstObject");
	return port ? msg_id_0(port, "input") : nil;
}

static id
rodin_conn_source_device(id self, SEL _cmd)
{
	id input = rodin_conn_source_input(self, _cmd);
	return input ? msg_id_0(input, "device") : nil;
}

static IMP
rodin_empty_answer(const char *name, const char *types)
{
	while (*types && strchr("rnNoORVA", *types)) {
		types++;
	}
	switch (*types) {
	case 'v': case '@': case '#': case ':': case '*': case '^': case 'B':
	case 'c': case 'C': case 's': case 'S': case 'i': case 'I':
	case 'l': case 'L': case 'q': case 'Q':
		return (IMP)rodin_ret_zero_long;
	case 'd':
		/* a zoom of 0 would be divided by */
		return strstr(name, "ZoomFactor") ? (IMP)rodin_ret_1_0 : (IMP)rodin_ret_0_0;
	case 'f':
		return (IMP)rodin_ret_0f;
	case '{':
		if (strncmp(types, "{?=qiIq}", 8) == 0) {
			return (IMP)rodin_ret_cmtime_invalid;
		}
		if (strncmp(types, "{?=ii}", 6) == 0) {
			return (IMP)rodin_ret_zero_long;
		}
		/* up to four floats or doubles come back in v0-v3 */
		if (strncmp(types, "{?=ff}", 6) == 0 || strncmp(types, "{?=fff}", 7) == 0 ||
		    strncmp(types, "{CGRect=", 8) == 0 || strncmp(types, "{CGPoint=", 9) == 0 || strncmp(types, "{CGSize=", 8) == 0) {
			return (IMP)rodin_ret_zero_rect;
		}
		return NULL;
	default:
		return NULL;
	}
}

static const void *
rodin_image_of(const void *address)
{
	static const void *(*containing)(const void *);
	static bool looked;
	if (!looked) {
		containing = (const void *(*)(const void *))dlsym(RTLD_DEFAULT, "dyld_image_header_containing_address");
		looked = true;
	}
	if (containing) {
		return containing(address);
	}
	Dl_info info;
	return dladdr(address, &info) ? info.dli_fbase : NULL;
}

static void
rodin_fill_from_base(Class cls, Class base)
{
	Class nsObj = objc_getClass("NSObject");
	const void *framework = base ? rodin_image_of((const void *)base) : NULL;
	if (!cls || !framework || base == nsObj) {
		return;
	}
	unsigned int empty = 0, object = 0, left = 0;
	for (Class k = base; k && k != nsObj; k = class_getSuperclass(k)) {
		unsigned int count = 0;
		Method *list = class_copyMethodList(k, &count);
		for (unsigned int i = 0; i < count; i++) {
			SEL sel = method_getName(list[i]);
			const char *name = sel_getName(sel);
			const char *types = method_getTypeEncoding(list[i]);
			if (name[0] == '.' || strncmp(name, "init", 4) == 0 || strncmp(name, "_init", 5) == 0 || !types) {
				continue;
			}
			/* what the object answers with now: ours already, or the framework's? */
			Method now = class_getInstanceMethod(cls, sel);
			if (!now || rodin_image_of((const void *)method_getImplementation(now)) != framework) {
				continue;
			}
			Method plain = class_getInstanceMethod(nsObj, sel);
			IMP imp;
			if (strcmp(name, "valueForUndefinedKey:") == 0) {
				imp = (IMP)rodin_value_undef_key;
			} else if (strcmp(name, "setValue:forUndefinedKey:") == 0) {
				imp = (IMP)rodin_set_value_undef_key;
			} else if (plain && strcmp(name, "observeValueForKeyPath:ofObject:change:context:") != 0) {
				imp = method_getImplementation(plain);
				object++;
			} else {
				imp = rodin_empty_answer(name, types);
				empty += imp != NULL;
			}
			if (!imp || !class_addMethod(cls, sel, imp, types)) {
				left++;
			}
		}
		free(list);
	}
	rodin_cam_log("RODIN CAM [%s]: %s: %u methods answer with nothing, %u are NSObject's, %u left as they were",
	    getprogname(), class_getName(cls), empty, object, left);
}

static void
rodin_ensure_av_subclasses(void)
{
	Class nsObj = objc_getClass("NSObject");
	Class avDev = objc_lookUpClass("AVCaptureDevice");
	if (!nsObj || !avDev || g_cls_device) {
		return;
	}

	/* 1. RodinAVFrameRateRange */
	Class baseRate = objc_lookUpClass("AVFrameRateRange");
	g_cls_rate_range = objc_allocateClassPair(baseRate ? baseRate : nsObj, "RodinAVFrameRateRange", 0);
	if (g_cls_rate_range) {
		rodin_add_method(g_cls_rate_range, "init", (IMP)rodin_super_nsobject_init, "@@:");
		rodin_add_method(g_cls_rate_range, "retain", (IMP)rodin_singleton_retain, "@@:");
		rodin_add_method(g_cls_rate_range, "release", (IMP)rodin_singleton_release, "v@:");
		rodin_add_method(g_cls_rate_range, "autorelease", (IMP)rodin_singleton_retain, "@@:");
		rodin_add_method(g_cls_rate_range, "retainCount", (IMP)rodin_singleton_retainCount, "Q@:");
		rodin_add_method(g_cls_rate_range, "minFrameRate", (IMP)rodin_ret_1_0, "d@:");
		rodin_add_method(g_cls_rate_range, "maxFrameRate", (IMP)rodin_ret_30_0, "d@:");
		rodin_add_method(g_cls_rate_range, "minFrameDuration", (IMP)rodin_ret_cmtime_30fps, "{?=qiIq}@:");
		rodin_add_method(g_cls_rate_range, "maxFrameDuration", (IMP)rodin_ret_cmtime_1fps, "{?=qiIq}@:");
		objc_registerClassPair(g_cls_rate_range);
		rodin_fill_from_base(g_cls_rate_range, baseRate);
		g_shared_rate_range = rodin_super_nsobject_init(msg_id_0((id)g_cls_rate_range, "alloc"), sel_registerName("init"));
	}

	/* 2. RodinAVCaptureDeviceFormat */
	Class baseFmt = objc_lookUpClass("AVCaptureDeviceFormat");
	g_cls_device_format = objc_allocateClassPair(baseFmt ? baseFmt : nsObj, "RodinAVCaptureDeviceFormat", 0);
	if (g_cls_device_format) {
		rodin_add_method(g_cls_device_format, "init", (IMP)rodin_super_nsobject_init, "@@:");
		rodin_add_method(g_cls_device_format, "retain", (IMP)rodin_singleton_retain, "@@:");
		rodin_add_method(g_cls_device_format, "release", (IMP)rodin_singleton_release, "v@:");
		rodin_add_method(g_cls_device_format, "autorelease", (IMP)rodin_singleton_retain, "@@:");
		rodin_add_method(g_cls_device_format, "retainCount", (IMP)rodin_singleton_retainCount, "Q@:");
		rodin_add_method(g_cls_device_format, "valueForUndefinedKey:", (IMP)rodin_value_undef_key, "@@:@");
		rodin_add_method(g_cls_device_format, "mediaType", (IMP)rodin_ret_vide_str, "@@:");
		rodin_add_method(g_cls_device_format, "formatDescription", (IMP)rodin_fmt_get_desc, "^v@:");
		rodin_add_method(g_cls_device_format, "videoSupportedFrameRateRanges", (IMP)rodin_fmt_rate_ranges, "@@:");
		rodin_add_method(g_cls_device_format, "videoMaxZoomFactor", (IMP)rodin_ret_4_0, "d@:");
		rodin_add_method(g_cls_device_format, "videoZoomFactorUpscaleThreshold", (IMP)rodin_ret_1_0, "d@:");
		rodin_add_method(g_cls_device_format, "videoFieldOfView", (IMP)rodin_ret_65f, "f@:");
		rodin_add_method(g_cls_device_format, "isVideoBinned", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device_format, "isVideoStabilizationModeSupported:", (IMP)rodin_fmt_stab_supported, "B@:q");
		rodin_add_method(g_cls_device_format, "isVideoHDRSupported", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device_format, "isMultiCamSupported", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device_format, "isPortraitEffectSupported", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device_format, "isCenterStageSupported", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device_format, "isHighPhotoQualitySupported", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_device_format, "isFastPhotoCaptureSupported", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_device_format, "supportedColorSpaces", (IMP)rodin_fmt_color_spaces, "@@:");
		rodin_add_method(g_cls_device_format, "supportedMaxPhotoDimensions", (IMP)rodin_ret_empty_array, "@@:");
		rodin_add_method(g_cls_device_format, "highResolutionStillImageDimensions", (IMP)rodin_ret_vdim_640x480, "{?=ii}@:");
		rodin_add_method(g_cls_device_format, "autoFocusSystem", (IMP)rodin_ret_one_long, "q@:");
		rodin_add_method(g_cls_device_format, "isDefaultActiveFormat", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_device_format, "isPhotoFormat", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_device_format, "minISO", (IMP)rodin_ret_100f, "f@:");
		rodin_add_method(g_cls_device_format, "maxISO", (IMP)rodin_ret_1600f, "f@:");
		rodin_add_method(g_cls_device_format, "minExposureDuration", (IMP)rodin_ret_cmtime_8000th, "{?=qiIq}@:");
		rodin_add_method(g_cls_device_format, "maxExposureDuration", (IMP)rodin_ret_cmtime_30fps, "{?=qiIq}@:");
		rodin_add_method(g_cls_device_format, "lowestSupportedVideoFrameDuration", (IMP)rodin_ret_cmtime_30fps, "{?=qiIq}@:");
		rodin_add_method(g_cls_device_format, "highestSupportedVideoFrameDuration", (IMP)rodin_ret_cmtime_1fps, "{?=qiIq}@:");
		rodin_add_method(g_cls_device_format, "defaultActiveMinFrameDurationForSessionPreset:", (IMP)rodin_ret_cmtime_30fps, "{?=qiIq}@:@");
		rodin_add_method(g_cls_device_format, "defaultActiveMaxFrameDurationForSessionPreset:", (IMP)rodin_ret_cmtime_30fps, "{?=qiIq}@:@");
		rodin_add_method(g_cls_device_format, "previewDimensions", (IMP)rodin_ret_vdim_640x480, "{?=ii}@:");
		rodin_add_method(g_cls_device_format, "sensorDimensions", (IMP)rodin_ret_vdim_640x480, "{?=ii}@:");
		rodin_add_method(g_cls_device_format, "defaultPhotoDimensionsWithHighResolutionCaptureEnabled:", (IMP)rodin_ret_vdim_640x480, "{?=ii}@:B");
		objc_registerClassPair(g_cls_device_format);
		rodin_fill_from_base(g_cls_device_format, baseFmt);
		g_shared_device_format = rodin_super_nsobject_init(msg_id_0((id)g_cls_device_format, "alloc"), sel_registerName("init"));
	}

	/* 3. RodinAVCaptureSystemPressureState */
	Class basePress = objc_lookUpClass("AVCaptureSystemPressureState");
	g_cls_pressure_state = objc_allocateClassPair(basePress ? basePress : nsObj, "RodinAVCaptureSystemPressureState", 0);
	if (g_cls_pressure_state) {
		rodin_add_method(g_cls_pressure_state, "init", (IMP)rodin_super_nsobject_init, "@@:");
		rodin_add_method(g_cls_pressure_state, "retain", (IMP)rodin_singleton_retain, "@@:");
		rodin_add_method(g_cls_pressure_state, "release", (IMP)rodin_singleton_release, "v@:");
		rodin_add_method(g_cls_pressure_state, "autorelease", (IMP)rodin_singleton_retain, "@@:");
		rodin_add_method(g_cls_pressure_state, "level", (IMP)rodin_pressure_level, "@@:");
		rodin_add_method(g_cls_pressure_state, "factors", (IMP)rodin_ret_zero_long, "Q@:");
		objc_registerClassPair(g_cls_pressure_state);
		rodin_fill_from_base(g_cls_pressure_state, basePress);
		g_shared_pressure_state = rodin_super_nsobject_init(msg_id_0((id)g_cls_pressure_state, "alloc"), sel_registerName("init"));
	}

	/* 4. RodinAVCaptureDevice (subclasses AVCaptureDevice directly) */
	g_cls_device = objc_allocateClassPair(avDev, "RodinAVCaptureDevice", 0);
	if (g_cls_device) {
		rodin_add_method(g_cls_device, "init", (IMP)rodin_super_nsobject_init, "@@:");
		rodin_add_method(g_cls_device, "retain", (IMP)rodin_singleton_retain, "@@:");
		rodin_add_method(g_cls_device, "release", (IMP)rodin_singleton_release, "v@:");
		rodin_add_method(g_cls_device, "autorelease", (IMP)rodin_singleton_retain, "@@:");
		rodin_add_method(g_cls_device, "retainCount", (IMP)rodin_singleton_retainCount, "Q@:");
		rodin_add_method(g_cls_device, "valueForUndefinedKey:", (IMP)rodin_value_undef_key, "@@:@");
		rodin_add_method(g_cls_device, "setValue:forUndefinedKey:", (IMP)rodin_set_value_undef_key, "v@:@@");

		rodin_add_method(g_cls_device, "uniqueID", (IMP)rodin_dev_unique_id, "@@:");
		rodin_add_method(g_cls_device, "modelID", (IMP)rodin_dev_model_id, "@@:");
		rodin_add_method(g_cls_device, "localizedName", (IMP)rodin_dev_localized_name, "@@:");
		rodin_add_method(g_cls_device, "manufacturer", (IMP)rodin_dev_manufacturer, "@@:");
		rodin_add_method(g_cls_device, "deviceType", (IMP)rodin_ret_wide_type, "@@:");
		rodin_add_method(g_cls_device, "position", (IMP)rodin_dev_position, "q@:");
		rodin_add_method(g_cls_device, "isConnected", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_device, "isSuspended", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isInUseByAnotherApplication", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "hasMediaType:", (IMP)rodin_dev_has_media_type, "B@:@");
		rodin_add_method(g_cls_device, "supportsAVCaptureSessionPreset:", (IMP)rodin_dev_supports_preset, "B@:@");
		rodin_add_method(g_cls_device, "formats", (IMP)rodin_dev_formats, "@@:");
		rodin_add_method(g_cls_device, "activeFormat", (IMP)rodin_dev_active_format, "@@:");
		rodin_add_method(g_cls_device, "setActiveFormat:", (IMP)rodin_dev_set_active_format, "v@:@");
		rodin_add_method(g_cls_device, "activeVideoMinFrameDuration", (IMP)rodin_ret_cmtime_30fps, "{?=qiIq}@:");
		rodin_add_method(g_cls_device, "setActiveVideoMinFrameDuration:", (IMP)rodin_ret_noop_cmtime, "v@:{?=qiIq}");
		rodin_add_method(g_cls_device, "activeVideoMaxFrameDuration", (IMP)rodin_ret_cmtime_30fps, "{?=qiIq}@:");
		rodin_add_method(g_cls_device, "setActiveVideoMaxFrameDuration:", (IMP)rodin_ret_noop_cmtime, "v@:{?=qiIq}");
		rodin_add_method(g_cls_device, "lockForConfiguration:", (IMP)rodin_dev_lock_config, "B@:^@");
		rodin_add_method(g_cls_device, "unlockForConfiguration", (IMP)rodin_ret_noop, "v@:");

		rodin_add_method(g_cls_device, "isFocusModeSupported:", (IMP)rodin_dev_mode_le2_supported, "B@:q");
		rodin_add_method(g_cls_device, "focusMode", (IMP)rodin_ret_two_long, "q@:");
		rodin_add_method(g_cls_device, "setFocusMode:", (IMP)rodin_ret_noop_1, "v@:q");
		rodin_add_method(g_cls_device, "isFocusPointOfInterestSupported", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_device, "focusPointOfInterest", (IMP)rodin_ret_center_pt, "{?=dd}@:");
		rodin_add_method(g_cls_device, "setFocusPointOfInterest:", (IMP)rodin_ret_noop_pt, "v@:{?=dd}");
		rodin_add_method(g_cls_device, "isAdjustingFocus", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isSmoothAutoFocusSupported", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isSmoothAutoFocusEnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isAutoFocusRangeRestrictionSupported", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "lensPosition", (IMP)rodin_ret_half_f, "f@:");

		rodin_add_method(g_cls_device, "isExposureModeSupported:", (IMP)rodin_dev_mode_le2_supported, "B@:q");
		rodin_add_method(g_cls_device, "exposureMode", (IMP)rodin_ret_two_long, "q@:");
		rodin_add_method(g_cls_device, "setExposureMode:", (IMP)rodin_ret_noop_1, "v@:q");
		rodin_add_method(g_cls_device, "isExposurePointOfInterestSupported", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_device, "exposurePointOfInterest", (IMP)rodin_ret_center_pt, "{?=dd}@:");
		rodin_add_method(g_cls_device, "setExposurePointOfInterest:", (IMP)rodin_ret_noop_pt, "v@:{?=dd}");
		rodin_add_method(g_cls_device, "isAdjustingExposure", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "ISO", (IMP)rodin_ret_100f, "f@:");
		rodin_add_method(g_cls_device, "exposureDuration", (IMP)rodin_ret_cmtime_60fps, "{?=qiIq}@:");
		rodin_add_method(g_cls_device, "exposureTargetBias", (IMP)rodin_ret_0f, "f@:");
		rodin_add_method(g_cls_device, "minExposureTargetBias", (IMP)rodin_ret_neg2f, "f@:");
		rodin_add_method(g_cls_device, "maxExposureTargetBias", (IMP)rodin_ret_pos2f, "f@:");

		rodin_add_method(g_cls_device, "isWhiteBalanceModeSupported:", (IMP)rodin_dev_mode_le2_supported, "B@:q");
		rodin_add_method(g_cls_device, "whiteBalanceMode", (IMP)rodin_ret_two_long, "q@:");
		rodin_add_method(g_cls_device, "setWhiteBalanceMode:", (IMP)rodin_ret_noop_1, "v@:q");
		rodin_add_method(g_cls_device, "isAdjustingWhiteBalance", (IMP)rodin_ret_no, "B@:");

		rodin_add_method(g_cls_device, "hasFlash", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isFlashAvailable", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isFlashActive", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isFlashModeSupported:", (IMP)rodin_dev_mode_zero_supported, "B@:q");
		rodin_add_method(g_cls_device, "flashMode", (IMP)rodin_ret_zero_long, "q@:");
		rodin_add_method(g_cls_device, "hasTorch", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isTorchAvailable", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isTorchActive", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isTorchModeSupported:", (IMP)rodin_dev_mode_zero_supported, "B@:q");
		rodin_add_method(g_cls_device, "torchMode", (IMP)rodin_ret_zero_long, "q@:");

		rodin_add_method(g_cls_device, "videoZoomFactor", (IMP)rodin_dev_get_zoom, "d@:");
		rodin_add_method(g_cls_device, "setVideoZoomFactor:", (IMP)rodin_dev_set_zoom, "v@:d");
		rodin_add_method(g_cls_device, "rampToVideoZoomFactor:withRate:", (IMP)rodin_dev_ramp_zoom, "v@:df");
		rodin_add_method(g_cls_device, "cancelVideoZoomRamp", (IMP)rodin_ret_noop, "v@:");
		rodin_add_method(g_cls_device, "isRampingVideoZoom", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "minAvailableVideoZoomFactor", (IMP)rodin_ret_1_0, "d@:");
		rodin_add_method(g_cls_device, "maxAvailableVideoZoomFactor", (IMP)rodin_ret_4_0, "d@:");
		rodin_add_method(g_cls_device, "dualCameraSwitchOverVideoZoomFactor", (IMP)rodin_ret_2_0, "d@:");
		rodin_add_method(g_cls_device, "virtualDeviceSwitchOverVideoZoomFactors", (IMP)rodin_ret_empty_array, "@@:");
		rodin_add_method(g_cls_device, "constituentDevices", (IMP)rodin_ret_empty_array, "@@:");
		rodin_add_method(g_cls_device, "isVirtualDevice", (IMP)rodin_ret_no, "B@:");

		rodin_add_method(g_cls_device, "automaticallyAdjustsVideoHDREnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "setAutomaticallyAdjustsVideoHDREnabled:", (IMP)rodin_ret_noop_bool, "v@:B");
		rodin_add_method(g_cls_device, "isVideoHDREnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "setVideoHDREnabled:", (IMP)rodin_ret_noop_bool, "v@:B");
		rodin_add_method(g_cls_device, "isLowLightBoostSupported", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isLowLightBoostEnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "automaticallyEnablesLowLightBoostWhenAvailable", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "setAutomaticallyEnablesLowLightBoostWhenAvailable:", (IMP)rodin_ret_noop_bool, "v@:B");
		rodin_add_method(g_cls_device, "isSubjectAreaChangeMonitoringEnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "setSubjectAreaChangeMonitoringEnabled:", (IMP)rodin_ret_noop_bool, "v@:B");
		rodin_add_method(g_cls_device, "isGeometricDistortionCorrectionSupported", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isGeometricDistortionCorrectionEnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "isCenterStageActive", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_device, "activeColorSpace", (IMP)rodin_ret_zero_long, "q@:");
		rodin_add_method(g_cls_device, "setActiveColorSpace:", (IMP)rodin_ret_noop_1, "v@:q");
		rodin_add_method(g_cls_device, "systemPressureState", (IMP)rodin_dev_pressure_state, "@@:");

		rodin_add_method(g_cls_device, "isOpen", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_device, "open:", (IMP)rodin_ret_yes, "B@:^@");
		rodin_add_method(g_cls_device, "startUsingDevice:", (IMP)rodin_ret_yes, "B@:^@");
		rodin_add_method(g_cls_device, "isLockedForConfiguration", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_device, "deviceClock", (IMP)rodin_host_clock, "^v@:");
		rodin_add_method(g_cls_device, "deviceWhiteBalanceGains", (IMP)rodin_ret_unit_gains, "{?=fff}@:");
		rodin_add_method(g_cls_device, "grayWorldDeviceWhiteBalanceGains", (IMP)rodin_ret_unit_gains, "{?=fff}@:");
		rodin_add_method(g_cls_device, "maxWhiteBalanceGain", (IMP)rodin_ret_pos2f, "f@:");
		rodin_add_method(g_cls_device, "lensAperture", (IMP)rodin_ret_pos2f, "f@:");
		objc_registerClassPair(g_cls_device);
		rodin_fill_from_base(g_cls_device, avDev);

		g_shared_back_device = rodin_super_nsobject_init(msg_id_0((id)g_cls_device, "alloc"), sel_registerName("init"));
		g_shared_front_device = rodin_super_nsobject_init(msg_id_0((id)g_cls_device, "alloc"), sel_registerName("init"));
		objc_setAssociatedObject(g_shared_front_device, &kKeyDeviceIsFront, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	}

	/* 5. RodinAVCaptureInputPort */
	Class basePort = objc_lookUpClass("AVCaptureInputPort");
	g_cls_input_port = objc_allocateClassPair(basePort ? basePort : nsObj, "RodinAVCaptureInputPort", 0);
	if (g_cls_input_port) {
		rodin_add_method(g_cls_input_port, "init", (IMP)rodin_super_nsobject_init, "@@:");
		rodin_add_method(g_cls_input_port, "dealloc", (IMP)rodin_super_nsobject_dealloc, "v@:");
		rodin_add_method(g_cls_input_port, "input", (IMP)rodin_port_input, "@@:");
		rodin_add_method(g_cls_input_port, "mediaType", (IMP)rodin_ret_vide_str, "@@:");
		rodin_add_method(g_cls_input_port, "formatDescription", (IMP)rodin_port_format_desc, "^v@:");
		rodin_add_method(g_cls_input_port, "isEnabled", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_input_port, "setEnabled:", (IMP)rodin_ret_noop_bool, "v@:B");
		rodin_add_method(g_cls_input_port, "sourceDeviceType", (IMP)rodin_ret_wide_type, "@@:");
		rodin_add_method(g_cls_input_port, "sourceDevicePosition", (IMP)rodin_port_source_pos, "q@:");
		rodin_add_method(g_cls_input_port, "clock", (IMP)rodin_host_clock, "^v@:");
		objc_registerClassPair(g_cls_input_port);
		rodin_fill_from_base(g_cls_input_port, basePort);
	}

	/* 6. RodinAVCaptureConnection */
	Class baseConn = objc_lookUpClass("AVCaptureConnection");
	g_cls_connection = objc_allocateClassPair(baseConn ? baseConn : nsObj, "RodinAVCaptureConnection", 0);
	if (g_cls_connection) {
		rodin_add_method(g_cls_connection, "init", (IMP)rodin_super_nsobject_init, "@@:");
		rodin_add_method(g_cls_connection, "dealloc", (IMP)rodin_super_nsobject_dealloc, "v@:");
		rodin_add_method(g_cls_connection, "inputPorts", (IMP)rodin_conn_input_ports, "@@:");
		rodin_add_method(g_cls_connection, "output", (IMP)rodin_conn_output, "@@:");
		rodin_add_method(g_cls_connection, "videoPreviewLayer", (IMP)rodin_conn_preview, "@@:");
		rodin_add_method(g_cls_connection, "isEnabled", (IMP)rodin_conn_is_enabled, "B@:");
		rodin_add_method(g_cls_connection, "setEnabled:", (IMP)rodin_conn_set_enabled, "v@:B");
		rodin_add_method(g_cls_connection, "isActive", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_connection, "isVideoOrientationSupported", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_connection, "videoOrientation", (IMP)rodin_conn_get_orient, "q@:");
		rodin_add_method(g_cls_connection, "setVideoOrientation:", (IMP)rodin_conn_set_orient, "v@:q");
		rodin_add_method(g_cls_connection, "isVideoMirroringSupported", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_connection, "automaticallyAdjustsVideoMirroring", (IMP)rodin_conn_get_auto_mirror, "B@:");
		rodin_add_method(g_cls_connection, "setAutomaticallyAdjustsVideoMirroring:", (IMP)rodin_conn_set_auto_mirror, "v@:B");
		rodin_add_method(g_cls_connection, "isVideoMirrored", (IMP)rodin_conn_get_mirrored, "B@:");
		rodin_add_method(g_cls_connection, "setVideoMirrored:", (IMP)rodin_conn_set_mirrored, "v@:B");
		rodin_add_method(g_cls_connection, "isVideoStabilizationSupported", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_connection, "preferredVideoStabilizationMode", (IMP)rodin_ret_zero_long, "q@:");
		rodin_add_method(g_cls_connection, "setPreferredVideoStabilizationMode:", (IMP)rodin_ret_noop_1, "v@:q");
		rodin_add_method(g_cls_connection, "activeVideoStabilizationMode", (IMP)rodin_ret_zero_long, "q@:");
		rodin_add_method(g_cls_connection, "videoMaxScaleAndCropFactor", (IMP)rodin_ret_1_0, "d@:");
		rodin_add_method(g_cls_connection, "videoScaleAndCropFactor", (IMP)rodin_ret_1_0, "d@:");
		rodin_add_method(g_cls_connection, "mediaType", (IMP)rodin_ret_vide_str, "@@:");
		rodin_add_method(g_cls_connection, "isLive", (IMP)rodin_ret_yes, "B@:");
		rodin_add_method(g_cls_connection, "sourceDeviceInput", (IMP)rodin_conn_source_input, "@@:");
		rodin_add_method(g_cls_connection, "sourceDevice", (IMP)rodin_conn_source_device, "@@:");
		objc_registerClassPair(g_cls_connection);
		rodin_fill_from_base(g_cls_connection, baseConn);
	}

	/* 7. RodinAVCaptureResolvedPhotoSettings */
	Class baseRes = objc_lookUpClass("AVCaptureResolvedPhotoSettings");
	g_cls_resolved_photo = objc_allocateClassPair(baseRes ? baseRes : nsObj, "RodinAVCaptureResolvedPhotoSettings", 0);
	if (g_cls_resolved_photo) {
		rodin_add_method(g_cls_resolved_photo, "init", (IMP)rodin_super_nsobject_init, "@@:");
		rodin_add_method(g_cls_resolved_photo, "dealloc", (IMP)rodin_super_nsobject_dealloc, "v@:");
		rodin_add_method(g_cls_resolved_photo, "uniqueID", (IMP)rodin_resolved_uid, "q@:");
		rodin_add_method(g_cls_resolved_photo, "photoDimensions", (IMP)rodin_resolved_dims, "{?=ii}@:");
		rodin_add_method(g_cls_resolved_photo, "previewDimensions", (IMP)rodin_resolved_dims, "{?=ii}@:");
		rodin_add_method(g_cls_resolved_photo, "livePhotoMovieDimensions", (IMP)rodin_resolved_zero_dims, "{?=ii}@:");
		rodin_add_method(g_cls_resolved_photo, "isFlashEnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_resolved_photo, "isRedEyeReductionEnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_resolved_photo, "isStillImageStabilizationEnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_resolved_photo, "isVirtualDeviceFusionEnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_resolved_photo, "isDualCameraFusionEnabled", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_resolved_photo, "expectedPhotoCount", (IMP)rodin_ret_one_long, "Q@:");
		rodin_add_method(g_cls_resolved_photo, "photoProcessingTimeRange", (IMP)rodin_resolved_time_range, "{?={?=qiIq}{?=qiIq}}@:");
		objc_registerClassPair(g_cls_resolved_photo);
		rodin_fill_from_base(g_cls_resolved_photo, baseRes);
	}

	/* 8. RodinAVCapturePhoto */
	Class basePhoto = objc_lookUpClass("AVCapturePhoto");
	g_cls_photo = objc_allocateClassPair(basePhoto ? basePhoto : nsObj, "RodinAVCapturePhoto", 0);
	if (g_cls_photo) {
		rodin_add_method(g_cls_photo, "init", (IMP)rodin_super_nsobject_init, "@@:");
		rodin_add_method(g_cls_photo, "dealloc", (IMP)rodin_photo_dealloc, "v@:");
		rodin_add_method(g_cls_photo, "fileDataRepresentation", (IMP)rodin_photo_file_data, "@@:");
		rodin_add_method(g_cls_photo, "fileDataRepresentationWithCustomizer:", (IMP)rodin_photo_file_data_cust, "@@:@");
		rodin_add_method(g_cls_photo, "CGImageRepresentation", (IMP)rodin_photo_cgimage, "^v@:");
		rodin_add_method(g_cls_photo, "cgImageRepresentation", (IMP)rodin_photo_cgimage, "^v@:");
		rodin_add_method(g_cls_photo, "previewCGImageRepresentation", (IMP)rodin_photo_cgimage, "^v@:");
		rodin_add_method(g_cls_photo, "pixelBuffer", (IMP)rodin_photo_pixelbuffer, "^v@:");
		rodin_add_method(g_cls_photo, "previewPixelBuffer", (IMP)rodin_photo_pixelbuffer, "^v@:");
		rodin_add_method(g_cls_photo, "metadata", (IMP)rodin_photo_metadata, "@@:");
		rodin_add_method(g_cls_photo, "timestamp", (IMP)rodin_photo_timestamp, "{?=qiIq}@:");
		rodin_add_method(g_cls_photo, "isRawPhoto", (IMP)rodin_ret_no, "B@:");
		rodin_add_method(g_cls_photo, "resolvedSettings", (IMP)rodin_photo_resolved, "@@:");
		rodin_add_method(g_cls_photo, "photoCount", (IMP)rodin_ret_one_long, "q@:");
		rodin_add_method(g_cls_photo, "sourceDeviceType", (IMP)rodin_ret_wide_type, "@@:");
		objc_registerClassPair(g_cls_photo);
		rodin_fill_from_base(g_cls_photo, basePhoto);
	}
}

/* ---- AVCaptureDevice / DiscoverySession / DeviceInput Swizzles ---- */

static IMP orig_auth_status;
static IMP orig_request_access;
static IMP orig_default_media;
static IMP orig_default_full;
static IMP orig_default_priv;
static IMP orig_devices_media;
static IMP orig_device_uid;
static IMP orig_disc_create;
static IMP orig_input_init;
static IMP orig_input_dealloc;
static IMP orig_input_device;
static IMP orig_input_ports;

static long
hook_auth_status(id self, SEL _cmd, id mediaType)
{
	if (is_video_or_mux_type(mediaType)) {
		return 3; /* AVAuthorizationStatusAuthorized */
	}
	if (orig_auth_status) {
		return ((long (*)(id, SEL, id))orig_auth_status)(self, _cmd, mediaType);
	}
	return 3;
}

static void
rodin_invoke_access_block(void *ctx)
{
	struct rodin_objc_block *blk = (struct rodin_objc_block *)ctx;
	if (blk) {
		if (blk->invoke) {
			((void (*)(void *, BOOL))blk->invoke)(blk, YES);
		}
		_Block_release(blk);
	}
}

static void
hook_request_access(id self, SEL _cmd, id mediaType, void *handler)
{
	if (is_video_or_mux_type(mediaType)) {
		if (handler) {
			void *copied = _Block_copy(handler);
			if (copied) {
				dispatch_async_f(dispatch_get_main_queue(), copied, rodin_invoke_access_block);
			}
		}
		return;
	}
	if (orig_request_access) {
		((void (*)(id, SEL, id, void *))orig_request_access)(self, _cmd, mediaType, handler);
	}
}

static id
rodin_devices_for_position(long position)
{
	rodin_ensure_av_subclasses();
	if (position == 1) {
		return make_nsarray_1(g_shared_back_device);
	}
	if (position == 2) {
		return make_nsarray_1(g_shared_front_device);
	}
	return make_nsarray_2(g_shared_back_device, g_shared_front_device);
}

static id
hook_default_media(id self, SEL _cmd, id mediaType)
{
	if (is_video_or_mux_type(mediaType)) {
		rodin_ensure_av_subclasses();
		return g_shared_back_device;
	}
	if (orig_default_media) {
		return ((id (*)(id, SEL, id))orig_default_media)(self, _cmd, mediaType);
	}
	return nil;
}

static id
hook_default_full(id self, SEL _cmd, id deviceType, id mediaType, long position)
{
	const char *dt = nsstr_utf8(deviceType);
	bool is_cam_type = dt && (strstr(dt, "Camera") != NULL || strstr(dt, "Video") != NULL);
	if (is_video_or_mux_type(mediaType) || is_cam_type) {
		rodin_ensure_av_subclasses();
		return (position == 2) ? g_shared_front_device : g_shared_back_device;
	}
	if (orig_default_full) {
		return ((id (*)(id, SEL, id, id, long))orig_default_full)(self, _cmd, deviceType, mediaType, position);
	}
	return nil;
}

static id
hook_default_priv(id self, SEL _cmd, id deviceType, id mediaType, long position, BOOL allowAny)
{
	(void)allowAny;
	const char *dt = nsstr_utf8(deviceType);
	bool is_cam_type = dt && (strstr(dt, "Camera") != NULL || strstr(dt, "Video") != NULL);
	if (is_video_or_mux_type(mediaType) || is_cam_type) {
		rodin_ensure_av_subclasses();
		return (position == 2) ? g_shared_front_device : g_shared_back_device;
	}
	if (orig_default_priv) {
		return ((id (*)(id, SEL, id, id, long, BOOL))orig_default_priv)(
		    self, _cmd, deviceType, mediaType, position, allowAny);
	}
	return nil;
}

static id
hook_devices_all(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return rodin_devices_for_position(0);
}

static id
hook_devices_media(id self, SEL _cmd, id mediaType)
{
	if (is_video_or_mux_type(mediaType)) {
		return rodin_devices_for_position(0);
	}
	if (orig_devices_media) {
		return ((id (*)(id, SEL, id))orig_devices_media)(self, _cmd, mediaType);
	}
	return rodin_ret_empty_array(self, _cmd);
}

static id
hook_devices_priv_filter(id self, SEL _cmd, id deviceTypes, id mediaType, long position)
{
	(void)self;
	(void)_cmd;
	(void)deviceTypes;
	if (is_video_or_mux_type(mediaType)) {
		return rodin_devices_for_position(position);
	}
	return rodin_ret_empty_array(self, _cmd);
}

static id
hook_device_with_uid(id self, SEL _cmd, id uid)
{
	const char *s = nsstr_utf8(uid);
	if (s) {
		rodin_ensure_av_subclasses();
		if (strcmp(s, "com.rodin.camera.back") == 0 ||
		    strcmp(s, "com.hakios.cam.back") == 0 ||
		    strstr(s, "built-in_video:0") != NULL) {
			return g_shared_back_device;
		}
		if (strcmp(s, "com.rodin.camera.front") == 0 ||
		    strcmp(s, "com.hakios.cam.front") == 0 ||
		    strstr(s, "built-in_video:1") != NULL) {
			return g_shared_front_device;
		}
	}
	if (orig_device_uid) {
		return ((id (*)(id, SEL, id))orig_device_uid)(self, _cmd, uid);
	}
	return nil;
}

static id
hook_disc_create(id self, SEL _cmd, id deviceTypes, id mediaType, long position)
{
	rodin_ensure_av_subclasses();
	id session = nil;
	if (orig_disc_create) {
		session = ((id (*)(id, SEL, id, id, long))orig_disc_create)(self, _cmd, deviceTypes, mediaType, position);
	}
	if (!session) {
		Class discCls = objc_lookUpClass("AVCaptureDeviceDiscoverySession");
		if (discCls) {
			session = rodin_super_nsobject_init(msg_id_0((id)discCls, "alloc"), sel_registerName("init"));
			session = msg_id_0(session, "autorelease");
		}
	}
	if (session && is_video_or_mux_type(mediaType)) {
		objc_setAssociatedObject(session, &kKeyDiscPosition,
		    make_nsnumber_int(position), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return session;
}

static id
hook_disc_devices(id self, SEL _cmd)
{
	(void)_cmd;
	id posNum = objc_getAssociatedObject(self, &kKeyDiscPosition);
	long pos = posNum ? ((long (*)(id, SEL))objc_msgSend)(posNum, sel_registerName("integerValue")) : 0;
	return rodin_devices_for_position(pos);
}

static bool
rodin_is_our_device(id dev)
{
	/* key-value observing gives the device a subclass of ours at run time */
	for (Class c = dev ? object_getClass(dev) : Nil; c && g_cls_device; c = class_getSuperclass(c)) {
		if (c == g_cls_device) {
			return true;
		}
	}
	return false;
}

static bool
rodin_is_our_input(id inp)
{
	return inp && objc_getAssociatedObject(inp, &kKeyInputIsRodin) != nil;
}

static id
hook_input_class_create(id self, SEL _cmd, id device, id *outError)
{
	(void)_cmd;
	id alloced = msg_id_0(self, "alloc");
	if (!alloced) {
		return nil;
	}
	id inited = ((id (*)(id, SEL, id, id *))objc_msgSend)(
	    alloced, sel_registerName("initWithDevice:error:"), device, outError);
	return msg_id_0(inited, "autorelease");
}

static id
hook_input_init(id self, SEL _cmd, id device, id *outError)
{
	rodin_ensure_av_subclasses();
	if (!rodin_is_our_device(device)) {
		if (orig_input_init) {
			return ((id (*)(id, SEL, id, id *))orig_input_init)(self, _cmd, device, outError);
		}
		return nil;
	}
	if (outError) {
		*outError = nil;
	}
	self = rodin_super_nsobject_init(self, sel_registerName("init"));
	if (!self) {
		return nil;
	}
	if (g_cls_input) {
		(void)object_setClass(self, g_cls_input);
	}
	objc_setAssociatedObject(self, &kKeyInputIsRodin, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	objc_setAssociatedObject(self, &kKeyInputDevice, device, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

	if (g_cls_input_port) {
		id port = rodin_super_nsobject_init(msg_id_0((id)g_cls_input_port, "alloc"), sel_registerName("init"));
		if (port) {
			long pos = rodin_dev_position(device, sel_registerName("position"));
			objc_setAssociatedObject(port, &kKeyPortInput, self, OBJC_ASSOCIATION_ASSIGN);
			objc_setAssociatedObject(port, &kKeyPortPos, make_nsnumber_int(pos), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			objc_setAssociatedObject(self, &kKeyInputPorts, make_nsarray_1(port), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			msg_void_0(port, "release");
		}
	}
	return self;
}

static void
hook_input_dealloc(id self, SEL _cmd)
{
	if (rodin_is_our_input(self)) {
		rodin_super_nsobject_dealloc(self, _cmd);
		return;
	}
	if (orig_input_dealloc) {
		((void (*)(id, SEL))orig_input_dealloc)(self, _cmd);
	}
}

static id
hook_input_device(id self, SEL _cmd)
{
	if (rodin_is_our_input(self)) {
		return objc_getAssociatedObject(self, &kKeyInputDevice);
	}
	return orig_input_device ? ((id (*)(id, SEL))orig_input_device)(self, _cmd) : nil;
}

static id
hook_input_ports(id self, SEL _cmd)
{
	if (rodin_is_our_input(self)) {
		id p = objc_getAssociatedObject(self, &kKeyInputPorts);
		return p ? p : rodin_ret_empty_array(self, _cmd);
	}
	return orig_input_ports ? ((id (*)(id, SEL))orig_input_ports)(self, _cmd) : rodin_ret_empty_array(self, _cmd);
}

static id
rodin_input_ports_with(id self, SEL _cmd, id mediaType, id deviceType, long position)
{
	(void)deviceType; (void)position;
	if (mediaType && !CFEqual((CFTypeRef)mediaType, CFSTR("vide"))) {
		return rodin_ret_empty_array(self, _cmd);
	}
	return hook_input_ports(self, _cmd);
}

/* ---- AVCaptureSession State & Swizzles (Fixes -[AVCaptureSession _buildAndRunGraph:] Crash) ---- */

static const char kKeySessionInfo;
static const char kKeyPreviewSession;
static const char kKeyPreviewSublayer;
static const char kKeyPreviewConn;
static const char kKeyPreviewGravity;
static const char kKeyVideoOutInfo;

struct rodin_session_info {
	pthread_mutex_t lock;
	id session_unretained;
	CFMutableArrayRef inputs;
	CFMutableArrayRef outputs;
	CFMutableArrayRef preview_layers; /* non-retaining */
	CFStringRef preset;
	int config_depth;
	bool running;
};

struct rodin_video_out_info {
	pthread_mutex_t lock;
	id delegate_unretained;
	dispatch_queue_t queue;
	CFDictionaryRef video_settings;
	uint32_t requested_pixfmt;
	bool frame_in_flight;
};

static Class g_cls_box;

typedef void (*rodin_box_dtor_fn)(void *);

struct rodin_c_box_ivars {
	void *ptr;
	rodin_box_dtor_fn dtor;
};

static void
rodin_box_dealloc(id self, SEL _cmd)
{
	struct rodin_c_box_ivars *iv = (struct rodin_c_box_ivars *)object_getIndexedIvars(self);
	if (iv && iv->ptr && iv->dtor) {
		void *p = iv->ptr;
		rodin_box_dtor_fn fn = iv->dtor;
		iv->ptr = NULL;
		iv->dtor = NULL;
		fn(p);
	}
	rodin_super_nsobject_dealloc(self, _cmd);
}

static id
rodin_wrap_c_box(void *ptr, rodin_box_dtor_fn dtor)
{
	if (!g_cls_box) {
		Class nsObj = objc_getClass("NSObject");
		if (!nsObj) return nil;
		g_cls_box = objc_allocateClassPair(nsObj, "RodinCamCBox", sizeof(struct rodin_c_box_ivars));
		if (g_cls_box) {
			rodin_add_method(g_cls_box, "init", (IMP)rodin_super_nsobject_init, "@@:");
			rodin_add_method(g_cls_box, "dealloc", (IMP)rodin_box_dealloc, "v@:");
			objc_registerClassPair(g_cls_box);
		}
	}
	if (!g_cls_box) return nil;
	id box = class_createInstance(g_cls_box, sizeof(struct rodin_c_box_ivars));
	box = rodin_super_nsobject_init(box, sel_registerName("init"));
	if (!box) return nil;
	struct rodin_c_box_ivars *iv = (struct rodin_c_box_ivars *)object_getIndexedIvars(box);
	if (iv) {
		iv->ptr = ptr;
		iv->dtor = dtor;
	}
	return msg_id_0(box, "autorelease");
}

static void *
rodin_unwrap_c_box(id box)
{
	if (!box) return NULL;
	struct rodin_c_box_ivars *iv = (struct rodin_c_box_ivars *)object_getIndexedIvars(box);
	return iv ? iv->ptr : NULL;
}

static void rodin_pump_remove_session(struct rodin_session_info *info);

static void
rodin_session_info_dtor(void *ptr)
{
	struct rodin_session_info *info = (struct rodin_session_info *)ptr;
	if (!info) return;
	rodin_pump_remove_session(info);
	if (info->inputs) CFRelease(info->inputs);
	if (info->outputs) CFRelease(info->outputs);
	if (info->preview_layers) CFRelease(info->preview_layers);
	if (info->preset) CFRelease(info->preset);
	pthread_mutex_destroy(&info->lock);
	free(info);
}

static struct rodin_session_info *
rodin_get_session_info(id session, bool create)
{
	if (!session) return NULL;
	id box = objc_getAssociatedObject(session, &kKeySessionInfo);
	struct rodin_session_info *info = (struct rodin_session_info *)rodin_unwrap_c_box(box);
	if (!info && create) {
		info = (struct rodin_session_info *)calloc(1, sizeof(*info));
		if (!info) return NULL;
		pthread_mutex_init(&info->lock, NULL);
		info->session_unretained = session;
		info->inputs = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
		info->outputs = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
		info->preview_layers = CFArrayCreateMutable(NULL, 0, NULL);
		info->preset = (CFStringRef)CFRetain(CFSTR("AVCaptureSessionPresetHigh"));
		box = rodin_wrap_c_box(info, rodin_session_info_dtor);
		objc_setAssociatedObject(session, &kKeySessionInfo, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return info;
}

static void
rodin_pump_add_session(struct rodin_session_info *info)
{
	pthread_mutex_lock(&g_pump.lock);
	if (!g_pump.active_sessions) {
		g_pump.active_sessions = CFArrayCreateMutable(NULL, 0, NULL);
	}
	CFIndex n = CFArrayGetCount(g_pump.active_sessions);
	bool found = false;
	for (CFIndex i = 0; i < n; i++) {
		if (CFArrayGetValueAtIndex(g_pump.active_sessions, i) == info) {
			found = true;
			break;
		}
	}
	if (!found) {
		CFArrayAppendValue(g_pump.active_sessions, info);
	}
	rodin_pump_open_device_locked();
	if (!g_pump.thread_running) {
		g_pump.stop_requested = false;
		if (pthread_create(&g_pump.thread, NULL, rodin_capture_pump_main, NULL) == 0) {
			g_pump.thread_running = true;
		}
	}
	pthread_mutex_unlock(&g_pump.lock);
}

static void
rodin_pump_remove_session(struct rodin_session_info *info)
{
	pthread_t join_thread = 0;
	bool should_join = false;

	pthread_mutex_lock(&g_pump.lock);
	if (g_pump.active_sessions) {
		CFIndex n = CFArrayGetCount(g_pump.active_sessions);
		for (CFIndex i = n - 1; i >= 0; i--) {
			if (CFArrayGetValueAtIndex(g_pump.active_sessions, i) == info) {
				CFArrayRemoveValueAtIndex(g_pump.active_sessions, i);
			}
		}
		if (CFArrayGetCount(g_pump.active_sessions) == 0 && g_pump.thread_running) {
			g_pump.stop_requested = true;
			join_thread = g_pump.thread;
			g_pump.thread_running = false;
			should_join = true;
		}
	}
	pthread_mutex_unlock(&g_pump.lock);

	if (should_join) {
		pthread_join(join_thread, NULL);
		pthread_mutex_lock(&g_pump.lock);
		if (!g_pump.active_sessions || CFArrayGetCount(g_pump.active_sessions) == 0) {
			rodin_pump_close_device_locked();
		}
		pthread_mutex_unlock(&g_pump.lock);
	}
}

static bool
rodin_any_session_wants_front(void)
{
	bool front = false;
	pthread_mutex_lock(&g_pump.lock);
	if (g_pump.active_sessions) {
		CFIndex sc = CFArrayGetCount(g_pump.active_sessions);
		for (CFIndex i = 0; i < sc && !front; i++) {
			struct rodin_session_info *s = (struct rodin_session_info *)CFArrayGetValueAtIndex(g_pump.active_sessions, i);
			pthread_mutex_lock(&s->lock);
			CFIndex ic = s->inputs ? CFArrayGetCount(s->inputs) : 0;
			for (CFIndex j = 0; j < ic; j++) {
				id inp = (id)CFArrayGetValueAtIndex(s->inputs, j);
				id dev = rodin_is_our_input(inp) ? objc_getAssociatedObject(inp, &kKeyInputDevice) : nil;
				if (dev && rodin_dev_is_front(dev)) {
					front = true;
					break;
				}
			}
			pthread_mutex_unlock(&s->lock);
		}
	}
	pthread_mutex_unlock(&g_pump.lock);
	return front;
}

static id
rodin_ensure_output_connection(id output, id ports)
{
	rodin_ensure_av_subclasses();
	id conn = objc_getAssociatedObject(output, &kKeyOutputConn);
	if (!conn) {
		conn = rodin_make_connection(output, nil, ports);
		if (conn) {
			objc_setAssociatedObject(output, &kKeyOutputConn, conn, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
	} else if (ports) {
		objc_setAssociatedObject(conn, &kKeyConnPorts, ports, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return conn;
}

static id
rodin_session_first_video_ports_locked(struct rodin_session_info *info)
{
	if (!info || !info->inputs) return nil;
	CFIndex n = CFArrayGetCount(info->inputs);
	for (CFIndex i = 0; i < n; i++) {
		id inp = (id)CFArrayGetValueAtIndex(info->inputs, i);
		if (rodin_is_our_input(inp)) {
			return objc_getAssociatedObject(inp, &kKeyInputPorts);
		}
	}
	return nil;
}

static BOOL hook_session_can_set_preset(id self, SEL _cmd, id preset)
{
	(void)self; (void)_cmd;
	return preset != nil ? YES : NO;
}

static id hook_session_get_preset(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_session_info *info = rodin_get_session_info(self, true);
	if (!info) return (id)CFSTR("AVCaptureSessionPresetHigh");
	pthread_mutex_lock(&info->lock);
	id p = (id)info->preset;
	pthread_mutex_unlock(&info->lock);
	return p;
}

static void hook_session_set_preset(id self, SEL _cmd, id preset)
{
	(void)_cmd;
	if (!preset) return;
	struct rodin_session_info *info = rodin_get_session_info(self, true);
	if (!info) return;
	pthread_mutex_lock(&info->lock);
	CFRetain((CFTypeRef)preset);
	if (info->preset) CFRelease(info->preset);
	info->preset = (CFStringRef)preset;
	pthread_mutex_unlock(&info->lock);
}

static BOOL hook_session_can_add_obj(id self, SEL _cmd, id obj)
{
	(void)self; (void)_cmd;
	return obj != nil ? YES : NO;
}

static id hook_session_inputs(id self, SEL _cmd)
{
	struct rodin_session_info *info = rodin_get_session_info(self, true);
	if (!info) return rodin_ret_empty_array(self, _cmd);
	pthread_mutex_lock(&info->lock);
	id copy = msg_id_0((id)info->inputs, "copy");
	pthread_mutex_unlock(&info->lock);
	return msg_id_0(copy, "autorelease");
}

static void hook_session_add_input(id self, SEL _cmd, id input)
{
	(void)_cmd;
	if (!input) return;
	struct rodin_session_info *info = rodin_get_session_info(self, true);
	if (!info) return;
	pthread_mutex_lock(&info->lock);
	CFIndex n = CFArrayGetCount(info->inputs);
	bool exists = false;
	for (CFIndex i = 0; i < n; i++) {
		if (CFArrayGetValueAtIndex(info->inputs, i) == input) {
			exists = true;
			break;
		}
	}
	if (!exists) {
		CFArrayAppendValue(info->inputs, input);
	}
	id ports = rodin_session_first_video_ports_locked(info);
	CFIndex oc = CFArrayGetCount(info->outputs);
	for (CFIndex i = 0; i < oc; i++) {
		rodin_ensure_output_connection((id)CFArrayGetValueAtIndex(info->outputs, i), ports);
	}
	pthread_mutex_unlock(&info->lock);
}

static void hook_session_remove_input(id self, SEL _cmd, id input)
{
	(void)_cmd;
	if (!input) return;
	struct rodin_session_info *info = rodin_get_session_info(self, false);
	if (!info) return;
	pthread_mutex_lock(&info->lock);
	CFIndex n = CFArrayGetCount(info->inputs);
	for (CFIndex i = n - 1; i >= 0; i--) {
		if (CFArrayGetValueAtIndex(info->inputs, i) == input) {
			CFArrayRemoveValueAtIndex(info->inputs, i);
		}
	}
	pthread_mutex_unlock(&info->lock);
}

static id hook_session_outputs(id self, SEL _cmd)
{
	struct rodin_session_info *info = rodin_get_session_info(self, true);
	if (!info) return rodin_ret_empty_array(self, _cmd);
	pthread_mutex_lock(&info->lock);
	id copy = msg_id_0((id)info->outputs, "copy");
	pthread_mutex_unlock(&info->lock);
	return msg_id_0(copy, "autorelease");
}

static void hook_session_add_output(id self, SEL _cmd, id output)
{
	(void)_cmd;
	if (!output) return;
	struct rodin_session_info *info = rodin_get_session_info(self, true);
	if (!info) return;
	pthread_mutex_lock(&info->lock);
	CFIndex n = CFArrayGetCount(info->outputs);
	bool exists = false;
	for (CFIndex i = 0; i < n; i++) {
		if (CFArrayGetValueAtIndex(info->outputs, i) == output) {
			exists = true;
			break;
		}
	}
	if (!exists) {
		CFArrayAppendValue(info->outputs, output);
	}
	id ports = rodin_session_first_video_ports_locked(info);
	rodin_ensure_output_connection(output, ports);
	pthread_mutex_unlock(&info->lock);
}

static void hook_session_remove_output(id self, SEL _cmd, id output)
{
	(void)_cmd;
	if (!output) return;
	struct rodin_session_info *info = rodin_get_session_info(self, false);
	if (!info) return;
	pthread_mutex_lock(&info->lock);
	CFIndex n = CFArrayGetCount(info->outputs);
	for (CFIndex i = n - 1; i >= 0; i--) {
		if (CFArrayGetValueAtIndex(info->outputs, i) == output) {
			CFArrayRemoveValueAtIndex(info->outputs, i);
		}
	}
	pthread_mutex_unlock(&info->lock);
}

static id hook_session_connections(id self, SEL _cmd)
{
	struct rodin_session_info *info = rodin_get_session_info(self, false);
	if (!info) return rodin_ret_empty_array(self, _cmd);
	CFMutableArrayRef arr = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	pthread_mutex_lock(&info->lock);
	CFIndex oc = CFArrayGetCount(info->outputs);
	for (CFIndex i = 0; i < oc; i++) {
		id c = objc_getAssociatedObject((id)CFArrayGetValueAtIndex(info->outputs, i), &kKeyOutputConn);
		if (c) CFArrayAppendValue(arr, c);
	}
	CFIndex pc = CFArrayGetCount(info->preview_layers);
	for (CFIndex i = 0; i < pc; i++) {
		id c = objc_getAssociatedObject((id)CFArrayGetValueAtIndex(info->preview_layers, i), &kKeyPreviewConn);
		if (c) CFArrayAppendValue(arr, c);
	}
	pthread_mutex_unlock(&info->lock);
	return msg_id_0((id)arr, "autorelease");
}

static void hook_session_begin_cfg(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_session_info *info = rodin_get_session_info(self, true);
	if (!info) return;
	pthread_mutex_lock(&info->lock);
	info->config_depth++;
	pthread_mutex_unlock(&info->lock);
}

static void hook_session_commit_cfg(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_session_info *info = rodin_get_session_info(self, true);
	if (!info) return;
	pthread_mutex_lock(&info->lock);
	if (info->config_depth > 0) {
		info->config_depth--;
	}
	pthread_mutex_unlock(&info->lock);
}

static BOOL hook_session_build_graph_noop(id self, SEL _cmd, BOOL running)
{
	(void)self; (void)_cmd; (void)running;
	return YES;
}

struct rodin_notif_ctx {
	id session;
	CFStringRef name;
};

static void
rodin_post_notif_main(void *p)
{
	struct rodin_notif_ctx *ctx = (struct rodin_notif_ctx *)p;
	Class ncCls = objc_getClass("NSNotificationCenter");
	if (ncCls && ctx->session && ctx->name) {
		id nc = msg_id_0((id)ncCls, "defaultCenter");
		((void (*)(id, SEL, id, id))objc_msgSend)(
		    nc, sel_registerName("postNotificationName:object:"), (id)ctx->name, ctx->session);
	}
	if (ctx->session) msg_void_0(ctx->session, "release");
	free(ctx);
}

static void
rodin_post_session_notification(id session, CFStringRef name)
{
	struct rodin_notif_ctx *ctx = (struct rodin_notif_ctx *)calloc(1, sizeof(*ctx));
	if (!ctx) return;
	ctx->session = msg_id_0(session, "retain");
	ctx->name = name;
	dispatch_async_f(dispatch_get_main_queue(), ctx, rodin_post_notif_main);
}

static void hook_session_start_running(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_session_info *info = rodin_get_session_info(self, true);
	if (!info) return;

	pthread_mutex_lock(&info->lock);
	bool already = info->running;
	pthread_mutex_unlock(&info->lock);
	if (already) return;

	msg_void_1(self, "willChangeValueForKey:", (id)CFSTR("running"));
	pthread_mutex_lock(&info->lock);
	info->running = true;
	pthread_mutex_unlock(&info->lock);
	msg_void_1(self, "didChangeValueForKey:", (id)CFSTR("running"));

	rodin_pump_add_session(info);
	rodin_post_session_notification(self, CFSTR("AVCaptureSessionDidStartRunningNotification"));
}

static void hook_session_stop_running(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_session_info *info = rodin_get_session_info(self, false);
	if (!info) return;

	pthread_mutex_lock(&info->lock);
	bool was_running = info->running;
	pthread_mutex_unlock(&info->lock);
	if (!was_running) return;

	rodin_pump_remove_session(info);

	msg_void_1(self, "willChangeValueForKey:", (id)CFSTR("running"));
	pthread_mutex_lock(&info->lock);
	info->running = false;
	pthread_mutex_unlock(&info->lock);
	msg_void_1(self, "didChangeValueForKey:", (id)CFSTR("running"));

	rodin_post_session_notification(self, CFSTR("AVCaptureSessionDidStopRunningNotification"));
}

static BOOL hook_session_is_running(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_session_info *info = rodin_get_session_info(self, false);
	if (!info) return NO;
	pthread_mutex_lock(&info->lock);
	bool r = info->running;
	pthread_mutex_unlock(&info->lock);
	return r ? YES : NO;
}

/* ---- AVCaptureVideoPreviewLayer Swizzles ---- */

static IMP orig_preview_init_session;
static IMP orig_preview_layout;
static IMP orig_preview_dealloc;

static id
rodin_map_ca_gravity(id avGravity)
{
	const char *s = nsstr_utf8(avGravity);
	if (!s) {
		return (id)CFSTR("resizeAspectFill");
	}
	if (strstr(s, "ResizeAspectFill") != NULL || strcmp(s, "resizeAspectFill") == 0) {
		return (id)CFSTR("resizeAspectFill");
	}
	if (strstr(s, "ResizeAspect") != NULL || strcmp(s, "resizeAspect") == 0) {
		return (id)CFSTR("resizeAspect");
	}
	if (strstr(s, "Resize") != NULL || strcmp(s, "resize") == 0) {
		return (id)CFSTR("resize");
	}
	return (id)CFSTR("resizeAspectFill");
}

static id
rodin_ensure_preview_sublayer(id previewLayer)
{
	id sub = objc_getAssociatedObject(previewLayer, &kKeyPreviewSublayer);
	if (sub) {
		return sub;
	}
	Class caCls = objc_lookUpClass("CALayer");
	if (!caCls) {
		return nil;
	}
	sub = msg_id_0((id)caCls, "layer");
	if (!sub) {
		return nil;
	}
	msg_void_bool(previewLayer, "setMasksToBounds:", YES);
	msg_void_bool(sub, "setMasksToBounds:", YES);
	id grav = objc_getAssociatedObject(previewLayer, &kKeyPreviewGravity);
	msg_void_1(sub, "setContentsGravity:", rodin_map_ca_gravity(grav));

	/* Disable implicit 250ms CoreAnimation transitions on contents/bounds/position */
	Class nullCls = objc_getClass("NSNull");
	Class dictCls = objc_getClass("NSDictionary");
	if (nullCls && dictCls) {
		id nul = msg_id_0((id)nullCls, "null");
		id keys[4] = {
			(id)CFSTR("contents"), (id)CFSTR("bounds"),
			(id)CFSTR("position"), (id)CFSTR("sublayers")
		};
		id vals[4] = { nul, nul, nul, nul };
		id actions = ((id (*)(id, SEL, const id *, const id *, unsigned long))objc_msgSend)(
		    (id)dictCls, sel_registerName("dictionaryWithObjects:forKeys:count:"), vals, keys, 4ul);
		if (actions) {
			msg_void_1(sub, "setActions:", actions);
		}
	}

	rodin_rect bounds = ((rodin_rect (*)(id, SEL))objc_msgSend)(previewLayer, sel_registerName("bounds"));
	((void (*)(id, SEL, rodin_rect))objc_msgSend)(sub, sel_registerName("setFrame:"), bounds);
	((void (*)(id, SEL, id, unsigned int))objc_msgSend)(
	    previewLayer, sel_registerName("insertSublayer:atIndex:"), sub, 0u);
	objc_setAssociatedObject(previewLayer, &kKeyPreviewSublayer, sub, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	return sub;
}

static void
rodin_detach_preview_from_session(id previewLayer)
{
	id oldSession = objc_getAssociatedObject(previewLayer, &kKeyPreviewSession);
	if (oldSession) {
		struct rodin_session_info *info = rodin_get_session_info(oldSession, false);
		if (info) {
			pthread_mutex_lock(&info->lock);
			CFIndex n = CFArrayGetCount(info->preview_layers);
			for (CFIndex i = n - 1; i >= 0; i--) {
				if (CFArrayGetValueAtIndex(info->preview_layers, i) == previewLayer) {
					CFArrayRemoveValueAtIndex(info->preview_layers, i);
				}
			}
			pthread_mutex_unlock(&info->lock);
		}
		objc_setAssociatedObject(previewLayer, &kKeyPreviewSession, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
}

static void
hook_preview_set_session(id self, SEL _cmd, id session)
{
	(void)_cmd;
	rodin_ensure_av_subclasses();
	rodin_detach_preview_from_session(self);
	(void)rodin_ensure_preview_sublayer(self);

	if (!objc_getAssociatedObject(self, &kKeyPreviewConn)) {
		id conn = rodin_make_connection(nil, self, nil);
		if (conn) {
			objc_setAssociatedObject(self, &kKeyPreviewConn, conn, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
	}

	if (session) {
		objc_setAssociatedObject(self, &kKeyPreviewSession, session, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		struct rodin_session_info *info = rodin_get_session_info(session, true);
		if (info) {
			pthread_mutex_lock(&info->lock);
			CFIndex n = CFArrayGetCount(info->preview_layers);
			bool exists = false;
			for (CFIndex i = 0; i < n; i++) {
				if (CFArrayGetValueAtIndex(info->preview_layers, i) == self) {
					exists = true;
					break;
				}
			}
			if (!exists) {
				CFArrayAppendValue(info->preview_layers, self);
			}
			pthread_mutex_unlock(&info->lock);
		}
	}
}

static id
hook_preview_init_session(id self, SEL _cmd, id session)
{
	/* Initialize CALayer/AVCaptureVideoPreviewLayer internals safely with nil session, then attach ours */
	if (orig_preview_init_session) {
		self = ((id (*)(id, SEL, id))orig_preview_init_session)(self, _cmd, nil);
	} else {
		struct objc_super sup = { self, objc_getClass("CALayer") };
		self = ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("init"));
	}
	if (self) {
		objc_setAssociatedObject(self, &kKeyPreviewGravity,
		    (id)CFSTR("AVLayerVideoGravityResizeAspectFill"), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		hook_preview_set_session(self, sel_registerName("setSession:"), session);
	}
	return self;
}

static id
hook_preview_session(id self, SEL _cmd)
{
	(void)_cmd;
	return objc_getAssociatedObject(self, &kKeyPreviewSession);
}

static id
hook_preview_connection(id self, SEL _cmd)
{
	(void)_cmd;
	rodin_ensure_av_subclasses();
	id conn = objc_getAssociatedObject(self, &kKeyPreviewConn);
	if (!conn) {
		conn = rodin_make_connection(nil, self, nil);
		if (conn) {
			objc_setAssociatedObject(self, &kKeyPreviewConn, conn, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
	}
	return conn;
}

static id
hook_preview_get_gravity(id self, SEL _cmd)
{
	(void)_cmd;
	id g = objc_getAssociatedObject(self, &kKeyPreviewGravity);
	return g ? g : (id)CFSTR("AVLayerVideoGravityResizeAspectFill");
}

static void
hook_preview_set_gravity(id self, SEL _cmd, id grav)
{
	(void)_cmd;
	if (!grav) return;
	id copy = msg_id_0(grav, "copy");
	objc_setAssociatedObject(self, &kKeyPreviewGravity, copy, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	msg_void_0(copy, "release");
	id sub = objc_getAssociatedObject(self, &kKeyPreviewSublayer);
	if (sub) {
		msg_void_1(sub, "setContentsGravity:", rodin_map_ca_gravity(grav));
	}
}

static void
hook_preview_layout(id self, SEL _cmd)
{
	if (orig_preview_layout) {
		((void (*)(id, SEL))orig_preview_layout)(self, _cmd);
	}
	id sub = rodin_ensure_preview_sublayer(self);
	if (sub) {
		rodin_rect b = ((rodin_rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("bounds"));
		((void (*)(id, SEL, rodin_rect))objc_msgSend)(sub, sel_registerName("setFrame:"), b);
	}
}

static rodin_pt
hook_preview_device_pt(id self, SEL _cmd, rodin_pt layerPt)
{
	(void)_cmd;
	rodin_rect b = ((rodin_rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("bounds"));
	double x = (b.size.width > 1.0) ? (layerPt.x / b.size.width) : 0.5;
	double y = (b.size.height > 1.0) ? (layerPt.y / b.size.height) : 0.5;
	if (x < 0.0) x = 0.0; else if (x > 1.0) x = 1.0;
	if (y < 0.0) y = 0.0; else if (y > 1.0) y = 1.0;
	return (rodin_pt){ x, y };
}

static rodin_pt
hook_preview_layer_pt(id self, SEL _cmd, rodin_pt devPt)
{
	(void)_cmd;
	rodin_rect b = ((rodin_rect (*)(id, SEL))objc_msgSend)(self, sel_registerName("bounds"));
	return (rodin_pt){ devPt.x * b.size.width, devPt.y * b.size.height };
}

static void
hook_preview_dealloc(id self, SEL _cmd)
{
	rodin_detach_preview_from_session(self);
	if (orig_preview_dealloc) {
		((void (*)(id, SEL))orig_preview_dealloc)(self, _cmd);
	}
}

/* ---- AVCaptureOutput / VideoDataOutput / PhotoOutput / StillImageOutput Swizzles ---- */

static IMP orig_video_out_dealloc;
static IMP orig_still_jpeg_nsdata;

static id
hook_output_connections(id self, SEL _cmd)
{
	(void)_cmd;
	id conn = rodin_ensure_output_connection(self, nil);
	return conn ? make_nsarray_1(conn) : rodin_ret_empty_array(self, _cmd);
}

static id
hook_output_conn_media(id self, SEL _cmd, id mediaType)
{
	(void)_cmd;
	if (is_video_or_mux_type(mediaType)) {
		return rodin_ensure_output_connection(self, nil);
	}
	return nil;
}

static void
rodin_video_out_dtor(void *ptr)
{
	struct rodin_video_out_info *vi = (struct rodin_video_out_info *)ptr;
	if (!vi) return;
	if (vi->queue) dispatch_release(vi->queue);
	if (vi->video_settings) CFRelease(vi->video_settings);
	pthread_mutex_destroy(&vi->lock);
	free(vi);
}

static struct rodin_video_out_info *
rodin_get_video_out_info(id outObj, bool create)
{
	if (!outObj) return NULL;
	id box = objc_getAssociatedObject(outObj, &kKeyVideoOutInfo);
	struct rodin_video_out_info *vi = (struct rodin_video_out_info *)rodin_unwrap_c_box(box);
	if (!vi && create) {
		vi = (struct rodin_video_out_info *)calloc(1, sizeof(*vi));
		if (!vi) return NULL;
		pthread_mutex_init(&vi->lock, NULL);
		vi->requested_pixfmt = kRodinPixelFormat32BGRA;
		box = rodin_wrap_c_box(vi, rodin_video_out_dtor);
		objc_setAssociatedObject(outObj, &kKeyVideoOutInfo, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return vi;
}

static void
hook_video_set_delegate(id self, SEL _cmd, id delegate, dispatch_queue_t queue)
{
	(void)_cmd;
	struct rodin_video_out_info *vi = rodin_get_video_out_info(self, true);
	if (!vi) return;
	pthread_mutex_lock(&vi->lock);
	vi->delegate_unretained = delegate;
	if (queue) dispatch_retain(queue);
	if (vi->queue) dispatch_release(vi->queue);
	vi->queue = queue;
	pthread_mutex_unlock(&vi->lock);
}

static id
hook_video_get_delegate(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_video_out_info *vi = rodin_get_video_out_info(self, false);
	if (!vi) return nil;
	pthread_mutex_lock(&vi->lock);
	id d = vi->delegate_unretained;
	pthread_mutex_unlock(&vi->lock);
	return d;
}

static dispatch_queue_t
hook_video_get_queue(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_video_out_info *vi = rodin_get_video_out_info(self, false);
	if (!vi) return NULL;
	pthread_mutex_lock(&vi->lock);
	dispatch_queue_t q = vi->queue;
	pthread_mutex_unlock(&vi->lock);
	return q;
}

static id
hook_video_get_settings(id self, SEL _cmd)
{
	(void)_cmd;
	struct rodin_video_out_info *vi = rodin_get_video_out_info(self, false);
	if (vi && vi->video_settings) {
		return (id)vi->video_settings;
	}
	Class dictCls = objc_getClass("NSDictionary");
	if (!dictCls) return nil;
	return ((id (*)(id, SEL, id, id))objc_msgSend)((id)dictCls,
	    sel_registerName("dictionaryWithObject:forKey:"),
	    make_nsnumber_int((long)kRodinPixelFormat32BGRA), (id)CFSTR("PixelFormatType"));
}

static void
hook_video_set_settings(id self, SEL _cmd, id settings)
{
	(void)_cmd;
	struct rodin_video_out_info *vi = rodin_get_video_out_info(self, true);
	if (!vi) return;
	pthread_mutex_lock(&vi->lock);
	if (vi->video_settings) {
		CFRelease(vi->video_settings);
		vi->video_settings = NULL;
	}
	vi->requested_pixfmt = kRodinPixelFormat32BGRA;
	if (settings) {
		id copy = msg_id_0(settings, "copy");
		vi->video_settings = (CFDictionaryRef)copy;
		id pf = msg_id_1(settings, "objectForKey:", (id)CFSTR("PixelFormatType"));
		if (pf && msg_responds(pf, sel_registerName("unsignedIntValue"))) {
			uint32_t fmt = ((uint32_t (*)(id, SEL))objc_msgSend)(pf, sel_registerName("unsignedIntValue"));
			if (fmt == kRodinPixelFormat420f || fmt == kRodinPixelFormat420v || fmt == kRodinPixelFormat32BGRA) {
				vi->requested_pixfmt = fmt;
			}
		}
	}
	pthread_mutex_unlock(&vi->lock);
}

static id
hook_avail_pixfmts(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return make_nsarray_1(make_nsnumber_int((long)kRodinPixelFormat32BGRA));
}

static id
hook_avail_codecs(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return make_nsarray_2((id)CFSTR("jpeg"), (id)CFSTR("avc1"));
}

static void
hook_video_out_dealloc(id self, SEL _cmd)
{
	struct rodin_video_out_info *vi = rodin_get_video_out_info(self, false);
	if (vi) {
		pthread_mutex_lock(&vi->lock);
		vi->delegate_unretained = nil;
		pthread_mutex_unlock(&vi->lock);
	}
	if (orig_video_out_dealloc) {
		((void (*)(id, SEL))orig_video_out_dealloc)(self, _cmd);
	}
}

/* Frame delivery dispatch structures */
struct rodin_preview_update_ctx {
	id sublayer;
	IOSurfaceRef surface;
};

static void
rodin_apply_preview_on_main(void *p)
{
	struct rodin_preview_update_ctx *ctx = (struct rodin_preview_update_ctx *)p;
	if (ctx->sublayer && ctx->surface) {
		msg_void_1(ctx->sublayer, "setContents:", (id)ctx->surface);
	}
	if (ctx->sublayer) msg_void_0(ctx->sublayer, "release");
	if (ctx->surface) CFRelease(ctx->surface);
	free(ctx);
}

struct rodin_sample_dispatch_ctx {
	id output;
	id conn;
	struct rodin_video_out_info *vi;
	RodinCMSampleBufferRef sbuf;
};

static void
rodin_deliver_sample_on_queue(void *p)
{
	struct rodin_sample_dispatch_ctx *ctx = (struct rodin_sample_dispatch_ctx *)p;
	id delegate = nil;
	pthread_mutex_lock(&ctx->vi->lock);
	delegate = ctx->vi->delegate_unretained;
	pthread_mutex_unlock(&ctx->vi->lock);

	SEL sel = sel_registerName("captureOutput:didOutputSampleBuffer:fromConnection:");
	if (delegate && msg_responds(delegate, sel)) {
		((void (*)(id, SEL, id, RodinCMSampleBufferRef, id))objc_msgSend)(
		    delegate, sel, ctx->output, ctx->sbuf, ctx->conn);
	}

	pthread_mutex_lock(&ctx->vi->lock);
	ctx->vi->frame_in_flight = false;
	pthread_mutex_unlock(&ctx->vi->lock);

	if (ctx->sbuf) CFRelease(ctx->sbuf);
	if (ctx->conn) msg_void_0(ctx->conn, "release");
	if (ctx->output) msg_void_0(ctx->output, "release");
	free(ctx);
}

static RodinCMSampleBufferRef
rodin_wrap_pixelbuffer_in_samplebuffer(RodinCVPixelBufferRef pb, uint64_t pts_ns)
{
	rodin_ensure_apis();
	if (!pb || !g_api.CMVideoFormatDescriptionCreateForImageBuffer ||
	    !g_api.CMSampleBufferCreateReadyWithImageBuffer) {
		return NULL;
	}
	RodinCMFormatDescriptionRef fmt = NULL;
	if (g_api.CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pb, &fmt) != 0 || !fmt) {
		return NULL;
	}
	rodin_sample_timing timing = {
		.duration = { 1, 30, 1, 0 },
		.presentationTimeStamp = { (int64_t)pts_ns, 1000000000, 1, 0 },
		.decodeTimeStamp = { 0, 0, 0, 0 },
	};
	RodinCMSampleBufferRef sbuf = NULL;
	(void)g_api.CMSampleBufferCreateReadyWithImageBuffer(kCFAllocatorDefault, pb, fmt, &timing, &sbuf);
	CFRelease(fmt);
	return sbuf;
}

static void
rodin_deliver_frame_to_sessions(IOSurfaceRef surf, RodinCVPixelBufferRef pb,
    uint32_t w, uint32_t h, uint64_t pts_ns)
{
	(void)w;
	(void)h;
	Class videoOutCls = objc_lookUpClass("AVCaptureVideoDataOutput");

	CFMutableArrayRef preview_subs = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	CFMutableArrayRef video_outs = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

	pthread_mutex_lock(&g_pump.lock);
	CFIndex sc = g_pump.active_sessions ? CFArrayGetCount(g_pump.active_sessions) : 0;
	for (CFIndex i = 0; i < sc; i++) {
		struct rodin_session_info *s = (struct rodin_session_info *)CFArrayGetValueAtIndex(g_pump.active_sessions, i);
		pthread_mutex_lock(&s->lock);
		if (s->running) {
			CFIndex pc = CFArrayGetCount(s->preview_layers);
			for (CFIndex j = 0; j < pc; j++) {
				id layer = (id)CFArrayGetValueAtIndex(s->preview_layers, j);
				id sub = objc_getAssociatedObject(layer, &kKeyPreviewSublayer);
				if (sub) {
					CFArrayAppendValue(preview_subs, sub);
				}
			}
			if (videoOutCls) {
				CFIndex oc = CFArrayGetCount(s->outputs);
				for (CFIndex j = 0; j < oc; j++) {
					id out = (id)CFArrayGetValueAtIndex(s->outputs, j);
					if (((BOOL (*)(id, SEL, Class))objc_msgSend)(
					    out, sel_registerName("isKindOfClass:"), videoOutCls)) {
						CFArrayAppendValue(video_outs, out);
					}
				}
			}
		}
		pthread_mutex_unlock(&s->lock);
	}
	pthread_mutex_unlock(&g_pump.lock);

	/* 1. Deliver IOSurface to attached AVCaptureVideoPreviewLayers on main queue */
	CFIndex pcount = CFArrayGetCount(preview_subs);
	for (CFIndex i = 0; i < pcount; i++) {
		id sub = (id)CFArrayGetValueAtIndex(preview_subs, i);
		struct rodin_preview_update_ctx *pctx = (struct rodin_preview_update_ctx *)calloc(1, sizeof(*pctx));
		if (pctx) {
			pctx->sublayer = msg_id_0(sub, "retain");
			pctx->surface = (IOSurfaceRef)CFRetain(surf);
			dispatch_async_f(dispatch_get_main_queue(), pctx, rodin_apply_preview_on_main);
		}
	}
	CFRelease(preview_subs);

	/* 2. Deliver CMSampleBufferRef to registered AVCaptureVideoDataOutputs */
	CFIndex vcount = CFArrayGetCount(video_outs);
	for (CFIndex i = 0; i < vcount; i++) {
		id out = (id)CFArrayGetValueAtIndex(video_outs, i);
		struct rodin_video_out_info *vi = rodin_get_video_out_info(out, false);
		if (!vi) continue;

		pthread_mutex_lock(&vi->lock);
		if (!vi->delegate_unretained || !vi->queue || vi->frame_in_flight) {
			pthread_mutex_unlock(&vi->lock);
			continue;
		}
		vi->frame_in_flight = true;
		dispatch_queue_t q = vi->queue;
		dispatch_retain(q);
		uint32_t req_fmt = vi->requested_pixfmt;
		pthread_mutex_unlock(&vi->lock);

		RodinCVPixelBufferRef send_pb = pb;
		bool release_send_pb = false;
		if (req_fmt == kRodinPixelFormat420f || req_fmt == kRodinPixelFormat420v) {
			RodinCVPixelBufferRef yuv = rodin_convert_bgra_to_nv12(pb, req_fmt);
			if (yuv) {
				send_pb = yuv;
				release_send_pb = true;
			}
		}

		RodinCMSampleBufferRef sbuf = rodin_wrap_pixelbuffer_in_samplebuffer(send_pb, pts_ns);
		if (release_send_pb) {
			CFRelease((CFTypeRef)send_pb);
		}
		if (!sbuf) {
			pthread_mutex_lock(&vi->lock);
			vi->frame_in_flight = false;
			pthread_mutex_unlock(&vi->lock);
			dispatch_release(q);
			continue;
		}

		struct rodin_sample_dispatch_ctx *sctx = (struct rodin_sample_dispatch_ctx *)calloc(1, sizeof(*sctx));
		if (!sctx) {
			CFRelease(sbuf);
			pthread_mutex_lock(&vi->lock);
			vi->frame_in_flight = false;
			pthread_mutex_unlock(&vi->lock);
			dispatch_release(q);
			continue;
		}
		sctx->output = msg_id_0(out, "retain");
		sctx->conn = msg_id_0(rodin_ensure_output_connection(out, nil), "retain");
		sctx->vi = vi;
		sctx->sbuf = sbuf;
		dispatch_async_f(q, sctx, rodin_deliver_sample_on_queue);
		dispatch_release(q);
	}
	CFRelease(video_outs);
}

/* ---- AVCapturePhotoOutput & AVCaptureStillImageOutput ---- */

struct rodin_photo_cb_ctx {
	id output;
	id delegate;
	id settings;
	id resolved;
	id photo;
	RodinCMSampleBufferRef legacy_sbuf;
};

static void
rodin_deliver_photo_on_main(void *p)
{
	struct rodin_photo_cb_ctx *ctx = (struct rodin_photo_cb_ctx *)p;
	SEL s_will_begin = sel_registerName("captureOutput:willBeginCaptureForResolvedSettings:");
	SEL s_will_cap = sel_registerName("captureOutput:willCapturePhotoForResolvedSettings:");
	SEL s_did_cap = sel_registerName("captureOutput:didCapturePhotoForResolvedSettings:");
	SEL s_did_proc = sel_registerName("captureOutput:didFinishProcessingPhoto:error:");
	SEL s_did_legacy = sel_registerName("captureOutput:didFinishProcessingPhotoSampleBuffer:previewPhotoSampleBuffer:resolvedSettings:bracketSettings:error:");
	SEL s_did_fin = sel_registerName("captureOutput:didFinishCaptureForResolvedSettings:error:");

	if (msg_responds(ctx->delegate, s_will_begin)) {
		((void (*)(id, SEL, id, id))objc_msgSend)(ctx->delegate, s_will_begin, ctx->output, ctx->resolved);
	}
	if (msg_responds(ctx->delegate, s_will_cap)) {
		((void (*)(id, SEL, id, id))objc_msgSend)(ctx->delegate, s_will_cap, ctx->output, ctx->resolved);
	}
	if (msg_responds(ctx->delegate, s_did_cap)) {
		((void (*)(id, SEL, id, id))objc_msgSend)(ctx->delegate, s_did_cap, ctx->output, ctx->resolved);
	}
	if (msg_responds(ctx->delegate, s_did_proc)) {
		((void (*)(id, SEL, id, id, id))objc_msgSend)(ctx->delegate, s_did_proc, ctx->output, ctx->photo, nil);
	} else if (ctx->legacy_sbuf && msg_responds(ctx->delegate, s_did_legacy)) {
		((void (*)(id, SEL, id, RodinCMSampleBufferRef, RodinCMSampleBufferRef, id, id, id))objc_msgSend)(
		    ctx->delegate, s_did_legacy, ctx->output, ctx->legacy_sbuf, NULL, ctx->resolved, nil, nil);
	}
	if (msg_responds(ctx->delegate, s_did_fin)) {
		((void (*)(id, SEL, id, id, id))objc_msgSend)(ctx->delegate, s_did_fin, ctx->output, ctx->resolved, nil);
	}

	if (ctx->legacy_sbuf) CFRelease(ctx->legacy_sbuf);
	if (ctx->photo) msg_void_0(ctx->photo, "release");
	if (ctx->resolved) msg_void_0(ctx->resolved, "release");
	if (ctx->settings) msg_void_0(ctx->settings, "release");
	if (ctx->delegate) msg_void_0(ctx->delegate, "release");
	if (ctx->output) msg_void_0(ctx->output, "release");
	free(ctx);
}

static void
hook_photo_capture(id self, SEL _cmd, id settings, id delegate)
{
	(void)_cmd;
	if (!delegate) return;
	rodin_ensure_av_subclasses();

	uint32_t w = 480, h = 640;
	uint64_t pts_ns = 0;
	RodinCVPixelBufferRef pb = rodin_copy_latest_or_instant_pixelbuffer(&w, &h, &pts_ns);
	if (!pb) return;

	RodinCGImageRef cgImg = rodin_create_cgimage_from_pixelbuffer(pb);
	CFDataRef jpegData = rodin_encode_jpeg_from_cgimage(cgImg);

	int64_t uid = 1;
	if (settings && msg_responds(settings, sel_registerName("uniqueID"))) {
		uid = ((int64_t (*)(id, SEL))objc_msgSend)(settings, sel_registerName("uniqueID"));
	}

	id resolved = nil;
	if (g_cls_resolved_photo) {
		resolved = rodin_super_nsobject_init(msg_id_0((id)g_cls_resolved_photo, "alloc"), sel_registerName("init"));
		Class numCls = objc_getClass("NSNumber");
		if (resolved && numCls) {
			id nUid = ((id (*)(id, SEL, int64_t))objc_msgSend)((id)numCls, sel_registerName("numberWithLongLong:"), uid);
			objc_setAssociatedObject(resolved, &kKeyResolvedUid, nUid, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			objc_setAssociatedObject(resolved, &kKeyResolvedDimW, make_nsnumber_int((long)w), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			objc_setAssociatedObject(resolved, &kKeyResolvedDimH, make_nsnumber_int((long)h), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
	}

	id photo = nil;
	if (g_cls_photo) {
		photo = rodin_super_nsobject_init(msg_id_0((id)g_cls_photo, "alloc"), sel_registerName("init"));
		struct rodin_photo_backing *b = (struct rodin_photo_backing *)calloc(1, sizeof(*b));
		Class valCls = objc_getClass("NSValue");
		if (photo && b && valCls) {
			b->pb = (RodinCVPixelBufferRef)CFRetain((CFTypeRef)pb);
			b->cg_img = (cgImg && g_api.CGImageRetain) ? g_api.CGImageRetain(cgImg) : NULL;
			b->jpeg_data = jpegData ? (CFDataRef)CFRetain(jpegData) : NULL;
			b->resolved_settings = msg_id_0(resolved, "retain");
			b->pts_ns = pts_ns;
			id vPtr = ((id (*)(id, SEL, const void *))objc_msgSend)((id)valCls, sel_registerName("valueWithPointer:"), b);
			objc_setAssociatedObject(photo, &kKeyPhotoState, vPtr, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		} else {
			free(b);
		}
	}

	RodinCMSampleBufferRef sbuf = rodin_wrap_pixelbuffer_in_samplebuffer(pb, pts_ns);
	if (jpegData) CFRelease(jpegData);
	if (cgImg && g_api.CGImageRelease) g_api.CGImageRelease(cgImg);
	CFRelease((CFTypeRef)pb);

	struct rodin_photo_cb_ctx *ctx = (struct rodin_photo_cb_ctx *)calloc(1, sizeof(*ctx));
	if (!ctx) {
		if (sbuf) CFRelease(sbuf);
		if (photo) msg_void_0(photo, "release");
		if (resolved) msg_void_0(resolved, "release");
		return;
	}
	ctx->output = msg_id_0(self, "retain");
	ctx->delegate = msg_id_0(delegate, "retain");
	ctx->settings = msg_id_0(settings, "retain");
	ctx->resolved = resolved;
	ctx->photo = photo;
	ctx->legacy_sbuf = sbuf;
	dispatch_async_f(dispatch_get_main_queue(), ctx, rodin_deliver_photo_on_main);
}

/*
 * ---- AVCaptureMovieFileOutput ----
 * There is no recorder behind the stand-in session yet. Apple's own start method looks for its real connections and
 * raises an exception without them, which closes the app. Tell the delegate that the recording failed instead.
 */
struct rodin_movie_cb_ctx {
	id output;
	id delegate;
	id url;
};

static void
rodin_deliver_movie_failure(void *p)
{
	struct rodin_movie_cb_ctx *ctx = (struct rodin_movie_cb_ctx *)p;
	SEL s_fin = sel_registerName("captureOutput:didFinishRecordingToOutputFileAtURL:fromConnections:error:");
	Class errCls = objc_getClass("NSError");

	if (errCls && msg_responds(ctx->delegate, s_fin)) {
		id err = ((id (*)(id, SEL, id, long, id))objc_msgSend)((id)errCls,
		    sel_registerName("errorWithDomain:code:userInfo:"), (id)CFSTR("AVFoundationErrorDomain"), -11800L, nil);
		((void (*)(id, SEL, id, id, id, id))objc_msgSend)(ctx->delegate, s_fin, ctx->output, ctx->url,
		    hook_output_connections(ctx->output, sel_registerName("connections")), err);
	}
	msg_void_0(ctx->url, "release");
	msg_void_0(ctx->delegate, "release");
	msg_void_0(ctx->output, "release");
	free(ctx);
}

static void
hook_movie_start(id self, SEL _cmd, id url, id delegate)
{
	(void)_cmd;
	rodin_cam_log("RODIN CAM [%s]: recording is not supported yet: reported as failed", getprogname());
	struct rodin_movie_cb_ctx *ctx = delegate ? (struct rodin_movie_cb_ctx *)calloc(1, sizeof(*ctx)) : NULL;
	if (!ctx) return;
	ctx->output = msg_id_0(self, "retain");
	ctx->delegate = msg_id_0(delegate, "retain");
	ctx->url = msg_id_0(url, "retain");
	dispatch_async_f(dispatch_get_main_queue(), ctx, rodin_deliver_movie_failure);
}

static id
hook_photo_flash_modes(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return make_nsarray_1(make_nsnumber_int(0));
}

struct rodin_still_cb_ctx {
	void *handler;
	RodinCMSampleBufferRef sbuf;
};

static void
rodin_deliver_still_on_main(void *p)
{
	struct rodin_still_cb_ctx *ctx = (struct rodin_still_cb_ctx *)p;
	struct rodin_objc_block *blk = (struct rodin_objc_block *)ctx->handler;
	if (blk) {
		if (blk->invoke) {
			((void (*)(void *, RodinCMSampleBufferRef, id))blk->invoke)(blk, ctx->sbuf, nil);
		}
		_Block_release(blk);
	}
	if (ctx->sbuf) CFRelease(ctx->sbuf);
	free(ctx);
}

static void
hook_still_capture_async(id self, SEL _cmd, id connection, void *handler)
{
	(void)self; (void)_cmd; (void)connection;
	if (!handler) return;

	uint32_t w = 480, h = 640;
	uint64_t pts_ns = 0;
	RodinCVPixelBufferRef pb = rodin_copy_latest_or_instant_pixelbuffer(&w, &h, &pts_ns);
	RodinCMSampleBufferRef sbuf = pb ? rodin_wrap_pixelbuffer_in_samplebuffer(pb, pts_ns) : NULL;
	if (pb) CFRelease((CFTypeRef)pb);

	struct rodin_still_cb_ctx *ctx = (struct rodin_still_cb_ctx *)calloc(1, sizeof(*ctx));
	if (!ctx) {
		if (sbuf) CFRelease(sbuf);
		return;
	}
	ctx->handler = _Block_copy(handler);
	ctx->sbuf = sbuf;
	dispatch_async_f(dispatch_get_main_queue(), ctx, rodin_deliver_still_on_main);
}

static id
hook_still_jpeg_nsdata(id self, SEL _cmd, RodinCMSampleBufferRef sbuf)
{
	rodin_ensure_apis();
	if (sbuf && g_api.CMSampleBufferGetImageBuffer) {
		RodinCVImageBufferRef pb = g_api.CMSampleBufferGetImageBuffer(sbuf);
		if (pb) {
			RodinCGImageRef cg = rodin_create_cgimage_from_pixelbuffer(pb);
			CFDataRef jpeg = rodin_encode_jpeg_from_cgimage(cg);
			if (cg && g_api.CGImageRelease) g_api.CGImageRelease(cg);
			if (jpeg) {
				return msg_id_0((id)jpeg, "autorelease");
			}
		}
	}
	if (orig_still_jpeg_nsdata) {
		return ((id (*)(id, SEL, RodinCMSampleBufferRef))orig_still_jpeg_nsdata)(self, _cmd, sbuf);
	}
	return nil;
}

/* ---- UIImagePickerController (sourceType == 1 Camera) & RodinCameraPickerViewController ---- */

static IMP orig_picker_source_avail;
static IMP orig_picker_media_types;
static IMP orig_picker_get_source;
static IMP orig_picker_set_source;
static IMP orig_picker_view_will_appear;
static IMP orig_picker_setup_controllers;

static const char kKeyPickerIsCam;
static const char kKeyPickerCamDev;
static const char kKeyPickerShowsCtrls;
static const char kKeyPickerOverlay;
static const char kKeyPickerXform;
static const char kKeyPickerActiveVC;

static const char kKeyVCPickerWeak;
static const char kKeyVCSession;
static const char kKeyVCPreviewLayer;
static const char kKeyVCBottomBar;
static const char kKeyVCShutterBtn;
static const char kKeyVCCancelBtn;
static const char kKeyVCFlipBtn;

static BOOL
hook_picker_source_avail(id self, SEL _cmd, long sourceType)
{
	if (sourceType == 1) { /* UIImagePickerControllerSourceTypeCamera */
		return YES;
	}
	if (orig_picker_source_avail) {
		return ((BOOL (*)(id, SEL, long))orig_picker_source_avail)(self, _cmd, sourceType);
	}
	return NO;
}

static BOOL
hook_picker_cam_dev_avail(id self, SEL _cmd, long camDevice)
{
	(void)self; (void)_cmd;
	return (camDevice == 0 || camDevice == 1) ? YES : NO;
}

static id
hook_picker_media_types(id self, SEL _cmd, long sourceType)
{
	if (sourceType == 1) {
		return make_nsarray_1((id)CFSTR("public.image"));
	}
	if (orig_picker_media_types) {
		return ((id (*)(id, SEL, long))orig_picker_media_types)(self, _cmd, sourceType);
	}
	return make_nsarray_1((id)CFSTR("public.image"));
}

static id
hook_picker_capture_modes(id self, SEL _cmd, long camDevice)
{
	(void)self; (void)_cmd; (void)camDevice;
	return make_nsarray_1(make_nsnumber_int(0)); /* Photo */
}

/* RodinCameraPickerViewController methods */
static void
rodin_vc_rebuild_session_input(id vc, long camDevice)
{
	id session = objc_getAssociatedObject(vc, &kKeyVCSession);
	if (!session) return;
	rodin_ensure_av_subclasses();

	msg_void_0(session, "beginConfiguration");
	id inputs = msg_id_0(session, "inputs");
	unsigned long count = inputs ? ((unsigned long (*)(id, SEL))objc_msgSend)(inputs, sel_registerName("count")) : 0;
	for (unsigned long i = 0; i < count; i++) {
		id inp = ((id (*)(id, SEL, unsigned long))objc_msgSend)(inputs, sel_registerName("objectAtIndex:"), i);
		msg_void_1(session, "removeInput:", inp);
	}

	id dev = (camDevice == 1) ? g_shared_front_device : g_shared_back_device;
	Class inpCls = objc_lookUpClass("AVCaptureDeviceInput");
	if (inpCls && dev) {
		id err = nil;
		id inp = ((id (*)(id, SEL, id, id *))objc_msgSend)(
		    (id)inpCls, sel_registerName("deviceInputWithDevice:error:"), dev, &err);
		if (inp) {
			msg_void_1(session, "addInput:", inp);
		}
	}
	msg_void_0(session, "commitConfiguration");
}

static void
rodin_vc_on_cancel(id self, SEL _cmd)
{
	(void)_cmd;
	id picker = objc_getAssociatedObject(self, &kKeyVCPickerWeak);
	if (!picker) return;
	id delegate = msg_id_0(picker, "delegate");
	SEL s_cancel = sel_registerName("imagePickerControllerDidCancel:");
	if (delegate && msg_responds(delegate, s_cancel)) {
		((void (*)(id, SEL, id))objc_msgSend)(delegate, s_cancel, picker);
	} else {
		((void (*)(id, SEL, BOOL, void *))objc_msgSend)(
		    picker, sel_registerName("dismissViewControllerAnimated:completion:"), YES, NULL);
	}
}

static void
rodin_vc_on_flip(id self, SEL _cmd)
{
	(void)_cmd;
	id picker = objc_getAssociatedObject(self, &kKeyVCPickerWeak);
	if (!picker) return;
	id curNum = objc_getAssociatedObject(picker, &kKeyPickerCamDev);
	long cur = curNum ? ((long (*)(id, SEL))objc_msgSend)(curNum, sel_registerName("integerValue")) : 0;
	long next = (cur == 0) ? 1 : 0;
	objc_setAssociatedObject(picker, &kKeyPickerCamDev, make_nsnumber_int(next), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	rodin_vc_rebuild_session_input(self, next);
}

static void
rodin_vc_on_shutter(id self, SEL _cmd)
{
	(void)_cmd;
	id picker = objc_getAssociatedObject(self, &kKeyVCPickerWeak);
	if (!picker) return;

	uint32_t w = 480, h = 640;
	uint64_t pts_ns = 0;
	RodinCVPixelBufferRef pb = rodin_copy_latest_or_instant_pixelbuffer(&w, &h, &pts_ns);
	if (!pb) return;
	RodinCGImageRef cg = rodin_create_cgimage_from_pixelbuffer(pb);
	CFRelease((CFTypeRef)pb);
	if (!cg) return;

	Class imgCls = objc_lookUpClass("UIImage");
	id uiImg = nil;
	if (imgCls) {
		uiImg = ((id (*)(id, SEL, RodinCGImageRef, double, long))objc_msgSend)(
		    (id)imgCls, sel_registerName("imageWithCGImage:scale:orientation:"), cg, 1.0, 0);
	}
	if (g_api.CGImageRelease) {
		g_api.CGImageRelease(cg);
	}
	if (!uiImg) return;

	Class dictCls = objc_getClass("NSMutableDictionary");
	Class immDictCls = objc_getClass("NSDictionary");
	if (!dictCls || !immDictCls) return;

	id info = msg_id_0((id)dictCls, "dictionary");
	id emptyMeta = msg_id_0((id)immDictCls, "dictionary");
	msg_id_2(info, "setObject:forKey:", (id)CFSTR("public.image"), (id)CFSTR("UIImagePickerControllerMediaType"));
	msg_id_2(info, "setObject:forKey:", uiImg, (id)CFSTR("UIImagePickerControllerOriginalImage"));
	if (emptyMeta) {
		msg_id_2(info, "setObject:forKey:", emptyMeta, (id)CFSTR("UIImagePickerControllerMediaMetadata"));
	}
	if (msg_bool_0(picker, "allowsEditing")) {
		msg_id_2(info, "setObject:forKey:", uiImg, (id)CFSTR("UIImagePickerControllerEditedImage"));
	}

	id delegate = msg_id_0(picker, "delegate");
	SEL s_done = sel_registerName("imagePickerController:didFinishPickingMediaWithInfo:");
	if (delegate && msg_responds(delegate, s_done)) {
		((void (*)(id, SEL, id, id))objc_msgSend)(delegate, s_done, picker, info);
	} else {
		((void (*)(id, SEL, BOOL, void *))objc_msgSend)(
		    picker, sel_registerName("dismissViewControllerAnimated:completion:"), YES, NULL);
	}
}

static void
rodin_vc_view_did_load(id self, SEL _cmd)
{
	struct objc_super sup = { self, objc_getClass("UIViewController") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);

	id view = msg_id_0(self, "view");
	Class colorCls = objc_lookUpClass("UIColor");
	if (view && colorCls) {
		msg_void_1(view, "setBackgroundColor:", msg_id_0((id)colorCls, "blackColor"));
	}

	Class sessCls = objc_lookUpClass("AVCaptureSession");
	Class prevCls = objc_lookUpClass("AVCaptureVideoPreviewLayer");
	if (sessCls && prevCls && view) {
		id session = rodin_super_nsobject_init(msg_id_0((id)sessCls, "alloc"), sel_registerName("init"));
		objc_setAssociatedObject(self, &kKeyVCSession, session, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		msg_void_0(session, "release");

		id picker = objc_getAssociatedObject(self, &kKeyVCPickerWeak);
		id devNum = picker ? objc_getAssociatedObject(picker, &kKeyPickerCamDev) : nil;
		long camDev = devNum ? ((long (*)(id, SEL))objc_msgSend)(devNum, sel_registerName("integerValue")) : 0;
		rodin_vc_rebuild_session_input(self, camDev);

		id prevLayer = ((id (*)(id, SEL, id))objc_msgSend)(
		    (id)prevCls, sel_registerName("layerWithSession:"), session);
		if (prevLayer) {
			msg_void_1(prevLayer, "setVideoGravity:", (id)CFSTR("AVLayerVideoGravityResizeAspectFill"));
			id rootLayer = msg_id_0(view, "layer");
			rodin_rect b = ((rodin_rect (*)(id, SEL))objc_msgSend)(view, sel_registerName("bounds"));
			((void (*)(id, SEL, rodin_rect))objc_msgSend)(prevLayer, sel_registerName("setFrame:"), b);
			msg_void_1(rootLayer, "addSublayer:", prevLayer);
			objc_setAssociatedObject(self, &kKeyVCPreviewLayer, prevLayer, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
	}

	/* Camera controls bar (Cancel / Shutter / Flip) */
	Class viewCls = objc_lookUpClass("UIView");
	Class btnCls = objc_lookUpClass("UIButton");
	if (view && viewCls && btnCls && colorCls) {
		id bar = ((id (*)(id, SEL, rodin_rect))objc_msgSend)(
		    msg_id_0((id)viewCls, "alloc"), sel_registerName("initWithFrame:"),
		    (rodin_rect){ { 0, 0 }, { 390, 128 } });
		id barBg = ((id (*)(id, SEL, double, double))objc_msgSend)(
		    (id)colorCls, sel_registerName("colorWithWhite:alpha:"), 0.0, 0.55);
		msg_void_1(bar, "setBackgroundColor:", barBg);
		msg_void_1(view, "addSubview:", bar);
		objc_setAssociatedObject(self, &kKeyVCBottomBar, bar, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		msg_void_0(bar, "release");

		id white = msg_id_0((id)colorCls, "whiteColor");
		/* UIControlEventTouchUpInside = 1 << 6 = 64 */
		id cancelBtn = ((id (*)(id, SEL, long))objc_msgSend)((id)btnCls, sel_registerName("buttonWithType:"), 1);
		if (cancelBtn) {
			((void (*)(id, SEL, id, unsigned long))objc_msgSend)(
			    cancelBtn, sel_registerName("setTitle:forState:"), (id)CFSTR("Cancel"), 0ul);
			((void (*)(id, SEL, id, unsigned long))objc_msgSend)(
			    cancelBtn, sel_registerName("setTitleColor:forState:"), white, 0ul);
			((void (*)(id, SEL, id, SEL, unsigned long))objc_msgSend)(
			    cancelBtn, sel_registerName("addTarget:action:forControlEvents:"),
			    self, sel_registerName("rodinCamCancelTapped"), 64ul);
			msg_void_1(bar, "addSubview:", cancelBtn);
			objc_setAssociatedObject(self, &kKeyVCCancelBtn, cancelBtn, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}

		id shutterBtn = ((id (*)(id, SEL, long))objc_msgSend)((id)btnCls, sel_registerName("buttonWithType:"), 0);
		if (shutterBtn) {
			msg_void_1(shutterBtn, "setBackgroundColor:", white);
			id blayer = msg_id_0(shutterBtn, "layer");
			if (blayer) {
				((void (*)(id, SEL, double))objc_msgSend)(blayer, sel_registerName("setCornerRadius:"), 35.0);
				msg_void_bool(blayer, "setMasksToBounds:", YES);
			}
			((void (*)(id, SEL, id, SEL, unsigned long))objc_msgSend)(
			    shutterBtn, sel_registerName("addTarget:action:forControlEvents:"),
			    self, sel_registerName("rodinCamShutterTapped"), 64ul);
			msg_void_1(bar, "addSubview:", shutterBtn);
			objc_setAssociatedObject(self, &kKeyVCShutterBtn, shutterBtn, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}

		id flipBtn = ((id (*)(id, SEL, long))objc_msgSend)((id)btnCls, sel_registerName("buttonWithType:"), 1);
		if (flipBtn) {
			((void (*)(id, SEL, id, unsigned long))objc_msgSend)(
			    flipBtn, sel_registerName("setTitle:forState:"), (id)CFSTR("Flip"), 0ul);
			((void (*)(id, SEL, id, unsigned long))objc_msgSend)(
			    flipBtn, sel_registerName("setTitleColor:forState:"), white, 0ul);
			((void (*)(id, SEL, id, SEL, unsigned long))objc_msgSend)(
			    flipBtn, sel_registerName("addTarget:action:forControlEvents:"),
			    self, sel_registerName("rodinCamFlipTapped"), 64ul);
			msg_void_1(bar, "addSubview:", flipBtn);
			objc_setAssociatedObject(self, &kKeyVCFlipBtn, flipBtn, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
	}

	id picker = objc_getAssociatedObject(self, &kKeyVCPickerWeak);
	if (picker) {
		id overlay = objc_getAssociatedObject(picker, &kKeyPickerOverlay);
		if (overlay && view) {
			msg_void_1(view, "addSubview:", overlay);
		}
	}
}

static void
rodin_vc_layout_subviews(id self, SEL _cmd)
{
	struct objc_super sup = { self, objc_getClass("UIViewController") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);

	id view = msg_id_0(self, "view");
	if (!view) return;
	rodin_rect b = ((rodin_rect (*)(id, SEL))objc_msgSend)(view, sel_registerName("bounds"));

	id prev = objc_getAssociatedObject(self, &kKeyVCPreviewLayer);
	if (prev) {
		((void (*)(id, SEL, rodin_rect))objc_msgSend)(prev, sel_registerName("setFrame:"), b);
	}

	id bar = objc_getAssociatedObject(self, &kKeyVCBottomBar);
	id picker = objc_getAssociatedObject(self, &kKeyVCPickerWeak);
	id showNum = picker ? objc_getAssociatedObject(picker, &kKeyPickerShowsCtrls) : nil;
	BOOL showCtrls = showNum ? ((BOOL (*)(id, SEL))objc_msgSend)(showNum, sel_registerName("boolValue")) : YES;

	if (bar) {
		msg_void_bool(bar, "setHidden:", !showCtrls);
		double barH = 128.0;
		((void (*)(id, SEL, rodin_rect))objc_msgSend)(bar, sel_registerName("setFrame:"),
		    (rodin_rect){ { 0.0, b.size.height - barH }, { b.size.width, barH } });

		id cancelBtn = objc_getAssociatedObject(self, &kKeyVCCancelBtn);
		id shutterBtn = objc_getAssociatedObject(self, &kKeyVCShutterBtn);
		id flipBtn = objc_getAssociatedObject(self, &kKeyVCFlipBtn);
		if (cancelBtn) {
			((void (*)(id, SEL, rodin_rect))objc_msgSend)(cancelBtn, sel_registerName("setFrame:"),
			    (rodin_rect){ { 20.0, 24.0 }, { 84.0, 50.0 } });
		}
		if (shutterBtn) {
			((void (*)(id, SEL, rodin_rect))objc_msgSend)(shutterBtn, sel_registerName("setFrame:"),
			    (rodin_rect){ { (b.size.width - 70.0) * 0.5, 14.0 }, { 70.0, 70.0 } });
		}
		if (flipBtn) {
			((void (*)(id, SEL, rodin_rect))objc_msgSend)(flipBtn, sel_registerName("setFrame:"),
			    (rodin_rect){ { b.size.width - 104.0, 24.0 }, { 84.0, 50.0 } });
		}
	}
}

static void
rodin_vc_view_will_appear(id self, SEL _cmd, BOOL animated)
{
	struct objc_super sup = { self, objc_getClass("UIViewController") };
	((void (*)(struct objc_super *, SEL, BOOL))objc_msgSendSuper)(&sup, _cmd, animated);
	id session = objc_getAssociatedObject(self, &kKeyVCSession);
	if (session) {
		msg_void_0(session, "startRunning");
	}
}

static void
rodin_vc_view_did_disappear(id self, SEL _cmd, BOOL animated)
{
	struct objc_super sup = { self, objc_getClass("UIViewController") };
	((void (*)(struct objc_super *, SEL, BOOL))objc_msgSendSuper)(&sup, _cmd, animated);
	id session = objc_getAssociatedObject(self, &kKeyVCSession);
	if (session) {
		msg_void_0(session, "stopRunning");
	}
}

static void
rodin_vc_dealloc(id self, SEL _cmd)
{
	id session = objc_getAssociatedObject(self, &kKeyVCSession);
	if (session) {
		msg_void_0(session, "stopRunning");
	}
	struct objc_super sup = { self, objc_getClass("UIViewController") };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, _cmd);
}

static void
rodin_ensure_picker_vc_class(void)
{
	if (g_cls_picker_vc) return;
	Class uivc = objc_lookUpClass("UIViewController");
	if (!uivc) return;
	g_cls_picker_vc = objc_allocateClassPair(uivc, "RodinCameraPickerViewController", 0);
	if (!g_cls_picker_vc) return;

	rodin_add_method(g_cls_picker_vc, "viewDidLoad", (IMP)rodin_vc_view_did_load, "v@:");
	rodin_add_method(g_cls_picker_vc, "viewDidLayoutSubviews", (IMP)rodin_vc_layout_subviews, "v@:");
	rodin_add_method(g_cls_picker_vc, "viewWillAppear:", (IMP)rodin_vc_view_will_appear, "v@:B");
	rodin_add_method(g_cls_picker_vc, "viewDidDisappear:", (IMP)rodin_vc_view_did_disappear, "v@:B");
	rodin_add_method(g_cls_picker_vc, "prefersStatusBarHidden", (IMP)rodin_ret_yes, "B@:");
	rodin_add_method(g_cls_picker_vc, "rodinCamCancelTapped", (IMP)rodin_vc_on_cancel, "v@:");
	rodin_add_method(g_cls_picker_vc, "rodinCamShutterTapped", (IMP)rodin_vc_on_shutter, "v@:");
	rodin_add_method(g_cls_picker_vc, "rodinCamFlipTapped", (IMP)rodin_vc_on_flip, "v@:");
	rodin_add_method(g_cls_picker_vc, "dealloc", (IMP)rodin_vc_dealloc, "v@:");
	objc_registerClassPair(g_cls_picker_vc);
}

static bool
rodin_picker_is_cam(id picker)
{
	return picker && objc_getAssociatedObject(picker, &kKeyPickerIsCam) != nil;
}

static void
rodin_picker_install_vc(id picker)
{
	rodin_ensure_picker_vc_class();
	if (!g_cls_picker_vc) return;
	msg_void_bool(picker, "setNavigationBarHidden:", YES);
	id vc = objc_getAssociatedObject(picker, &kKeyPickerActiveVC);
	if (!vc) {
		vc = msg_id_0(msg_id_0((id)g_cls_picker_vc, "alloc"), "init");
		if (!vc) return;
		objc_setAssociatedObject(vc, &kKeyVCPickerWeak, picker, OBJC_ASSOCIATION_ASSIGN);
		objc_setAssociatedObject(picker, &kKeyPickerActiveVC, vc, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		msg_void_0(vc, "release");
	}
	id vcs = msg_id_0(picker, "viewControllers");
	unsigned long cnt = vcs ? ((unsigned long (*)(id, SEL))objc_msgSend)(vcs, sel_registerName("count")) : 0;
	if (cnt == 0 || ((id (*)(id, SEL, unsigned long))objc_msgSend)(vcs, sel_registerName("objectAtIndex:"), 0ul) != vc) {
		((void (*)(id, SEL, id, BOOL))objc_msgSend)(
		    picker, sel_registerName("setViewControllers:animated:"), make_nsarray_1(vc), NO);
	}
}

static long
hook_picker_get_source(id self, SEL _cmd)
{
	if (rodin_picker_is_cam(self)) {
		return 1;
	}
	return orig_picker_get_source ? ((long (*)(id, SEL))orig_picker_get_source)(self, _cmd) : 0;
}

static void
hook_picker_set_source(id self, SEL _cmd, long sourceType)
{
	if (sourceType == 1) {
		objc_setAssociatedObject(self, &kKeyPickerIsCam, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
		if (!objc_getAssociatedObject(self, &kKeyPickerShowsCtrls)) {
			objc_setAssociatedObject(self, &kKeyPickerShowsCtrls, make_nsnumber_int(1), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
		rodin_picker_install_vc(self);
		return;
	}
	objc_setAssociatedObject(self, &kKeyPickerIsCam, nil, OBJC_ASSOCIATION_ASSIGN);
	objc_setAssociatedObject(self, &kKeyPickerActiveVC, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	if (orig_picker_set_source) {
		((void (*)(id, SEL, long))orig_picker_set_source)(self, _cmd, sourceType);
	}
}

static long
hook_picker_get_cam_dev(id self, SEL _cmd)
{
	(void)_cmd;
	id n = objc_getAssociatedObject(self, &kKeyPickerCamDev);
	return n ? ((long (*)(id, SEL))objc_msgSend)(n, sel_registerName("integerValue")) : 0;
}

static void
hook_picker_set_cam_dev(id self, SEL _cmd, long dev)
{
	(void)_cmd;
	if (dev != 0 && dev != 1) return;
	objc_setAssociatedObject(self, &kKeyPickerCamDev, make_nsnumber_int(dev), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	id vc = objc_getAssociatedObject(self, &kKeyPickerActiveVC);
	if (vc) {
		rodin_vc_rebuild_session_input(vc, dev);
	}
}

static BOOL
hook_picker_get_shows_ctrls(id self, SEL _cmd)
{
	(void)_cmd;
	id n = objc_getAssociatedObject(self, &kKeyPickerShowsCtrls);
	return n ? ((BOOL (*)(id, SEL))objc_msgSend)(n, sel_registerName("boolValue")) : YES;
}

static void
hook_picker_set_shows_ctrls(id self, SEL _cmd, BOOL show)
{
	(void)_cmd;
	objc_setAssociatedObject(self, &kKeyPickerShowsCtrls, make_nsnumber_int(show ? 1 : 0), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	id vc = objc_getAssociatedObject(self, &kKeyPickerActiveVC);
	if (vc) {
		id v = msg_id_0(vc, "viewIfLoaded");
		if (v) msg_void_0(v, "setNeedsLayout");
	}
}

static id
hook_picker_get_overlay(id self, SEL _cmd)
{
	(void)_cmd;
	return objc_getAssociatedObject(self, &kKeyPickerOverlay);
}

static void
hook_picker_set_overlay(id self, SEL _cmd, id overlay)
{
	(void)_cmd;
	id prev = objc_getAssociatedObject(self, &kKeyPickerOverlay);
	if (prev && prev != overlay) {
		msg_void_0(prev, "removeFromSuperview");
	}
	objc_setAssociatedObject(self, &kKeyPickerOverlay, overlay, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	id vc = objc_getAssociatedObject(self, &kKeyPickerActiveVC);
	if (vc && overlay) {
		id v = msg_id_0(vc, "viewIfLoaded");
		if (v) msg_void_1(v, "addSubview:", overlay);
	}
}

static rodin_xform
hook_picker_get_xform(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	id v = objc_getAssociatedObject(self, &kKeyPickerXform);
	if (v && msg_responds(v, sel_registerName("CGAffineTransformValue"))) {
		return ((rodin_xform (*)(id, SEL))objc_msgSend)(v, sel_registerName("CGAffineTransformValue"));
	}
	return (rodin_xform){ 1.0, 0.0, 0.0, 1.0, 0.0, 0.0 };
}

static void
hook_picker_set_xform(id self, SEL _cmd, rodin_xform xf)
{
	(void)_cmd;
	Class valCls = objc_getClass("NSValue");
	if (valCls && msg_responds((id)valCls, sel_registerName("valueWithCGAffineTransform:"))) {
		id v = ((id (*)(id, SEL, rodin_xform))objc_msgSend)(
		    (id)valCls, sel_registerName("valueWithCGAffineTransform:"), xf);
		objc_setAssociatedObject(self, &kKeyPickerXform, v, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
}

static void
hook_picker_take_picture(id self, SEL _cmd)
{
	(void)_cmd;
	id vc = objc_getAssociatedObject(self, &kKeyPickerActiveVC);
	if (vc) {
		rodin_vc_on_shutter(vc, sel_registerName("rodinCamShutterTapped"));
	}
}

static void
hook_picker_setup_controllers(id self, SEL _cmd, void *completion)
{
	if (rodin_picker_is_cam(self)) {
		rodin_picker_install_vc(self);
		struct rodin_objc_block *blk = (struct rodin_objc_block *)completion;
		if (blk && blk->invoke) {
			((void (*)(void *))blk->invoke)(blk);
		}
		return;
	}
	if (orig_picker_setup_controllers) {
		((void (*)(id, SEL, void *))orig_picker_setup_controllers)(self, _cmd, completion);
	}
}

static void
hook_picker_view_will_appear(id self, SEL _cmd, BOOL animated)
{
	if (rodin_picker_is_cam(self)) {
		rodin_picker_install_vc(self);
		Class navCls = objc_lookUpClass("UINavigationController");
		if (navCls) {
			struct objc_super sup = { self, navCls };
			((void (*)(struct objc_super *, SEL, BOOL))objc_msgSendSuper)(&sup, _cmd, animated);
		}
		return;
	}
	if (orig_picker_view_will_appear) {
		((void (*)(id, SEL, BOOL))orig_picker_view_will_appear)(self, _cmd, animated);
	}
}

/* ---- Idempotent Hook Installer & RodinNoCam.dylib Neutralizer ---- */

static pthread_mutex_t g_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static IMP orig_uiapp_run;

static void
rodin_swizzle_inst(Class cls, const char *sel_name, IMP new_imp, const char *types, IMP *orig_slot)
{
	if (!cls) return;
	SEL sel = sel_registerName(sel_name);
	Method m = class_getInstanceMethod(cls, sel);
	if (m && (!class_getSuperclass(cls) || m != class_getInstanceMethod(class_getSuperclass(cls), sel))) {
		IMP cur = method_getImplementation(m);
		if (cur != new_imp) {
			if (orig_slot && *orig_slot == NULL) {
				*orig_slot = cur;
			}
			method_setImplementation(m, new_imp);
		}
		return;
	}
	Method super_m = m;
	const char *enc = super_m ? method_getTypeEncoding(super_m) : types;
	if (!enc) return;
	if (orig_slot && *orig_slot == NULL && super_m) {
		*orig_slot = method_getImplementation(super_m);
	}
	if (!class_addMethod(cls, sel, new_imp, enc)) {
		m = class_getInstanceMethod(cls, sel);
		if (m && method_getImplementation(m) != new_imp) {
			method_setImplementation(m, new_imp);
		}
	}
}

static void
rodin_swizzle_cls(Class cls, const char *sel_name, IMP new_imp, const char *types, IMP *orig_slot)
{
	if (!cls) return;
	Class meta = object_getClass((id)cls);
	rodin_swizzle_inst(meta, sel_name, new_imp, types, orig_slot);
}

static void rodin_cam_reassert_hooks(void);

static void
hook_uiapp_run(id self, SEL _cmd)
{
	/* Re-assert all swizzles right before UIApplication enters its main loop (overrides RodinNoCam.dylib) */
	rodin_cam_reassert_hooks();
	if (orig_uiapp_run) {
		((void (*)(id, SEL))orig_uiapp_run)(self, _cmd);
	}
}

static void
rodin_cam_reassert_hooks(void)
{
	pthread_mutex_lock(&g_hook_lock);

	/* 1. AVFoundation / AVFCapture */
	Class devCls = objc_lookUpClass("AVCaptureDevice");
	if (devCls) {
		rodin_ensure_av_subclasses();
		rodin_swizzle_cls(devCls, "authorizationStatusForMediaType:", (IMP)hook_auth_status, "q@:@", &orig_auth_status);
		rodin_swizzle_cls(devCls, "requestAccessForMediaType:completionHandler:", (IMP)hook_request_access, "v@:@@?", &orig_request_access);
		rodin_swizzle_cls(devCls, "defaultDeviceWithMediaType:", (IMP)hook_default_media, "@@:@", &orig_default_media);
		rodin_swizzle_cls(devCls, "defaultDeviceWithDeviceType:mediaType:position:", (IMP)hook_default_full, "@@:@@q", &orig_default_full);
		rodin_swizzle_cls(devCls, "_defaultDeviceWithDeviceType:mediaType:position:prefersUnsuspendedAndAllowsAnyPosition:",
		    (IMP)hook_default_priv, "@@:@@qB", &orig_default_priv);
		rodin_swizzle_cls(devCls, "devices", (IMP)hook_devices_all, "@@:", NULL);
		rodin_swizzle_cls(devCls, "devicesWithMediaType:", (IMP)hook_devices_media, "@@:@", &orig_devices_media);
		rodin_swizzle_cls(devCls, "_devicesWithDeviceTypes:mediaType:position:", (IMP)hook_devices_priv_filter, "@@:@@q", NULL);
		rodin_swizzle_cls(devCls, "deviceWithUniqueID:", (IMP)hook_device_with_uid, "@@:@", &orig_device_uid);
	}

	Class discCls = objc_lookUpClass("AVCaptureDeviceDiscoverySession");
	if (discCls) {
		rodin_swizzle_cls(discCls, "discoverySessionWithDeviceTypes:mediaType:position:",
		    (IMP)hook_disc_create, "@@:@@q", &orig_disc_create);
		rodin_swizzle_inst(discCls, "devices", (IMP)hook_disc_devices, "@@:", NULL);
		rodin_swizzle_inst(discCls, "supportedMultiCamDeviceSets", (IMP)rodin_ret_empty_array, "@@:", NULL);
	}

	Class inpCls = objc_lookUpClass("AVCaptureDeviceInput");
	if (inpCls) {
		rodin_swizzle_cls(inpCls, "deviceInputWithDevice:error:", (IMP)hook_input_class_create, "@@:@^@", NULL);
		rodin_swizzle_inst(inpCls, "initWithDevice:error:", (IMP)hook_input_init, "@@:@^@", &orig_input_init);
		rodin_swizzle_inst(inpCls, "dealloc", (IMP)hook_input_dealloc, "v@:", &orig_input_dealloc);
		rodin_swizzle_inst(inpCls, "device", (IMP)hook_input_device, "@@:", &orig_input_device);
		rodin_swizzle_inst(inpCls, "ports", (IMP)hook_input_ports, "@@:", &orig_input_ports);
		rodin_swizzle_inst(inpCls, "videoMinFrameDurationOverride", (IMP)rodin_ret_cmtime_invalid, "{?=qiIq}@:", NULL);
		rodin_swizzle_inst(inpCls, "unifiedAutoExposureDefaultsEnabled", (IMP)rodin_ret_no, "B@:", NULL);
		/* after the replacements above: the filler leaves them alone */
		if (!g_cls_input && g_cls_device && (g_cls_input = objc_allocateClassPair(inpCls, "RodinAVCaptureDeviceInput", 0))) {
			rodin_add_method(g_cls_input, "videoDevice", (IMP)hook_input_device, "@@:");
			rodin_add_method(g_cls_input, "clock", (IMP)rodin_host_clock, "^v@:");
			rodin_add_method(g_cls_input, "portsWithMediaType:sourceDeviceType:sourceDevicePosition:",
			    (IMP)rodin_input_ports_with, "@@:@@q");
			objc_registerClassPair(g_cls_input);
			rodin_fill_from_base(g_cls_input, inpCls);
		}
	}

	Class sessCls = objc_lookUpClass("AVCaptureSession");
	if (sessCls) {
		rodin_swizzle_inst(sessCls, "canSetSessionPreset:", (IMP)hook_session_can_set_preset, "B@:@", NULL);
		rodin_swizzle_inst(sessCls, "sessionPreset", (IMP)hook_session_get_preset, "@@:", NULL);
		rodin_swizzle_inst(sessCls, "setSessionPreset:", (IMP)hook_session_set_preset, "v@:@", NULL);
		rodin_swizzle_inst(sessCls, "inputs", (IMP)hook_session_inputs, "@@:", NULL);
		rodin_swizzle_inst(sessCls, "canAddInput:", (IMP)hook_session_can_add_obj, "B@:@", NULL);
		rodin_swizzle_inst(sessCls, "addInput:", (IMP)hook_session_add_input, "v@:@", NULL);
		rodin_swizzle_inst(sessCls, "addInputWithNoConnections:", (IMP)hook_session_add_input, "v@:@", NULL);
		rodin_swizzle_inst(sessCls, "removeInput:", (IMP)hook_session_remove_input, "v@:@", NULL);
		rodin_swizzle_inst(sessCls, "outputs", (IMP)hook_session_outputs, "@@:", NULL);
		rodin_swizzle_inst(sessCls, "canAddOutput:", (IMP)hook_session_can_add_obj, "B@:@", NULL);
		rodin_swizzle_inst(sessCls, "addOutput:", (IMP)hook_session_add_output, "v@:@", NULL);
		rodin_swizzle_inst(sessCls, "addOutputWithNoConnections:", (IMP)hook_session_add_output, "v@:@", NULL);
		rodin_swizzle_inst(sessCls, "removeOutput:", (IMP)hook_session_remove_output, "v@:@", NULL);
		rodin_swizzle_inst(sessCls, "connections", (IMP)hook_session_connections, "@@:", NULL);
		rodin_swizzle_inst(sessCls, "canAddConnection:", (IMP)hook_session_can_add_obj, "B@:@", NULL);
		rodin_swizzle_inst(sessCls, "addConnection:", (IMP)rodin_ret_noop_id, "v@:@", NULL);
		rodin_swizzle_inst(sessCls, "removeConnection:", (IMP)rodin_ret_noop_id, "v@:@", NULL);
		rodin_swizzle_inst(sessCls, "beginConfiguration", (IMP)hook_session_begin_cfg, "v@:", NULL);
		rodin_swizzle_inst(sessCls, "commitConfiguration", (IMP)hook_session_commit_cfg, "v@:", NULL);
		rodin_swizzle_inst(sessCls, "_commitConfiguration", (IMP)rodin_ret_noop, "v@:", NULL);
		rodin_swizzle_inst(sessCls, "_buildAndRunGraph:", (IMP)hook_session_build_graph_noop, "B@:B", NULL);
		rodin_swizzle_inst(sessCls, "startRunning", (IMP)hook_session_start_running, "v@:", NULL);
		rodin_swizzle_inst(sessCls, "stopRunning", (IMP)hook_session_stop_running, "v@:", NULL);
		rodin_swizzle_inst(sessCls, "isRunning", (IMP)hook_session_is_running, "B@:", NULL);
		rodin_swizzle_inst(sessCls, "isInterrupted", (IMP)rodin_ret_no, "B@:", NULL);
		rodin_swizzle_inst(sessCls, "isMultitaskingCameraAccessSupported", (IMP)rodin_ret_no, "B@:", NULL);
		rodin_swizzle_inst(sessCls, "isMultitaskingCameraAccessEnabled", (IMP)rodin_ret_no, "B@:", NULL);
	}

	Class prevCls = objc_lookUpClass("AVCaptureVideoPreviewLayer");
	if (prevCls) {
		rodin_swizzle_inst(prevCls, "initWithSession:", (IMP)hook_preview_init_session, "@@:@", &orig_preview_init_session);
		rodin_swizzle_inst(prevCls, "initWithSessionWithNoConnection:", (IMP)hook_preview_init_session, "@@:@", NULL);
		rodin_swizzle_inst(prevCls, "setSession:", (IMP)hook_preview_set_session, "v@:@", NULL);
		rodin_swizzle_inst(prevCls, "setSessionWithNoConnection:", (IMP)hook_preview_set_session, "v@:@", NULL);
		rodin_swizzle_inst(prevCls, "session", (IMP)hook_preview_session, "@@:", NULL);
		rodin_swizzle_inst(prevCls, "connection", (IMP)hook_preview_connection, "@@:", NULL);
		rodin_swizzle_inst(prevCls, "videoGravity", (IMP)hook_preview_get_gravity, "@@:", NULL);
		rodin_swizzle_inst(prevCls, "setVideoGravity:", (IMP)hook_preview_set_gravity, "v@:@", NULL);
		rodin_swizzle_inst(prevCls, "layoutSublayers", (IMP)hook_preview_layout, "v@:", &orig_preview_layout);
		rodin_swizzle_inst(prevCls, "captureDevicePointOfInterestForPoint:", (IMP)hook_preview_device_pt, "{?=dd}@:{?=dd}", NULL);
		rodin_swizzle_inst(prevCls, "pointForCaptureDevicePointOfInterest:", (IMP)hook_preview_layer_pt, "{?=dd}@:{?=dd}", NULL);
		rodin_swizzle_inst(prevCls, "dealloc", (IMP)hook_preview_dealloc, "v@:", &orig_preview_dealloc);
	}

	Class outCls = objc_lookUpClass("AVCaptureOutput");
	if (outCls) {
		rodin_swizzle_inst(outCls, "connections", (IMP)hook_output_connections, "@@:", NULL);
		rodin_swizzle_inst(outCls, "connectionWithMediaType:", (IMP)hook_output_conn_media, "@@:@", NULL);
	}

	Class voutCls = objc_lookUpClass("AVCaptureVideoDataOutput");
	if (voutCls) {
		rodin_swizzle_inst(voutCls, "setSampleBufferDelegate:queue:", (IMP)hook_video_set_delegate, "v@:@@", NULL);
		rodin_swizzle_inst(voutCls, "sampleBufferDelegate", (IMP)hook_video_get_delegate, "@@:", NULL);
		rodin_swizzle_inst(voutCls, "sampleBufferCallbackQueue", (IMP)hook_video_get_queue, "@@:", NULL);
		rodin_swizzle_inst(voutCls, "videoSettings", (IMP)hook_video_get_settings, "@@:", NULL);
		rodin_swizzle_inst(voutCls, "setVideoSettings:", (IMP)hook_video_set_settings, "v@:@", NULL);
		rodin_swizzle_inst(voutCls, "availableVideoCVPixelFormatTypes", (IMP)hook_avail_pixfmts, "@@:", NULL);
		rodin_swizzle_inst(voutCls, "availableVideoCodecTypes", (IMP)hook_avail_codecs, "@@:", NULL);
		rodin_swizzle_inst(voutCls, "dealloc", (IMP)hook_video_out_dealloc, "v@:", &orig_video_out_dealloc);
	}

	Class poutCls = objc_lookUpClass("AVCapturePhotoOutput");
	if (poutCls) {
		rodin_swizzle_inst(poutCls, "capturePhotoWithSettings:delegate:", (IMP)hook_photo_capture, "v@:@@", NULL);
		rodin_swizzle_inst(poutCls, "availablePhotoPixelFormatTypes", (IMP)hook_avail_pixfmts, "@@:", NULL);
		rodin_swizzle_inst(poutCls, "availablePhotoCodecTypes", (IMP)hook_avail_codecs, "@@:", NULL);
		rodin_swizzle_inst(poutCls, "supportedFlashModes", (IMP)hook_photo_flash_modes, "@@:", NULL);
		rodin_swizzle_inst(poutCls, "isLivePhotoCaptureSupported", (IMP)rodin_ret_no, "B@:", NULL);
		rodin_swizzle_inst(poutCls, "isLivePhotoCaptureEnabled", (IMP)rodin_ret_no, "B@:", NULL);
		rodin_swizzle_inst(poutCls, "setLivePhotoCaptureEnabled:", (IMP)rodin_ret_noop_bool, "v@:B", NULL);
		rodin_swizzle_inst(poutCls, "isDepthDataDeliverySupported", (IMP)rodin_ret_no, "B@:", NULL);
		rodin_swizzle_inst(poutCls, "isPortraitEffectsMatteDeliverySupported", (IMP)rodin_ret_no, "B@:", NULL);
	}

	Class moutCls = objc_lookUpClass("AVCaptureMovieFileOutput");
	if (moutCls) {
		rodin_swizzle_inst(moutCls, "startRecordingToOutputFileURL:recordingDelegate:", (IMP)hook_movie_start, "v@:@@", NULL);
		rodin_swizzle_inst(moutCls, "stopRecording", (IMP)rodin_ret_noop, "v@:", NULL);
		rodin_swizzle_inst(moutCls, "isRecording", (IMP)rodin_ret_no, "B@:", NULL);
	}

	Class soutCls = objc_lookUpClass("AVCaptureStillImageOutput");
	if (soutCls) {
		rodin_swizzle_inst(soutCls, "captureStillImageAsynchronouslyFromConnection:completionHandler:",
		    (IMP)hook_still_capture_async, "v@:@@?", NULL);
		rodin_swizzle_cls(soutCls, "jpegStillImageNSDataRepresentation:",
		    (IMP)hook_still_jpeg_nsdata, "@@:^v", &orig_still_jpeg_nsdata);
		rodin_swizzle_inst(soutCls, "availableImageDataCVPixelFormatTypes", (IMP)hook_avail_pixfmts, "@@:", NULL);
		rodin_swizzle_inst(soutCls, "availableImageDataCodecTypes", (IMP)hook_avail_codecs, "@@:", NULL);
		rodin_swizzle_inst(soutCls, "isCapturingStillImage", (IMP)rodin_ret_no, "B@:", NULL);
	}

	/* 2. UIKitCore / UIImagePickerController */
	Class appCls = objc_lookUpClass("UIApplication");
	if (appCls) {
		rodin_swizzle_inst(appCls, "_run", (IMP)hook_uiapp_run, "v@:", &orig_uiapp_run);
	}

	Class pickCls = objc_lookUpClass("UIImagePickerController");
	if (pickCls) {
		rodin_swizzle_cls(pickCls, "isSourceTypeAvailable:", (IMP)hook_picker_source_avail, "B@:q", &orig_picker_source_avail);
		rodin_swizzle_cls(pickCls, "isCameraDeviceAvailable:", (IMP)hook_picker_cam_dev_avail, "B@:q", NULL);
		rodin_swizzle_cls(pickCls, "isFlashAvailableForCameraDevice:", (IMP)rodin_ret_no, "B@:q", NULL);
		rodin_swizzle_cls(pickCls, "availableMediaTypesForSourceType:", (IMP)hook_picker_media_types, "@@:q", &orig_picker_media_types);
		rodin_swizzle_cls(pickCls, "availableCaptureModesForCameraDevice:", (IMP)hook_picker_capture_modes, "@@:q", NULL);

		rodin_swizzle_inst(pickCls, "sourceType", (IMP)hook_picker_get_source, "q@:", &orig_picker_get_source);
		rodin_swizzle_inst(pickCls, "setSourceType:", (IMP)hook_picker_set_source, "v@:q", &orig_picker_set_source);
		rodin_swizzle_inst(pickCls, "cameraDevice", (IMP)hook_picker_get_cam_dev, "q@:", NULL);
		rodin_swizzle_inst(pickCls, "setCameraDevice:", (IMP)hook_picker_set_cam_dev, "v@:q", NULL);
		rodin_swizzle_inst(pickCls, "cameraCaptureMode", (IMP)rodin_ret_zero_long, "q@:", NULL);
		rodin_swizzle_inst(pickCls, "setCameraCaptureMode:", (IMP)rodin_ret_noop_1, "v@:q", NULL);
		rodin_swizzle_inst(pickCls, "cameraFlashMode", (IMP)rodin_ret_zero_long, "q@:", NULL);
		rodin_swizzle_inst(pickCls, "setCameraFlashMode:", (IMP)rodin_ret_noop_1, "v@:q", NULL);
		rodin_swizzle_inst(pickCls, "showsCameraControls", (IMP)hook_picker_get_shows_ctrls, "B@:", NULL);
		rodin_swizzle_inst(pickCls, "setShowsCameraControls:", (IMP)hook_picker_set_shows_ctrls, "v@:B", NULL);
		rodin_swizzle_inst(pickCls, "cameraOverlayView", (IMP)hook_picker_get_overlay, "@@:", NULL);
		rodin_swizzle_inst(pickCls, "setCameraOverlayView:", (IMP)hook_picker_set_overlay, "v@:@", NULL);
		rodin_swizzle_inst(pickCls, "cameraViewTransform", (IMP)hook_picker_get_xform, "{?=dddddd}@:", NULL);
		rodin_swizzle_inst(pickCls, "setCameraViewTransform:", (IMP)hook_picker_set_xform, "v@:{?=dddddd}", NULL);
		rodin_swizzle_inst(pickCls, "takePicture", (IMP)hook_picker_take_picture, "v@:", NULL);
		rodin_swizzle_inst(pickCls, "_setupControllersForCurrentSourceTypeWithCompletion:",
		    (IMP)hook_picker_setup_controllers, "v@:@?", &orig_picker_setup_controllers);
		rodin_swizzle_inst(pickCls, "viewWillAppear:", (IMP)hook_picker_view_will_appear, "v@:B", &orig_picker_view_will_appear);
	}

	pthread_mutex_unlock(&g_hook_lock);
}

static bool g_in_initial_dyld_pass = false;

static const char *
rodin_macho_install_name(const struct mach_header *mh)
{
	if (!mh || mh->magic != MH_MAGIC_64) {
		return NULL;
	}
	const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;
	if (mh64->ncmds > 4096u || mh64->sizeofcmds > (1u << 20)) {
		return NULL;
	}
	const uint8_t *p = (const uint8_t *)(mh64 + 1);
	const uint8_t *end = p + mh64->sizeofcmds;
	for (uint32_t i = 0; i < mh64->ncmds && p + sizeof(struct load_command) <= end; i++) {
		const struct load_command *lc = (const struct load_command *)p;
		if (lc->cmdsize < sizeof(struct load_command) || p + lc->cmdsize > end) {
			break;
		}
		if (lc->cmd == LC_ID_DYLIB && lc->cmdsize >= sizeof(struct dylib_command)) {
			const struct dylib_command *dc = (const struct dylib_command *)lc;
			if (dc->dylib.name.offset < lc->cmdsize) {
				return (const char *)p + dc->dylib.name.offset;
			}
		}
		p += lc->cmdsize;
	}
	return NULL;
}

static void
rodin_reassert_async(void *ctx)
{
	(void)ctx;
	rodin_cam_reassert_hooks();
}

static void
rodin_on_dyld_image_added(const struct mach_header *mh, intptr_t slide)
{
	(void)slide;
	if (__atomic_load_n(&g_in_initial_dyld_pass, __ATOMIC_ACQUIRE)) {
		return;
	}
	const char *id_name = rodin_macho_install_name(mh);
	if (!id_name) {
		return;
	}
	if (strstr(id_name, "AVFCapture") != NULL ||
	    strstr(id_name, "AVFoundation") != NULL ||
	    strstr(id_name, "UIKitCore") != NULL ||
	    strstr(id_name, "UIKit") != NULL ||
	    strstr(id_name, "RodinNoCam") != NULL) {
		dispatch_async_f(dispatch_get_main_queue(), NULL, rodin_reassert_async);
		if (strstr(id_name, "RodinNoCam") == NULL) {
			/* Safe when AVFCapture/UIKit was dlopen'd at runtime; for RodinNoCam, main queue + _run catch after its ctor */
			rodin_cam_reassert_hooks();
		} else {
			dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 50000000LL),
			    dispatch_get_main_queue(), NULL, rodin_reassert_async);
		}
	}
}

/*
 * An uncaught exception ends the app without a trace in the log. Hand its name, reason and where it was thrown to the
 * kernel as the exit reason: the kernel's CRASH line prints it.
 */
extern void abort_with_reason(uint32_t reason_namespace, uint64_t reason_code, const char *reason_string,
    uint64_t reason_flags) __attribute__((noreturn));

static const char *
rodin_utf8(id str)
{
	SEL s = sel_registerName("UTF8String");
	const char *c = msg_responds(str, s) ? ((const char *(*)(id, SEL))objc_msgSend)(str, s) : NULL;
	return c ? c : "?";
}

static void
rodin_uncaught_exception(id e)
{
	char buf[960];
	int n = snprintf(buf, sizeof(buf), "%.80s: %.480s | thrown at", rodin_utf8(msg_id_0(e, "name")),
	    rodin_utf8(msg_id_0(e, "reason")));
	id at = msg_id_0(e, "callStackReturnAddresses");
	unsigned long count = at ? ((unsigned long (*)(id, SEL))objc_msgSend)(at, sel_registerName("count")) : 0;
	for (unsigned long i = 0; i < count && i < 18 && n > 0 && n < (int)sizeof(buf) - 24; i++) {
		id num = ((id (*)(id, SEL, unsigned long))objc_msgSend)(at, sel_registerName("objectAtIndex:"), i);
		n += snprintf(buf + n, sizeof(buf) - (size_t)n, " 0x%llx",
		    ((unsigned long long (*)(id, SEL))objc_msgSend)(num, sel_registerName("unsignedLongLongValue")));
	}
	rodin_cam_log("RODIN CAM [%s]: %s", getprogname(), buf);
	abort_with_reason(18 /* OS_REASON_LIBSYSTEM */, 0x524f44u, buf, 0);
}

__attribute__((constructor)) static void
rodin_cam_ios_ctor(void)
{
	if (!rodin_is_gui_app_process() || !rodin_cam_bootargs_allow()) {
		return;
	}

	__atomic_store_n(&g_in_initial_dyld_pass, true, __ATOMIC_RELEASE);
	_dyld_register_func_for_add_image(rodin_on_dyld_image_added);
	__atomic_store_n(&g_in_initial_dyld_pass, false, __ATOMIC_RELEASE);

	rodin_cam_reassert_hooks();
	dispatch_async_f(dispatch_get_main_queue(), NULL, rodin_reassert_async);
	if (strcmp(getprogname(), "Camera") == 0) {
		void (*set)(void (*)(id)) = (void (*)(void (*)(id)))dlsym(RTLD_DEFAULT, "NSSetUncaughtExceptionHandler");
		if (set) {
			set(rodin_uncaught_exception);
		}
	}
	rodin_cam_log("RODIN CAM [%s]: in-process iOS 16 camera stack active", getprogname());
}
