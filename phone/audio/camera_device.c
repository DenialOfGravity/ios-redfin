/*
 * The phone's cameras as iOS's capture stack wants them: a FigCaptureDevice with two FigCaptureStreams,
 * the wide camera as the back camera and the front one as the front camera, made for mediaserverd's
 * BWFigCaptureDeviceVendor in place of the device Apple's H10ISP.mediacapture makes of the iPhone's ISP
 * (part of libredwood-media.dylib; inject_media.c gives the vendor our device's create function when
 * the kernel has a camera: cam=5).
 *
 * Both are CoreMedia "derived objects" (CMDerivedObjectCreate): a table of functions for the base
 * class (properties) and one for the device or stream class, as H10ISP's are laid out in iOS 16.5:
 *   device  RequestStreams, RelinquishStreams (and a processing session and Pearl calibration, not here)
 *   stream  Start, Stop, AddAttachmentsToSampleBuffer
 * A stream's frames go to the capture graph through the blocks it is given in its property
 * "VideoOutputHandlers" ({ output: { PixelBufferHandler: ^(CVPixelBufferRef, CMTime) } }), for the
 * outputs "VideoOutputConfigurations" describes (the graph's own buffer pools) and "VideoOutputsEnabled"
 * switches on. A frame: read from the kernel's /dev/redwood-camera (RAW10), made into a picture by
 * camera_isp.c (exposure, white balance kept to the sensor's reference lights, the colour matrix and
 * lens shading of the camera's own tuning, gamma, zoom), one pixel buffer for each output, with the
 * metadata the graph keeps its frame statistics and its zoom by. The kernel gives one sensor's frames
 * at a time: a stream that starts stops the other's frames and has the kernel change sensors.
 *
 * The formats the streams offer are named as the iPhone X's cameras' are in CMCapture's
 * D22/AVCaptureSession.plist (FigCaptureStreamFormats, by the sensor sizes and frame rates the plist
 * matches them by), so that their AVCaptureDevice formats and session presets resolve: the pictures
 * are scaled from the sensor's frames to whatever size is asked for.
 *
 * The shutter: StillImageCaptureNow asks for one frame of the whole sensor on the StillImage output
 * (the time machine's TimeMachineSuspendNow/ResumeNow are taken and ignored). Focus, where there is
 * a lens motor (the wide camera's): by contrast, continuous, and on the window a tap gives (af_frame()).
 *
 * Everything asked of the device and the streams that is not answered here is said in mediaserverd's
 * log ("redwood: camera: ..."), once per property.
 */
#include <Block.h>
#include <objc/runtime.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include "camera_isp.h"

/* MED: a block's isa is one of libsystem_blocks' three classes (tagged pointers and every other object: not a block) */
extern void *_NSConcreteStackBlock[32], *_NSConcreteMallocBlock[32], *_NSConcreteGlobalBlock[32];
static bool
is_block(const void *p)
{
	if (p == NULL || (intptr_t)p < 0 || ((uintptr_t)p & 7) != 0) {
		return false;
	}
	const void *isa = *(const void *const *)p;
	return isa == (void *)_NSConcreteStackBlock || isa == (void *)_NSConcreteMallocBlock ||
	    isa == (void *)_NSConcreteGlobalBlock;
}

void redwood_camera_say(const char *format, ...) __attribute__((format(printf, 1, 2)));
void redwood_camera_log_check(const char *why);
void redwood_camera_log_line(const char *line, size_t n);
uint64_t redwood_camera_ms(void);

/*
 * redfin (2026-10-30): the plug-in's own log file. The kernel copies stderr into the klog only for the processes in
 * boot-arg sweetnull (now backboardd alone), so mediaserverd's "redwood: camera:" lines went nowhere. With
 * /private/var/local/camera-log (looked for at load and at each stream start), every line written to stderr is also
 * appended to /private/var/local/camera.log, "<ms since boot> " before it, one write a line; past 8 MB the file is renamed
 * camera.log.1 (or, where the directory is not writable -- mediaserverd runs as mobile --, emptied) and begun again.
 * Where camera.log cannot be opened (create it beforehand: `: > /private/var/local/camera.log; chmod 666 ...`) the
 * process's temporary directory has it instead, and the first line says where.
 */
#define CAMLOG_FLAG     "/private/var/local/camera-log"
#define CAMLOG_PATH     "/private/var/local/camera.log"
#define CAMLOG_MAX      (8u << 20)
static pthread_mutex_t camlog_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int camlog_fd = -1;
static off_t camlog_size;
static char camlog_path[256];

uint64_t
redwood_camera_ms(void)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return mach_absolute_time() * tb.numer / tb.denom / 1000000u;
}

static int
camlog_open(char *path, size_t size, int *first_errno)
{
	int fd = open(CAMLOG_PATH, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);

	*first_errno = fd < 0 ? errno : 0;
	snprintf(path, size, "%s", CAMLOG_PATH);
	if (fd < 0) {
		char dir[200];
		size_t got = confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof(dir));

		if (got == 0 || got > sizeof(dir)) {
			snprintf(dir, sizeof(dir), "/private/var/tmp/");
		}
		snprintf(path, size, "%s%scamera.log", dir, dir[strlen(dir) - 1] == '/' ? "" : "/");
		fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
	}
	if (fd >= 0) {
		(void)fchmod(fd, 0644);
	}
	return fd;
}

/* the flag looked for again (at load and at each stream start): the file opened or closed to match */
void
redwood_camera_log_check(const char *why)
{
	bool wanted = access(CAMLOG_FLAG, F_OK) == 0;
	int err = 0, fd;
	char line[400];

	pthread_mutex_lock(&camlog_lock);
	if (!wanted && camlog_fd >= 0) {
		close(camlog_fd);
		camlog_fd = -1;
	}
	if (!wanted || camlog_fd >= 0) {
		pthread_mutex_unlock(&camlog_lock);
		return;
	}
	fd = camlog_open(camlog_path, sizeof(camlog_path), &err);
	if (fd >= 0) {
		struct stat st;

		camlog_size = fstat(fd, &st) == 0 ? st.st_size : 0;
		camlog_fd = fd;
	}
	pthread_mutex_unlock(&camlog_lock);
	if (fd >= 0) {
		int n = snprintf(line, sizeof(line), "redwood: camera: log: %s (%s, pid %d%s%s)\n", camlog_path, why, getpid(),
		    err ? "; " CAMLOG_PATH ": " : "", err ? strerror(err) : "");

		write(2, line, (size_t)n);
		redwood_camera_log_line(line, (size_t)n);
	} else {
		int n = snprintf(line, sizeof(line), "redwood: camera: log: no file (%s: %s; %s: %s)\n", CAMLOG_PATH, strerror(err),
		    camlog_path, strerror(errno));

		write(2, line, (size_t)n);
	}
}

/* a line written to stderr, also to the log file (when there is one) */
void
redwood_camera_log_line(const char *line, size_t n)
{
	char buffer[600];
	int head;

	if (camlog_fd < 0 || n == 0) {
		return;
	}
	head = snprintf(buffer, sizeof(buffer), "%llu ", (unsigned long long)redwood_camera_ms());
	n = n > sizeof(buffer) - (size_t)head - 1 ? sizeof(buffer) - (size_t)head - 1 : n;
	memcpy(buffer + head, line, n);
	n += (size_t)head;
	if (buffer[n - 1] != '\n') {
		buffer[n++] = '\n';
	}
	pthread_mutex_lock(&camlog_lock);
	if (camlog_fd >= 0) {
		if (camlog_size + (off_t)n > (off_t)CAMLOG_MAX) {
			char old[sizeof(camlog_path) + 4];

			snprintf(old, sizeof(old), "%s.1", camlog_path);
			if (rename(camlog_path, old) == 0) {
				int fd = open(camlog_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);

				if (fd >= 0) {
					close(camlog_fd);
					camlog_fd = fd;
				}
			} else {
				(void)ftruncate(camlog_fd, 0);  /* (the directory not ours: the file emptied in place) */
			}
			camlog_size = 0;
		}
		if (write(camlog_fd, buffer, n) == (ssize_t)n) {
			camlog_size += (off_t)n;
		}
	}
	pthread_mutex_unlock(&camlog_lock);
}

void
redwood_camera_say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n = snprintf(line, sizeof(line), "redwood: camera: ");

	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	write(2, line, (size_t)n);
	redwood_camera_log_line(line, (size_t)n);
}
#define say redwood_camera_say

/*
 * redfin (2026-10-30): AE's tunables, read at each stream start (and every 300 frames):
 *   /private/var/local/camera-ae-target    a number: AE's target, green's mean as a fraction of white (default 0.15;
 *                                          over 1 taken as percent: 12 = 0.12)
 *   /private/var/local/camera-ae-unshaded  AE meters the frame as it comes (before 2026-10-30), not lens-shaded
 */
static volatile float camera_ae_target;         /* 0: camera_isp.c's ISP_AE_TARGET */
static volatile bool camera_ae_unshaded;
static volatile uint32_t camera_antiband;       /* redfin: /private/var/local/camera-antiband (isp.antiband_hz) */
static volatile bool camera_awb2;       /* redfin: /private/var/local/camera-awb2 (camera_isp.c's isp.awb2) */
static volatile double camera_min_fps;  /* redfin (ws-cam-smooth): /private/var/local/camera-minfps, AE's frame rate floor */
static volatile uint32_t camera_ae_settle;      /* redfin (ws-cam-smooth): /private/var/local/camera-aesettle */
static volatile bool camera_afdone;     /* redfin (ws-cam-af): kern.sweet_cam_afdone / camera-afdone */

static uint32_t cam_flag_warned;

static void
cam_flag_warn(uint32_t bit, const char *path, const char *sc)
{
	uint32_t m = 1u << bit;
	if (!(cam_flag_warned & m)) {
		cam_flag_warned |= m;
		say("DEPRECATED flag %s (use sysctl %s)", path, sc);
	}
}

static bool
cam_flag_bool(const char *sc, const char *path, bool def, uint32_t bit)
{
	int v = 0;
	size_t sz = sizeof(v);
	bool val = sysctlbyname(sc, &v, &sz, NULL, 0) == 0 ? (v != 0) : def;
	int fd = open(path, O_RDONLY);
	if (fd >= 0) {
		char c = 0;
		ssize_t n = read(fd, &c, 1);
		close(fd);
		cam_flag_warn(bit, path, sc);
		val = (n == 1 && c == '0') ? false : true;
	}
	return val;
}

static uint32_t
cam_flag_u32(const char *sc, const char *path, uint32_t def, uint32_t bit)
{
	int v = 0;
	size_t sz = sizeof(v);
	uint32_t val = sysctlbyname(sc, &v, &sz, NULL, 0) == 0 ? (uint32_t)v : def;
	int fd = open(path, O_RDONLY);
	if (fd >= 0) {
		char text[32];
		ssize_t n = read(fd, text, sizeof(text) - 1);
		close(fd);
		text[n > 0 ? n : 0] = 0;
		cam_flag_warn(bit, path, sc);
		val = (uint32_t)strtoul(text, NULL, 10);
	}
	return val;
}

static double
cam_flag_dbl(const char *sc, const char *path, double def, uint32_t bit)
{
	int v = 0;
	size_t sz = sizeof(v);
	double val = sysctlbyname(sc, &v, &sz, NULL, 0) == 0 ? (double)v : def;
	int fd = open(path, O_RDONLY);
	if (fd >= 0) {
		char text[32];
		ssize_t n = read(fd, text, sizeof(text) - 1);
		close(fd);
		text[n > 0 ? n : 0] = 0;
		cam_flag_warn(bit, path, sc);
		val = strtod(text, NULL);
	}
	return val;
}

static void
camera_settings_check(void)
{
	char text[32];
	int fd = open("/private/var/local/camera-ae-target", O_RDONLY);
	float target = 0;
	bool unshaded = access("/private/var/local/camera-ae-unshaded", F_OK) == 0;

	if (fd >= 0) {
		ssize_t n = read(fd, text, sizeof(text) - 1);

		close(fd);
		text[n > 0 ? n : 0] = 0;
		target = strtof(text, NULL);
		target = target > 1 ? target / 100 : target;
		target = target < 0.01f || target > 0.7f ? 0 : target;
	}
	if (target != camera_ae_target || unshaded != camera_ae_unshaded) {
		say("AE: target %.3f of white%s, metered %s", target > 0 ? target : ISP_AE_TARGET,
		    target > 0 ? " (camera-ae-target)" : " (the default)", unshaded ? "on the frame as it comes (camera-ae-unshaded)" :
		    "lens-shaded, as the picture has it");
	}
	camera_ae_target = target;
	camera_ae_unshaded = unshaded;
	{
		bool awb2 = cam_flag_bool("kern.sweet_cam_awb2", "/private/var/local/camera-awb2", false, 0);

		if (awb2 != camera_awb2) {
			say("AWB: %s", awb2 ? "the brightest 30 % of the cells, their middle half (camera-awb2)" : "grey world of the near-grey cells");
		}
		camera_awb2 = awb2;
	}
	{
		uint32_t hz = cam_flag_u32("kern.sweet_cam_antiband", "/private/var/local/camera-antiband", 0, 1);

		hz = hz == 50 || hz == 60 ? hz : 0;
		if (hz != camera_antiband) {
			say("AE: anti-banding %s", hz ? (hz == 50 ? "50 Hz mains: exposures in whole 10 ms (camera-antiband)" :
			    "60 Hz mains: exposures in whole 8.33 ms (camera-antiband)") : "off");
		}
		camera_antiband = hz;
	}
	{
		double fps = cam_flag_dbl("kern.sweet_cam_minfps", "/private/var/local/camera-minfps", 0, 2);

		fps = fps >= 5 && fps <= 60 ? fps : 0;
		if (fps != camera_min_fps) {
			say("AE: frame rate floor %.0f a second%s", fps, fps > 0 ? " (camera-minfps)" : " (the graph's)");
		}
		camera_min_fps = fps;
	}
	{
		uint32_t settle = cam_flag_u32("kern.sweet_cam_aesettle", "/private/var/local/camera-aesettle", 0, 3);

		settle = settle <= 8 ? settle : 0;
		if (settle != camera_ae_settle) {
			say("AE: %u frames waited after each change (camera-aesettle)", settle);
		}
		camera_ae_settle = settle;
	}
	{
		bool afdone = cam_flag_bool("kern.sweet_cam_afdone", "/private/var/local/camera-afdone", true, 4);

		if (afdone != camera_afdone) {
			say("focus: %s", afdone ? "AFOperationCompleted posted when a focus asked for is done (camera-afdone)" :
			    "AFOperationCompleted not posted");
		}
		camera_afdone = afdone;
	}
}

/* the mean of a picture's luma (every 8th pixel of every 8th row) and the fraction of it at 250 or above (locked) */
static double
picture_y(CVPixelBufferRef pb, double *clipped)
{
	bool planar = CVPixelBufferGetPlaneCount(pb) >= 2;
	const uint8_t *y = planar ? CVPixelBufferGetBaseAddressOfPlane(pb, 0) : CVPixelBufferGetBaseAddress(pb);
	size_t bpr = planar ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : CVPixelBufferGetBytesPerRow(pb);
	size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb), step = planar ? 1 : 4;
	uint64_t sum = 0, n = 0, top = 0;

	for (size_t r = 0; y != NULL && r < h; r += 8) {
		for (size_t x = 0; x < w; x += 8) {
			/* (BGRA: green's byte, near enough) */
			uint8_t v = y[r * bpr + x * step + (planar ? 0 : 1)];

			sum += v;
			top += v >= 250;
			n++;
		}
	}
	if (clipped != NULL) {
		*clipped = n ? (double)top / n : 0;
	}
	return n ? (double)sum / n : 0;
}

/*
 * (ws-cam-ife2) a picture's lens shading as it shows: the luma's mean in the middle tenth (a 10 % x 10 % box) and in the
 * four corner boxes of the same size (2 % in from the edges), for comparing the hardware's and the processor's pictures
 * of the same flat scene.
 */
static void
picture_shading(CVPixelBufferRef pb, double *middle, double *corners)
{
	bool planar = CVPixelBufferGetPlaneCount(pb) >= 2;
	const uint8_t *y;
	size_t bpr, w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb), step = planar ? 1 : 4;
	size_t bw = w / 10, bh = h / 10, x0[5] = { (w - bw) / 2, w / 50, w - w / 50 - bw, w / 50, w - w / 50 - bw },
	    y0[5] = { (h - bh) / 2, h / 50, h / 50, h - h / 50 - bh, h - h / 50 - bh };
	double mean[5] = { 0 };

	CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	y = planar ? CVPixelBufferGetBaseAddressOfPlane(pb, 0) : CVPixelBufferGetBaseAddress(pb);
	bpr = planar ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : CVPixelBufferGetBytesPerRow(pb);
	for (int b = 0; y != NULL && b < 5; b++) {
		uint64_t sum = 0, n = 0;

		for (size_t r = y0[b]; r < y0[b] + bh; r += 2) {
			for (size_t x = x0[b]; x < x0[b] + bw; x += 2) {
				sum += y[r * bpr + x * step + (planar ? 0 : 1)];
				n++;
			}
		}
		mean[b] = n ? (double)sum / n : 0;
	}
	CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	*middle = mean[0];
	*corners = (mean[1] + mean[2] + mean[3] + mean[4]) / 4;
}

/* ---- CoreMedia's derived objects, as iOS 16.5 lays them out ---------------------------------------- */

typedef struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef const void *CMBaseClassID;

struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_debug_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	OSStatus        (*notification_barrier)(CMBaseObjectRef);
	const void *    protocols;
	const void *    reserved;
};
struct device_class {
	uint64_t        version;                /* 3 */
	void *          processing_session_create;
	OSStatus        (*request_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	OSStatus        (*relinquish_streams)(CMBaseObjectRef, CFArrayRef, CFDictionaryRef);
	void *          pearl_calibration;
};
struct stream_class {
	uint64_t        version;                /* 2 */
	OSStatus        (*start)(CMBaseObjectRef);
	OSStatus        (*stop)(CMBaseObjectRef);
	OSStatus        (*add_attachments)(CMBaseObjectRef, CMSampleBufferRef, CFDictionaryRef);
};
struct vtable {
	const void *    reserved;
	const struct base_class *base;
	const void *    derived;
};

#define ERR_PARAM               (-12780)
#define ERR_NOT_AVAILABLE       (-12783)
#define ERR_UNSUPPORTED         (-12782)

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, CMBaseClassID, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static CMBaseClassID (*device_class_id)(void);
static CMBaseClassID (*stream_class_id)(void);
static CFStringRef port_back;           /* kFigCapturePortType_BackFacingCamera */
static CFStringRef port_front;          /* kFigCapturePortType_FrontFacingCamera */
static CFStringRef port_ultra_wide;     /* kFigCapturePortType_BackFacingSuperWideCamera (redfin: the ultra-wide camera, B3) */

/*
 * The frames' metadata: what H10ISP's stream attaches to every frame (a dictionary under
 * kFigCaptureSampleBufferAttachmentKey_MetadataDictionary, through the stream's
 * AddAttachmentsToSampleBuffer when the graph defers it), and what the capture device keeps its frame
 * statistics of. -[BWFrameStatisticsByPortType updateWithFrameMetadata:updateFocusDistance:] counts
 * a frame only for a buffer that has it, and -[BWFigVideoCaptureDevice
 * _stillImageCaptureInProgressSubstateForFrameStatisticsByPortType:...] puts a standard photograph
 * off until more than four frames have been counted (then only while AFStatus is 2, a coarse focus
 * scan): without it the shutter's capture was put off on every frame (the retry in
 * _updateStateUsingVideoSampleBuffer:fromCaptureStream:), for ever, and StillImageCaptureNow never
 * came. The dictionary goes on the pixel buffer too, and mutable, as the ISP's does: FigImageControl_Focus
 * (the device's camera controls, on every frame once the sample buffer has metadata) reads it from
 * the pixel buffer with no check that it is there -- CFDictionaryGetValue(NULL, ...): mediaserverd
 * died of SIGSEGV -- and adds its own keys to it. The keys are CoreMedia's; the values come from the
 * frame's header and our ISP's levels, in Apple's units where they are known (the exposure in seconds,
 * gains with 256 for 1x); lux and SNR are rough.
 */
enum {
	MD_PORT, MD_PTS, MD_EXPOSURE, MD_AGC, MD_ISP_DGAIN, MD_SENSOR_DGAIN, MD_ISO_BASE, MD_FRAME_RATE, MD_LUX, MD_SNR,
	MD_AF_STATUS, MD_FOCUSING, MD_AE_STABLE, MD_AE_LOCKED, MD_AWB_STABLE, MD_AWB_LOCKED, MD_AF_LOCKED, MD_ZOOM,
	/* redfin (B5, B7): the lens, the white balance's gains and colour temperature (names and units to be checked on the phone) */
	MD_FOCUS_POSITION, MD_LENS_POSITION, MD_AWB_R, MD_AWB_G, MD_AWB_B, MD_AWB_CCT, MD_CCT, MD_KEYS
};
static const char *const md_names[MD_KEYS] = {
	"kFigCaptureStreamMetadata_PortType", "kFigCaptureSampleBufferAttachmentKey_OriginalPresentationTimeStamp",
	"kFigCaptureStreamMetadata_ExposureTime", "kFigCaptureStreamMetadata_AGC", "kFigCaptureStreamMetadata_ispDGain",
	"kFigCaptureStreamMetadata_sensorDGain", "kFigCaptureStreamMetadata_ISOBase", "kFigCaptureStreamMetadata_CurrentFrameRate",
	"kFigCaptureStreamMetadata_LuxLevel", "kFigCaptureStreamMetadata_NormalizedSNR", "kFigCaptureStreamMetadata_AFStatus",
	"kFigCaptureStreamMetadata_FocusingMethod", "kFigCaptureStreamMetadata_AEStable", "kFigCaptureStreamMetadata_AELocked",
	"kFigCaptureStreamMetadata_AWBStable", "kFigCaptureStreamMetadata_AWBLocked", "kFigCaptureStreamMetadata_AFLocked",
	"kFigCaptureStreamMetadata_ZoomFactor",
	"kFigCaptureStreamMetadata_FocusPosition", "kFigCaptureStreamMetadata_LensPosition", "kFigCaptureStreamMetadata_AWBRGain",
	"kFigCaptureStreamMetadata_AWBGGain", "kFigCaptureStreamMetadata_AWBBGain", "kFigCaptureStreamMetadata_AWBCCT",
	"kFigCaptureStreamMetadata_ColorTemperature",
};
static CFStringRef md_key[MD_KEYS];
static CFStringRef md_attachment;       /* kFigCaptureSampleBufferAttachmentKey_MetadataDictionary */

static bool
find_functions(void)
{
	CFStringRef *port;

	derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
	derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
	device_class_id = dlsym(RTLD_DEFAULT, "FigCaptureDeviceGetClassID");
	stream_class_id = dlsym(RTLD_DEFAULT, "FigCaptureStreamGetClassID");
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingCamera");
	port_back = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_FrontFacingCamera");
	port_front = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCapturePortType_BackFacingSuperWideCamera");
	port_ultra_wide = port != NULL ? *port : NULL;
	port = dlsym(RTLD_DEFAULT, "kFigCaptureSampleBufferAttachmentKey_MetadataDictionary");
	md_attachment = port != NULL ? *port : NULL;
	for (int i = 0; i < MD_KEYS; i++) {
		port = dlsym(RTLD_DEFAULT, md_names[i]);
		md_key[i] = port != NULL ? *port : NULL;
		if (md_key[i] == NULL) {
			say("%s is not there: the frames' metadata go without it", md_names[i]);
		}
	}
	if (md_attachment == NULL || md_key[MD_PORT] == NULL) {
		say("kFigCaptureSampleBufferAttachmentKey_MetadataDictionary or the port's key is not there: frames without "
		    "metadata, and the shutter will wait for ever");
		md_attachment = NULL;
	}
	if (derived_create == NULL || derived_storage == NULL || device_class_id == NULL || stream_class_id == NULL || port_back == NULL ||
	    port_front == NULL) {
		say("CoreMedia's or CMCapture's functions are not there: no camera");
		return false;
	}
	return true;
}

/* ---- what is asked and not answered: said once per name ------------------------------------------- */

static CFMutableSetRef said_names;
static pthread_mutex_t said_lock = PTHREAD_MUTEX_INITIALIZER;

static void
say_value(const char *what, CFStringRef key, CFTypeRef value)
{
	char name[160] = "?", text[300] = "";

	CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
	if (value != NULL) {
		CFStringRef d = CFCopyDescription(value);

		CFStringGetCString(d, text, sizeof(text), kCFStringEncodingUTF8);
		CFRelease(d);
		for (char *c = text; *c; c++) {
			*c = *c == '\n' ? ' ' : *c;
		}
	}
	say("%s %s%s%s", what, name, value ? " = " : "", text);
}

static void
say_once(const char *what, CFStringRef key, CFTypeRef value)
{
	CFStringRef tag = CFStringCreateWithFormat(NULL, NULL, CFSTR("%s %@"), what, key);

	pthread_mutex_lock(&said_lock);
	if (said_names == NULL) {
		said_names = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	bool first = !CFSetContainsValue(said_names, tag);

	CFSetAddValue(said_names, tag);
	pthread_mutex_unlock(&said_lock);
	CFRelease(tag);
	if (first) {
		say_value(what, key, value);
	}
}

/* ---- numbers and dictionaries ---------------------------------------------------------------------- */

static CFNumberRef
number_i(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

static CFNumberRef
number_f(double v)
{
	return CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

static void
put(CFMutableDictionaryRef d, const char *key, CFTypeRef value)
{
	CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);

	CFDictionarySetValue(d, k, value);
	CFRelease(k);
	CFRelease(value);
}

static CFDictionaryRef
new_dict(void)
{
	return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static bool
key_is(CFStringRef key, const char *name)
{
	char buffer[128];

	return CFStringGetCString(key, buffer, sizeof(buffer), kCFStringEncodingUTF8) && strcmp(buffer, name) == 0;
}

/* ---- what the device and the stream say they have ---------------------------------------------------- */

/*
 * The capture stack asks only for the properties an object lists in its "SupportedPropertiesDictionary"
 * ({ name: { PropertyType, ReadWriteStatus } }). Listed here: what is answered, and what is taken
 * (and, for now, mostly not acted on) without failing the graph that sets it.
 */
struct prop {
	const char *name, *type, *access;
};

static const struct prop stream_props[] = {
	{ "PortType", "String", "ReadOnly" }, { "UniqueID", "String", "ReadOnly" }, { "NonLocalizedName", "String", "ReadOnly" },
	{ "SupportedFormatsArray", "Collection", "ReadOnly" }, { "FocalLength", "Number", "ReadOnly" },
	{ "LensFNumber", "Number", "ReadOnly" }, { "PixelSize", "Number", "ReadOnly" },
	{ "MaxZoomFactor", "Number", "ReadOnly" }, { "SupportedColorSpaces", "Collection", "ReadOnly" },
	{ "HasAutoFocusPositionSensor", "Boolean", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" },
	{ "FormatIndex", "Number", "ReadWrite" }, { "MinimumFrameRate", "Number", "ReadWrite" }, { "MaximumFrameRate", "Number", "ReadWrite" },
	{ "MaximumAllowedFrameRate", "Number", "ReadWrite" }, { "VideoOutputConfigurations", "Collection", "ReadWrite" },
	{ "VideoOutputsEnabled", "Collection", "ReadWrite" }, { "VideoOutputHandlers", "Collection", "WriteOnly" },
	{ "DeferAdditionOfAttachments", "Boolean", "ReadWrite" }, { "TorchLevel", "Number", "ReadWrite" },
	{ "HighCurrentTorchEnabled", "Boolean", "ReadWrite" }, { "ColorSpace", "Number", "ReadWrite" }, { "ZoomFactor", "Number", "ReadWrite" },
	{ "ExposureBias", "Number", "ReadWrite" }, { "DeviceOrientation", "Number", "ReadWrite" }, { "FlashMode", "Number", "ReadWrite" },
	{ "StillImageCaptureNow", "Collection", "WriteOnly" }, { "LockAENow", "Boolean", "WriteOnly" }, { "UnlockAENow", "Boolean", "WriteOnly" },
	{ "LockAWBNow", "Boolean", "WriteOnly" }, { "UnlockAWBNow", "Boolean", "WriteOnly" }, { "MaxIntegrationTime", "Number", "ReadWrite" },
	{ "AEMaxGain", "Number", "ReadWrite" }, { "AEMinGain", "Number", "ReadWrite" }, { "FaceDetectionEnabled", "Boolean", "ReadWrite" },
	{ "VideoRecordingInProgress", "Boolean", "ReadWrite" }, { "MemoryPoolID", "Number", "ReadWrite" },
	/* MED-02: advertises ISPMotionData in CMCapture so time-lapse BWMotionAttachmentsNode has motionAttachmentsSource != 0 */
	{ "ISPMotionDataEnabled", "Boolean", "ReadWrite" },
	{ "ChromaNoiseReductionEnabled", "Boolean", "ReadWrite" }, { "TemporalNoiseReductionEnabled", "Boolean", "ReadWrite" },
	{ "MultipleOutputSupportEnabled", "Boolean", "ReadWrite" }, { "VideoOutputsColorInfo", "Collection", "ReadWrite" },
	{ "RegionOfInterestForCameraControls", "Collection", "ReadWrite" }, { "AEMeteringMode", "Number", "ReadWrite" },
	{ "MaxFrameCoalescingDuration", "Number", "ReadWrite" }, { "LimitAERange", "Boolean", "ReadWrite" },
	{ "TimeMachineSuspendNow", "Boolean", "WriteOnly" }, { "TimeMachineResumeNow", "Boolean", "WriteOnly" },
	/* focus (the wide camera's lens motor; see af_frame()) */
	{ "AutoFocusNow", "Collection", "WriteOnly" }, { "ContinuousAutoFocusNow", "Collection", "WriteOnly" },
	{ "FocusNow", "Collection", "WriteOnly" }, { "PeakTrackingFocusNow", "Collection", "WriteOnly" },
	{ "LockAFNow", "Boolean", "WriteOnly" }, { "ManualFocusNow", "Collection", "WriteOnly" },
	{ "AFWindowParams", "Collection", "ReadWrite" }, { "AutoFocusMode", "Number", "ReadWrite" },
	/*
	 * redfin (plan B4/B7): the window a tap meters on, and what a custom exposure or white balance may be set by --
	 * the capture stack sets only what is listed, and these names are guesses (H10ISP's are not known here): what it
	 * really sets is said once ("stream: set (not used)"), for the phone to show
	 */
	{ "AEWindowParams", "Collection", "ReadWrite" }, { "ExposureMode", "Number", "ReadWrite" },
	{ "ManualExposureNow", "Collection", "WriteOnly" }, { "IntegrationTimeAndGain", "Collection", "ReadWrite" },
	{ "ManualExposureParams", "Collection", "ReadWrite" }, { "ExposureDurationAndISO", "Collection", "ReadWrite" },
	{ "ManualAWBGainsNow", "Collection", "WriteOnly" }, { "WhiteBalanceGains", "Collection", "ReadWrite" },
	{ "ManualWhiteBalanceGains", "Collection", "ReadWrite" },
}, device_props[] = {
	{ "StreamArray", "Collection", "ReadOnly" }, { "Clock", "Clock", "ReadOnly" }, { "ClientIsActive", "Boolean", "ReadWrite" },
	{ "SupportedSynchronizedStreamsGroups", "Collection", "ReadOnly" }, { "MemoryPoolID", "Number", "ReadWrite" },
};

static CFDictionaryRef
supported(const struct prop *p, size_t n)
{
	CFMutableDictionaryRef all = (CFMutableDictionaryRef)new_dict();

	for (size_t i = 0; i < n; i++) {
		CFMutableDictionaryRef one = (CFMutableDictionaryRef)new_dict();

		put(one, "PropertyType", CFStringCreateWithCString(NULL, p[i].type, kCFStringEncodingUTF8));
		put(one, "ReadWriteStatus", CFStringCreateWithCString(NULL, p[i].access, kCFStringEncodingUTF8));
		put(all, p[i].name, one);
	}
	return all;
}

/* ---- the formats ----------------------------------------------------------------------------------- */

#define PF_420F         0x34323066      /* '420f' */
#define PF_420V         0x34323076      /* '420v' */
#define PF_BGRA         0x42475241      /* 'BGRA' */

static CFDictionaryRef
output_info(int width, int height)
{
	CFMutableDictionaryRef o = (CFMutableDictionaryRef)new_dict();
	CFNumberRef pf[3] = { number_i(PF_420F), number_i(PF_420V), number_i(PF_BGRA) };
	CFArrayRef pfs = CFArrayCreate(NULL, (const void **)pf, 3, &kCFTypeArrayCallBacks);

	for (int i = 0; i < 3; i++) {
		CFRelease(pf[i]);
	}
	put(o, "SupportedPixelFormats", pfs);
	put(o, "NativeWidth", number_i(width));
	put(o, "NativeHeight", number_i(height));
	put(o, "MaxDownscaleFactor", number_f(32));
	put(o, "MaxScaleFactor", number_f(1));
	put(o, "MinScaleFactor", number_f(1.0 / 32));
	put(o, "OutputWidthAlignmentRequirement", number_i(16));
	return o;
}

static CFDictionaryRef
format(int sensor_width, int sensor_height, int max_fps, bool binned, double fov, double pixel_size)
{
	CFMutableDictionaryRef f = (CFMutableDictionaryRef)new_dict(), outputs = (CFMutableDictionaryRef)new_dict();
	CMVideoFormatDescriptionRef fd = NULL;

	CMVideoFormatDescriptionCreate(NULL, PF_420F, sensor_width, sensor_height, NULL, &fd);
	if (fd != NULL) {
		put(f, "FormatDescription", fd);
	}
	put(f, "VideoMinFrameRate", number_f(2));
	put(f, "VideoMaxFrameRate", number_f(max_fps));
	put(f, "VideoIsBinned", CFRetain(binned ? kCFBooleanTrue : kCFBooleanFalse));
	put(f, "VideoBinningFactorHorizontal", number_i(binned ? 2 : 1));
	put(f, "VideoBinningFactorVertical", number_i(binned ? 2 : 1));
	put(f, "VideoFieldOfView", number_f(fov));
	if (access("/private/var/local/camera-plain-props", F_OK) != 0) {
		put(f, "PixelSize", number_f(pixel_size));      /* (redfin: the Pixel 5's sensor's pitch, um) */
	}
	put(f, "VideoMinIntegrationTime", number_i(100));
	put(f, "VideoMaxIntegrationTime", number_i(1000000 / 15));
	put(f, "VideoRawBitDepth", number_i(10));
	put(f, "VideoMaxWidth", number_i(sensor_width));
	put(f, "VideoMaxHeight", number_i(sensor_height));
	put(f, "Experimental", CFRetain(kCFBooleanFalse));
	put(f, "SensorWidth", number_i(sensor_width));
	put(f, "SensorHeight", number_i(sensor_height));
	put(f, "ISOBase", number_f(32));
	put(f, "DefaultAEMaxGain", number_f(64));

	/*
	 * The sensor crop geometry the capture-graph builder reads off this format to resolve non-zero
	 * output dimensions (confirmed by a hook: -[FigCaptureSourceVideoFormat sensorCropDimensions] /
	 * postGDCCropDimensions] return these). Everything spans the full sensor: no GDC crop.
	 */
	put(f, "SensorCropWidth", number_i(sensor_width));
	put(f, "SensorCropHeight", number_i(sensor_height));
	put(f, "PreGDCSensorCropWidth", number_i(sensor_width));
	put(f, "PreGDCSensorCropHeight", number_i(sensor_height));
	put(f, "PostGDCCropWidth", number_i(sensor_width));
	put(f, "PostGDCCropHeight", number_i(sensor_height));
	put(f, "GeometricDistortionCorrectedNativeWidth", number_i(sensor_width));
	put(f, "GeometricDistortionCorrectedNativeHeight", number_i(sensor_height));

	put(outputs, "PrimaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "SecondaryScaler", output_info(sensor_width, sensor_height));
	put(outputs, "StillImage", output_info(sensor_width, sensor_height));
	put(f, "SupportedOutputs", outputs);
	return f;
}

/* ---- the stream ------------------------------------------------------------------------------------- */

#define HELD    3               /* the moving pictures kept from the pool after they are given (see deliver) */

struct output {
	const char *    name;
	CFDictionaryRef config;                 /* from VideoOutputConfigurations */
	bool            enabled;
	void *          handler;                /* a block: ^(CVPixelBufferRef, CMTime) */
	bool            said_shape;
	uint64_t        delivered, refused;
	CVPixelBufferRef held[HELD];            /* the pictures given last, kept from the pool (see deliver) */
	unsigned        held_next;
	bool            said_pool;
	bool            said_layout;            /* (redfin) the first moving picture's buffer layout said (layout_check) */
};

static void let_go(struct output *out);

#define OUTPUTS 3
static const char *const output_names[OUTPUTS] = { "PrimaryScaler", "SecondaryScaler", "StillImage" };

#define MAX_ZOOM        16              /* (the most the iPhone X's wide camera zooms digitally) */

/*
 * The device's cameras, a stream each, as the iPhone X's are in CMCapture's D22/AVCaptureSession.plist
 * (its devices' uniqueIDs, and the stream formats its formats and presets are matched to by sensor size
 * and frame rate): the wide camera as the back camera, the front one as the front camera. The kernel
 * gives one sensor's frames at a time; a stream's frames start with its own sensor's (see worker()).
 *
 * redfin (plan B3): the formats keep the iPhone X's sensor sizes and frame rates -- they are the keys the plist's
 * formats and presets are found by, and a size the plist does not have loses the AVCaptureDevice formats -- but
 * what they do is the Pixel 5's: each asks the kernel for a kind of sensor mode (REDWOOD_CAMERA_MODE_*: the photo
 * mode, the 16:9 >= 30 fps video mode, the >= 60 fps one), the pictures are scaled from whatever size the mode has
 * (MODE_CHANGED), and the frame rate is the mode's. The optics are the Pixel 5's (focal length in mm, f-number,
 * pixel pitch in um, horizontal field of view in degrees from the sensor's width and the focal length): IMX363
 * 4.38 mm (27 mm equivalent) f/1.7 1.4 um; IMX355 2.59 mm (24 mm eq.) f/2.0 1.12 um; IMX481 2.13 mm (16 mm eq.) f/2.2
 * 1.0 um. The ultra-wide camera is a third device (sensor 3) only with /private/var/local/camera-ultrawide: the
 * iPhone X has none, its port and formats are not in D22's plist, and how the capture stack takes that is for the
 * phone to show.
 */
static const char *mode_name(uint32_t kind);
static uint64_t frame_time(const struct redwood_camera_frame *f);

struct camera_format {
	int             width, height, fps;     /* the iPhone X's (the plist's keys) */
	uint32_t        kind;                   /* REDWOOD_CAMERA_MODE_*: the mode the kernel is asked for */
};

static const struct camera {
	uint32_t        sensor;         /* the kernel's (the frames' sensor, REDWOOD_CAMERA_SENSOR) */
	const char      *name, *unique_id;
	bool            turned;         /* its sensor the other way up from the iPhone's: the pictures turned half round */
	double          focal_length, f_number, pixel_size, fov;
	struct camera_format formats[2];        /* "Photo", and a video format */
	bool            lens_motor;     /* focus can move (where the kernel says so: the frames' focus) */
} cameras[3] = {
	{ 1, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 4.38, 1.7, 1.4, 65.6,
	  { { 4032, 3024, 30, REDWOOD_CAMERA_MODE_PHOTO }, { 4224, 2376, 60, REDWOOD_CAMERA_MODE_VIDEO60 } }, true },  /* "Photo", "Video-60" */
	/* MED-01: 4224x2376 is NOT the Pixel sensor's size: it is D22 AVCaptureSession.plist's FigCaptureStreamFormats
	 * "Video-60" SensorWidth/SensorHeight, the key CMCapture finds the iPhone X's 16:9 video formats by. 5f8738eb made it
	 * 4032x2268 (the real 16:9 of the IMX363): Camera lost every 16:9 video format and recorded 1504x1128 (4:3) at ~20 fps */
	/* redfin: the front IMX355's pictures came out upside down untouched (r18g, Camera.app's own thumbnail): turned,
	 * as HackiOS's phone's was */
	{ 2, "Front Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:1", true, 2.59, 2.0, 1.12, 70.9,
	  { { 3088, 2320, 30, REDWOOD_CAMERA_MODE_PHOTO }, { 3840, 2160, 30, REDWOOD_CAMERA_MODE_VIDEO } }, false },  /* "Photo", "Video-30" */
	/*
	 * (the iPhone 11's uniqueID for its ultra-wide) redfin: the IMX481's own modes (kernel, verified): photo 7,
	 * 2328x1746 at 30; video and video60 both 3, 2328x1310 at 60
	 */
	{ 3, "Back Ultra Wide Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:5", false, 2.13, 2.2, 1.0, 94.5,
	  { { 2328, 1746, 30, REDWOOD_CAMERA_MODE_PHOTO }, { 2328, 1310, 60, REDWOOD_CAMERA_MODE_VIDEO60 } }, false },
};
#define CAMERAS 3

/*
 * redfin: /private/var/local/camera-uw-as-back: the back camera (its name, uniqueID and port) streams from the ultra-wide
 * IMX481 (sensor 3), so that Camera.app has it with nothing changed on iOS's side: with the IMX481's formats, or -- the
 * file says "keys" -- with the iPhone X's back camera's (the plist's keys, should formats the plist does not have lose
 * the AVCaptureDevice formats). Without the file the back camera is the IMX363, as before.
 */
static const struct camera uw_as_back[2] = {
	{ 3, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 2.13, 2.2, 1.0, 94.5,
	  { { 2328, 1746, 30, REDWOOD_CAMERA_MODE_PHOTO }, { 2328, 1310, 60, REDWOOD_CAMERA_MODE_VIDEO60 } }, false },
	{ 3, "Back Camera", "com.apple.avfoundation.avcapturedevice.built-in_video:0", false, 2.13, 2.2, 1.0, 94.5,
	  { { 4032, 3024, 30, REDWOOD_CAMERA_MODE_PHOTO }, { 4224, 2376, 60, REDWOOD_CAMERA_MODE_VIDEO60 } }, false },
};

/* the camera the back camera's stream is (see uw_as_back) */
static const struct camera *
back_camera(void)
{
	char text[16] = "";
	int fd = open("/private/var/local/camera-uw-as-back", O_RDONLY);
	const struct camera *c;

	if (fd < 0) {
		c = &cameras[0];
	} else {
		ssize_t n = read(fd, text, sizeof(text) - 1);

		close(fd);
		text[n > 0 ? n : 0] = 0;
		c = &uw_as_back[strncmp(text, "keys", 4) == 0];
	}
	say("the back camera's stream is sensor %u (%s%s): formats %dx%d@%d, %dx%d@%d", c->sensor, c->sensor == 3 ? "the ultra-wide IMX481" :
	    "the wide IMX363", c == &cameras[0] ? "" : ", camera-uw-as-back", c->formats[0].width, c->formats[0].height, c->formats[0].fps,
	    c->formats[1].width, c->formats[1].height, c->formats[1].fps);
	return c;
}

struct stream {
	CMBaseObjectRef self;           /* (ws-cam-af) the stream's object, not retained: the notifications' sender */
	CFArrayRef      formats;
	CFDictionaryRef supported;
	CFDictionaryRef colour_info;    /* from VideoOutputsColorInfo */
	CFDictionaryRef metadata;       /* the last frame's (frame_metadata()), for a buffer that has none of its own */
	pthread_mutex_t metadata_lock;  /* (not `lock': AddAttachmentsToSampleBuffer may come while a frame is given out) */
	unsigned        stills_wanted;  /* photographs asked for by StillImageCaptureNow, not yet given */
	int             format_index;
	double          min_fps, max_fps;
	bool            min_fps_set;    /* (redfin) MinimumFrameRate was set by the graph */
	volatile bool   mode_wanted;    /* (redfin) FormatIndex changed while the frames run: the kernel to be asked for its mode */
	float           zoom;           /* ZoomFactor: the picture is the middle 1/zoom of the sensor each way */
	const struct camera *camera;
	CFStringRef     port;
	bool            af_now;         /* a focus asked for (AutoFocusNow and the like): a search at the next frame */
	bool            af_locked;      /* LockAFNow: no search but one asked for */
	float           af_window[4];   /* AFWindowParams: where to focus, as fractions of the frame (x0, y0, x1, y1) */
	struct output   out[OUTPUTS];
	pthread_mutex_t lock;
	volatile bool   running;
	volatile bool   graph_running;  /* the capture graph has started this stream: frames may be given out */
	uint64_t        asked_ms;       /* (redfin, cam-idle) when the stream was last begun (stream_begin), monotonic ms */
	/*
	 * redfin (B8): the worker threads. Each has the generation it was started for and goes when that is not the
	 * stream's any more; a stop waits for them a while (workers, worker_gone), not for ever: a worker can be
	 * inside the kernel's read for seconds while the sensor starts or stops.
	 */
	volatile unsigned generation;
	unsigned        workers;
	pthread_mutex_t worker_lock;
	pthread_cond_t  worker_gone;
	int             torch;
	uint64_t        frames, stills_given;
	uint64_t        previews;       /* (redfin) frames whose moving pictures were made: the stamp's number */
	/*
	 * redfin (plan B4-B7): what the capture stack asks of exposure, white balance, focus and the flash (the
	 * properties below; the worker takes a copy each frame, under ctl_lock).
	 */
	pthread_mutex_t ctl_lock;
	bool            ae_locked, ae_manual, limit_ae_range, awb_locked, awb_manual;
	float           ae_bias, ae_roi[4], ae_max_gain, manual_gain, wb_manual[3];
	uint32_t        ae_max_exposure_us, manual_us;
	double          ae_max_raw;     /* (ws-cam-video) MaxIntegrationTime as the graph set it, for its getter */
	int             af_mode;        /* AF_MODE_*: what focus does once it has found the sharpest */
	int32_t         manual_focus;   /* ManualFocusNow: where the lens is to go (0 infinity to 1023 macro), -1: nowhere */
	int32_t         manual_focus_cmd_id; /* MED-02: ManualFocusNow CommandID echoed in frame metadata once settled */
	volatile bool   has_focus;      /* the frames say where the lens is (a lens motor): HasAutoFocusPositionSensor */
	int             flash_mode;     /* FlashMode: 0 off, 1 on, 2 auto */
	int             still_flash;    /* the flash the latest StillImageCaptureNow asked for: 0 off, 1 on, 2 auto, -1 as FlashMode */
};

/* AF_MODE_*: after a search, focus keeps watching (continuous), or stays where it is (auto: one search) */
enum { AF_MODE_AUTO = 1, AF_MODE_CONTINUOUS = 2 };

static struct stream *
stream_of(CMBaseObjectRef o)
{
	return derived_storage(o);
}

static int
output_index(CFStringRef name)
{
	for (int i = 0; i < OUTPUTS; i++) {
		if (key_is(name, output_names[i])) {
			return i;
		}
	}
	return -1;
}

static OSStatus
stream_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct stream *s = stream_of(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "PortType")) {
		value = CFRetain(s->port);
	} else if (key_is(key, "UniqueID") || key_is(key, "ModelID")) {
		value = CFStringCreateWithCString(NULL, s->camera->unique_id, kCFStringEncodingUTF8);
	} else if (key_is(key, "NonLocalizedName") || key_is(key, "LocalizedName")) {
		value = CFStringCreateWithCString(NULL, s->camera->name, kCFStringEncodingUTF8);
	} else if (key_is(key, "Manufacturer")) {
		value = CFRetain(CFSTR("Apple Inc."));
	} else if (key_is(key, "SupportedFormatsArray")) {
		value = CFRetain(s->formats);
	} else if (key_is(key, "FormatIndex")) {
		value = number_i(s->format_index);
	} else if (key_is(key, "MinimumFrameRate")) {
		value = number_f(s->min_fps);
	} else if (key_is(key, "MaximumFrameRate")) {
		value = number_f(s->max_fps);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "TorchLevel")) {
		/* redfin (B6): the flashlight's level as the kernel has it (kern.sweet_torch, thousandths) */
		int level = 0;
		size_t size = sizeof(level);

		value = number_f(sysctlbyname("kern.sweet_torch", &level, &size, NULL, 0) == 0 && level > 0 ? level / 1000.0 : 0);
	} else if (key_is(key, "ExposureBias")) {
		value = number_i((int)lrint(exp2(s->ae_bias) * 256));   /* (8.8 linear gain, as set) */
	} else if (key_is(key, "FlashMode")) {
		value = number_i(s->flash_mode);
	} else if (key_is(key, "MaxIntegrationTime")) {
		value = s->ae_max_raw > 0 ? number_f(s->ae_max_raw) : number_i(s->ae_max_exposure_us ? s->ae_max_exposure_us : 1000000 / 15);
	} else if (key_is(key, "AEMaxGain")) {
		value = number_f(s->ae_max_gain > 0 ? s->ae_max_gain : 64);

	} else if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled")) {
		/*
		 * ReadWrite, but the capture-graph builder READS these back while it builds the graph
		 * (BWMultiStreamCameraSourceNode's _updateOutputsStorage does a getProperty: for
		 * VideoOutputConfigurations, not IfSupported:), and a failed read tears the graph down. Return
		 * what each output holds now.
		 */
		bool configs = key_is(key, "VideoOutputConfigurations");
		CFMutableDictionaryRef d = (CFMutableDictionaryRef)new_dict();

		pthread_mutex_lock(&s->lock);
		for (int i = 0; i < OUTPUTS; i++) {
			CFStringRef name = CFStringCreateWithCString(NULL, output_names[i], kCFStringEncodingUTF8);

			if (configs) {
				if (s->out[i].config != NULL) {
					CFDictionarySetValue(d, name, s->out[i].config);
				}
			} else {
				CFDictionarySetValue(d, name, s->out[i].enabled ? kCFBooleanTrue : kCFBooleanFalse);
			}
			CFRelease(name);
		}
		pthread_mutex_unlock(&s->lock);
		value = d;
	} else if (key_is(key, "VideoOutputsColorInfo")) {
		/*
		 * ReadWrite, and the capture graph READS it before it starts the session:
		 * -[BWMultiStreamCameraSourceNode _verifyColorSpacePropertiesForAllOutputs] does a
		 * getProperty:error: for it, and an error there fails the session's transition to running
		 * and tears the whole graph down again. What it holds matters only for an output whose
		 * colour space is not sRGB (_verifyColorSpacePropertiesForOutputID: returns at once when
		 * the output's colour space is 0), and sRGB is the only one this stream offers, so what
		 * the graph set is given back as it is.
		 */
		pthread_mutex_lock(&s->lock);
		value = s->colour_info != NULL ? CFRetain(s->colour_info) : new_dict();
		pthread_mutex_unlock(&s->lock);
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(s->supported);
	} else if (key_is(key, "FocalLength")) {
		value = number_f(s->camera->focal_length);     /* (the iPhone X's cameras', in millimetres) */
	} else if (key_is(key, "LensFNumber")) {
		value = number_f(s->camera->f_number);
	} else if (key_is(key, "PixelSize")) {
		/*
		 * The capture-graph builder REQUIRES this of the stream: -[BWFigVideoCaptureStream
		 * initWithCaptureStream:...] does a getProperty: (not IfSupported:) for it, and without it the
		 * init fails, so FigVideoCaptureSourcesActivateAndCreateDevices errors and the graph is never
		 * built. The sensor's pixel pitch in micrometres (the iPhone X cameras'); any value in
		 * (0, 100) is accepted.
		 */
		value = number_f(s->camera->pixel_size);
	} else if (key_is(key, "MaxZoomFactor")) {
		value = number_f(MAX_ZOOM);
	} else if (key_is(key, "ZoomFactor")) {
		value = number_f(s->zoom);
	} else if (key_is(key, "SupportedColorSpaces")) {
		CFNumberRef srgb = number_i(0);

		value = CFArrayCreate(NULL, (const void **)&srgb, 1, &kCFTypeArrayCallBacks);
		CFRelease(srgb);
	} else if (key_is(key, "ColorSpace") || key_is(key, "DeviceOrientation")) {
		value = number_i(0);
	} else if (key_is(key, "HasAutoFocusPositionSensor")) {
		/* redfin (B5): where the frames say where the lens is (the kernel's lens motor) */
		value = CFRetain(s->has_focus ? kCFBooleanTrue : kCFBooleanFalse);
	} else if (key_is(key, "HighCurrentTorchEnabled") || key_is(key, "DeferAdditionOfAttachments") ||
	    key_is(key, "ISPMotionDataEnabled")) {
		value = CFRetain(kCFBooleanFalse);
	} else {
		say_once("stream: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus torch_set(struct stream *s, CFTypeRef value);
static bool torch_ui(void);
static void torch_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

static double
dict_number(CFDictionaryRef d, const char *name, double otherwise)
{
	CFStringRef k = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	double n = otherwise;

	CFRelease(k);
	if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID()) {
		CFNumberGetValue(v, kCFNumberDoubleType, &n);
	}
	return n;
}

/* AFWindowParams: the first window, as fractions of the frame; none (or not one) is the middle */
static void
af_window(struct stream *s, CFTypeRef value)
{
	CFDictionaryRef w = NULL;
	double x0, y0, width, height;

	if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() && CFArrayGetCount(value) > 0) {
		w = CFArrayGetValueAtIndex(value, 0);
	}
	if (w == NULL || CFGetTypeID(w) != CFDictionaryGetTypeID() || (width = dict_number(w, "width", 0)) <= 0 ||
	    (height = dict_number(w, "height", 0)) <= 0) {
		s->af_window[0] = s->af_window[1] = 0.3f;
		s->af_window[2] = s->af_window[3] = 0.7f;
		return;
	}
	x0 = dict_number(w, "hStart", 0) / 1000;
	y0 = dict_number(w, "vStart", 0) / 1000;
	width /= 1000;
	height /= 1000;
	/* (at least a tenth of the frame each way, about the middle of what was asked) */
	if (width < 0.1) {
		x0 -= (0.1 - width) / 2;
		width = 0.1;
	}
	if (height < 0.1) {
		y0 -= (0.1 - height) / 2;
		height = 0.1;
	}
	x0 = x0 < 0 ? 0 : x0 + width > 1 ? 1 - width : x0;
	y0 = y0 < 0 ? 0 : y0 + height > 1 ? 1 - height : y0;
	s->af_window[0] = (float)x0;
	s->af_window[1] = (float)y0;
	s->af_window[2] = (float)(x0 + width);
	s->af_window[3] = (float)(y0 + height);
}

/*
 * The lens's travel focus uses (the kernel's positions: 0 infinity, 1023 macro). redfin (WS-A, kernel 0929): the back
 * camera's actuator is an ON Semi LC898129 (AF, OIS and EEPROM in one chip); the kernel maps 0..1023 onto its codes
 * 400..725 for now (to be widened from the EEPROM's calibration), so the whole of it is safe to use -- HackiOS's phone
 * stopped at 768 (an over-current on its LDO) and had a hard stop at 0. The IMX355 and IMX481 are fixed focus.
 */
#define AF_NEAR         0               /* (infinity) */
#define AF_FAR          REDWOOD_CAMERA_FOCUS_MAX        /* (macro) */
#define AF_STEP         64
#define AF_FINE         16

#define EV_BIAS_MAX     2.0             /* ExposureBias clamp, EV: Camera's own slider range */

/* ---- redfin (plan B4-B7): the controls' values ------------------------------------------------------------------- */

/* a number, a boolean as 0 or 1, or a CMTime's dictionary in seconds */
static bool
number_of(CFTypeRef value, double *n)
{
	if (value == NULL) {
		return false;
	}
	if (CFGetTypeID(value) == CFNumberGetTypeID()) {
		return CFNumberGetValue(value, kCFNumberDoubleType, n);
	}
	if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
		*n = CFBooleanGetValue(value) ? 1 : 0;
		return true;
	}
	if (CFGetTypeID(value) == CFDictionaryGetTypeID() && CFDictionaryContainsKey(value, CFSTR("timescale"))) {
		CMTime t = CMTimeMakeFromDictionary(value);

		if (CMTIME_IS_NUMERIC(t)) {
			*n = CMTimeGetSeconds(t);
			return true;
		}
	}
	return false;
}

static bool
name_has(CFStringRef key, const char *part)
{
	char name[128];

	return CFGetTypeID(key) == CFStringGetTypeID() && CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8) &&
	    strcasestr(name, part) != NULL;
}

/* the value under the first key with `part' in its name (a dictionary's), as a number */
static bool
dict_find(CFDictionaryRef d, const char *part, double *n, const char *not_part)
{
	CFIndex count = CFDictionaryGetCount(d);
	const void **keys = calloc((size_t)count + 1, sizeof(void *)), **values = calloc((size_t)count + 1, sizeof(void *));
	bool found = false;

	if (keys == NULL || values == NULL) {
		free(keys);
		free(values);
		return false;
	}
	CFDictionaryGetKeysAndValues(d, keys, values);
	for (CFIndex i = 0; i < count && !found; i++) {
		if (name_has(keys[i], part) && (not_part == NULL || !name_has(keys[i], not_part))) {
			found = number_of(values[i], n);
		}
	}
	free(keys);
	free(values);
	return found;
}

/*
 * A rectangle of the frame as fractions (x0, y0, x1, y1): a dictionary of X/Y/Width/Height (CGRect's) or
 * hStart/vStart/width/height (AFWindowParams'), or an array whose first item is one; thousandths where the numbers
 * are larger than 1. False: none (the whole frame).
 */
static bool
rect_of(CFTypeRef value, float r[4])
{
	double x = 0, y = 0, w = 0, h = 0;

	if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID()) {
		value = CFArrayGetCount(value) > 0 ? CFArrayGetValueAtIndex(value, 0) : NULL;
	}
	if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
		return false;
	}
	if (!dict_find(value, "width", &w, NULL) || !dict_find(value, "height", &h, NULL) || w <= 0 || h <= 0) {
		return false;
	}
	if (!dict_find(value, "hStart", &x, NULL)) {
		dict_find(value, "x", &x, "max");
	}
	if (!dict_find(value, "vStart", &y, NULL)) {
		dict_find(value, "y", &y, "max");
	}
	if (w > 1.001 || h > 1.001 || x > 1.001 || y > 1.001) {
		x /= 1000, y /= 1000, w /= 1000, h /= 1000;
	}
	if (w >= 0.98 && h >= 0.98) {
		return false;           /* (the whole frame) */
	}
	x = x < 0 ? 0 : x > 1 ? 1 : x;
	y = y < 0 ? 0 : y > 1 ? 1 : y;
	r[0] = (float)x;
	r[1] = (float)y;
	r[2] = (float)(x + w > 1 ? 1 : x + w);
	r[3] = (float)(y + h > 1 ? 1 : y + h);
	return r[2] > r[0] && r[3] > r[1];
}

/*
 * A custom exposure, however it comes (the names are not known here): a duration (a CMTime, seconds below 10,
 * microseconds above) under a key with "Integration", "Duration" or "Exposure" in its name, a gain under one with
 * "ISO" (ISOBase 32 is 1x), "Gain" or "AGC" (256 is 1x where it is that large). True if a duration was found.
 */
static bool
exposure_of(CFTypeRef value, uint32_t *us, float *gain)
{
	double d = 0, g = 0;

	if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
		return false;
	}
	if (!dict_find(value, "Integration", &d, NULL) && !dict_find(value, "Duration", &d, NULL) &&
	    !dict_find(value, "Exposure", &d, "Bias")) {
		return false;
	}
	*us = (uint32_t)(d < 10 ? d * 1e6 : d);
	*gain = 1;
	if (dict_find(value, "ISO", &g, NULL)) {
		*gain = (float)(g / 32);
	} else if (dict_find(value, "Gain", &g, NULL) || dict_find(value, "AGC", &g, NULL)) {
		*gain = (float)(g >= 64 ? g / 256 : g);
	}
	*gain = *gain < 1 ? 1 : *gain;
	return *us > 0;
}

/* white balance gains: R, G, B under keys with "Red"/"Green"/"Blue" (or "R"/"G"/"B" alone), or an array of three */
static bool
gains_of(CFTypeRef value, float g[3])
{
	double r = 0, gr = 0, b = 0;

	if (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() && CFArrayGetCount(value) == 3) {
		bool all = number_of(CFArrayGetValueAtIndex(value, 0), &r) && number_of(CFArrayGetValueAtIndex(value, 1), &gr) &&
		    number_of(CFArrayGetValueAtIndex(value, 2), &b);

		if (!all) {
			return false;
		}
	} else if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID() || !dict_find(value, "Red", &r, NULL) ||
	    !dict_find(value, "Green", &gr, NULL) || !dict_find(value, "Blue", &b, NULL)) {
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID() || !dict_find(value, "RGain", &r, NULL) ||
		    !dict_find(value, "GGain", &gr, NULL) || !dict_find(value, "BGain", &b, NULL)) {
			return false;
		}
	}
	if (r <= 0 || gr <= 0 || b <= 0) {
		return false;
	}
	/* (as ratios to green: whatever their unit, it goes) */
	g[0] = (float)(r / gr);
	g[1] = 1;
	g[2] = (float)(b / gr);
	return true;
}

/*
 * FlashMode: the capture stack sets it as a string (r21: "ForceFlashOff", "ForceFlashOn", "AutoFlash"), or a number (0 off,
 * 1 on, 2 auto); anything else leaves the mode as it was.
 */
static int
flash_mode_of(CFTypeRef value, int otherwise)
{
	double mode;

	if (value != NULL && CFGetTypeID(value) == CFStringGetTypeID()) {
		return name_has(value, "Off") ? 0 : name_has(value, "Auto") ? 2 : name_has(value, "On") ? 1 : otherwise;
	}
	if (number_of(value, &mode)) {
		return mode <= 0 ? 0 : mode >= 2 ? 2 : 1;
	}
	return otherwise;
}

/* StillImageCaptureNow's: how many pictures, and the flash (0 off, 1 on, 2 auto; -1 not said) */
static void
still_request(CFTypeRef value, unsigned *count, int *flash)
{
	double n;

	*count = 1;
	*flash = -1;
	if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
		return;
	}
	if (dict_find(value, "Flash", &n, "Torch")) {
		*flash = n <= 0 ? 0 : n >= 2 ? 2 : 1;
	}
	if ((dict_find(value, "NumberOf", &n, NULL) || dict_find(value, "Count", &n, NULL)) && n >= 1) {
		*count = n > 8 ? 8 : (unsigned)n;
	}
}

/* ManualFocusNow's lens position: AVFoundation's 0 (nearest) to 1 (furthest), as the kernel's 0 (infinity) to 1023 */
static int32_t
focus_of(CFTypeRef value)
{
	double p = -1;

	if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID()) {
		if (!dict_find(value, "LensPosition", &p, NULL) && !dict_find(value, "FocusPosition", &p, NULL) &&
		    !dict_find(value, "Position", &p, NULL)) {
			return -1;
		}
	} else if (!number_of(value, &p)) {
		return -1;
	}
	if (p >= 2147483640.0) {
		return -1;  /* AVCaptureLensPositionCurrent (INT_MAX): lock at current position */
	}
	if (p > 1.001) {
		return (int32_t)(p > 1023 ? 1023 : p);  /* (already a position) */
	}
	p = p < 0 ? 0 : p;
	return (int32_t)((1 - p) * (AF_FAR - AF_NEAR) + AF_NEAR + 0.5);
}

static OSStatus
stream_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct stream *s = stream_of(o);

	if (key_is(key, "FormatIndex")) {
		int64_t i = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberSInt64Type, &i);
		}
		if (i < 0 || i >= CFArrayGetCount(s->formats)) {
			return ERR_PARAM;
		}
		/* redfin (B3): the format's kind of sensor mode, asked of the kernel at the next frame (worker()) */
		if (s->format_index != (int)i) {
			s->mode_wanted = s->running;
		}
		s->format_index = (int)i;
		say("stream: format %lld (%s)", (long long)i, mode_name(s->camera->formats[i < 2 ? i : 0].kind));
		return 0;
	}
	if (key_is(key, "ZoomFactor")) {
		/*
		 * The zoom: the camera's pictures -- moving and still alike -- made of the middle of the sensor
		 * (src/camera_isp.c, crop()), as the iPhone's ISP crops for it. Digital: no more detail than
		 * that part of the sensor has.
		 */
		double zoom = 1;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &zoom);
		}
		zoom = zoom < 1 ? 1 : zoom > MAX_ZOOM ? MAX_ZOOM : zoom;
		if (fabs(zoom - s->zoom) >= 0.25 || (zoom == 1) != (s->zoom == 1)) {
			say("stream: zoom %.2fx", zoom);
		}
		s->zoom = (float)zoom;
		return 0;
	}
	if (key_is(key, "MinimumFrameRate") || key_is(key, "MaximumFrameRate")) {
		double fps = 0;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberDoubleType, &fps);
		}
		*(key_is(key, "MinimumFrameRate") ? &s->min_fps : &s->max_fps) = fps;
		s->min_fps_set |= key_is(key, "MinimumFrameRate");
		say_value("stream: set", key, value);  /* (redfin: AE keeps to them, see fps_limits()) */
		return 0;
	}
	if (key_is(key, "VideoOutputConfigurations") || key_is(key, "VideoOutputsEnabled") || key_is(key, "VideoOutputHandlers")) {
		bool configs = key_is(key, "VideoOutputConfigurations"), enabled = key_is(key, "VideoOutputsEnabled");

		say_once("stream: set", key, value);
		if (value == NULL || CFGetTypeID(value) != CFDictionaryGetTypeID()) {
			return 0;
		}
		pthread_mutex_lock(&s->lock);
		CFIndex n = CFDictionaryGetCount(value);
		const void **keys = calloc((size_t)n + 1, sizeof(void *)), **values = calloc((size_t)n + 1, sizeof(void *));

		CFDictionaryGetKeysAndValues(value, keys, values);
		for (CFIndex i = 0; i < n; i++) {
			int k = CFGetTypeID(keys[i]) == CFStringGetTypeID() ? output_index(keys[i]) : -1;
			struct output *out;

			if (k < 0) {
				say_once("stream: an output not here:", keys[i], NULL);
				continue;
			}
			out = &s->out[k];
			if (configs) {
				if (out->config != NULL) {
					CFRelease(out->config);
				}
				let_go(out);
				out->config = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ? CFRetain(values[i]) : NULL;
			} else if (enabled) {
				int64_t on = 1;

				if (CFGetTypeID(values[i]) == CFBooleanGetTypeID()) {
					on = CFBooleanGetValue(values[i]);
				} else if (CFGetTypeID(values[i]) == CFNumberGetTypeID()) {
					CFNumberGetValue(values[i], kCFNumberSInt64Type, &on);
				}
				out->enabled = on != 0;
			} else {
				CFTypeRef h = CFGetTypeID(values[i]) == CFDictionaryGetTypeID() ?
				    CFDictionaryGetValue(values[i], CFSTR("PixelBufferHandler")) : NULL;

				if (out->handler != NULL) {
					_Block_release(out->handler);
				}
				/* MED (msd 11-27 12:55 SIGBUS in give, 13:20 SIGSEGV in _Block_copy): at stop
				 * (-[BWMultiStreamCameraSourceNode _unregisterStreamOutputHandlers]) the graph sets
				 * PixelBufferHandler to a value that is NOT a block (an NSNumber placeholder): kept with
				 * CFRetain it was later called as a block (the jump into __NSCFNumber). Only a real block is
				 * kept, with Block_copy (a stack block moved to the heap); anything else = no handler. */
				if (h != NULL && !is_block(h)) {
					static unsigned said;

					if (said++ < 4) {
						say("PixelBufferHandler: not a block (%s): taken as no handler",
						    object_getClassName((id)h));
					}
					h = NULL;
				}
				out->handler = h != NULL ? (void *)_Block_copy(h) : NULL;
			}
		}
		free(keys);
		free(values);
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "StillImageCaptureNow")) {
		/*
		 * The shutter: the capture graph's still image coordinator asks for a photograph by writing
		 * this, with what it wants of it (how many pictures, the flash, the settings' number by which
		 * it will know the frames again). One frame of the sensor goes to the StillImage output for
		 * each ask.
		 */
		unsigned count;
		int flash;

		still_request(value, &count, &flash);
		/* redfin (test): /private/var/local/camera-force-flash: every photograph with the flash, whatever was asked (no UI needed) */
		if (access("/private/var/local/camera-force-flash", F_OK) == 0) {
			flash = 1;
		}
		pthread_mutex_lock(&s->lock);
		s->stills_wanted += count;      /* (redfin, B6: as many as asked for) */
		s->still_flash = flash;
		pthread_mutex_unlock(&s->lock);
		say_value("stream: a photograph asked for", key, value);
		return 0;
	}
	if (key_is(key, "VideoOutputsColorInfo")) {
		pthread_mutex_lock(&s->lock);
		if (s->colour_info != NULL) {
			CFRelease(s->colour_info);
		}
		s->colour_info = value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() ? CFRetain(value) : NULL;
		pthread_mutex_unlock(&s->lock);
		return 0;
	}
	if (key_is(key, "TorchLevel")) {
		return torch_set(s, value);
	}
	if (key_is(key, "HighCurrentTorchEnabled")) {
		/* redfin (torch1): the flashlight sets this before TorchLevel; the kernel's current is capped anyway */
		if (torch_ui()) {
			torch_log("%s: HighCurrentTorchEnabled %s (taken; the current stays within sweettorch_ma)", s->camera->name,
			    value == kCFBooleanTrue ? "true" : "false");
		}
		return 0;
	}
	/* ---- redfin (plan B4): exposure ---- */
	if (key_is(key, "LockAENow") || key_is(key, "UnlockAENow")) {
		double on = 1;

		number_of(value, &on);          /* (LockAENow false: unlocked) */
		pthread_mutex_lock(&s->ctl_lock);
		s->ae_locked = key_is(key, "LockAENow") && on != 0;
		if (!s->ae_locked) {
			s->ae_manual = false;
		}
		pthread_mutex_unlock(&s->ctl_lock);
		say("stream: exposure %s", s->ae_locked ? "locked" : "unlocked");
		return 0;
	}
	if (key_is(key, "ExposureBias")) {
		/*
		 * The unit is a linear gain in 8.8 fixed point, not EV: CMCapture's FigImageControl_SetExposureBias
		 * sends SInt32 lrintf(exp2(EV) * 256) clamped to 1..0xffff, either bare or in a dictionary with
		 * CommandID. So Camera's default +256 is 1.0x = 0 EV. (A float, as BWFigVideoCaptureDevice's
		 * setExposureTargetBias:requestID: wraps it, is already EV.) Clamped to Camera's slider range, +-2 EV.
		 */
		CFTypeRef v = value;
		double bias = 0, raw = 256;

		if (v != NULL && CFGetTypeID(v) == CFDictionaryGetTypeID()) {
			v = CFDictionaryGetValue(v, CFSTR("ExposureBias"));
		}
		if (v != NULL && CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberIsFloatType(v)) {
			number_of(v, &bias);
		} else if (number_of(v, &raw)) {
			bias = raw > 0 ? log2(raw / 256.0) : -EV_BIAS_MAX;
		}
		if (!(bias == bias)) {
			bias = 0;
		}
		s->ae_bias = (float)(bias < -EV_BIAS_MAX ? -EV_BIAS_MAX : bias > EV_BIAS_MAX ? EV_BIAS_MAX : bias);
		say_once("stream: set", key, value);
		say("stream: ExposureBias raw %.0f -> %+.2f EV", raw, s->ae_bias);
		return 0;
	}
	if (key_is(key, "RegionOfInterestForCameraControls") || key_is(key, "AEWindowParams")) {
		float r[4] = { 0, 0, 0, 0 };
		bool some = rect_of(value, r);

		pthread_mutex_lock(&s->ctl_lock);
		memcpy(s->ae_roi, r, sizeof(r));
		pthread_mutex_unlock(&s->ctl_lock);
		if (some) {
			say_value("stream: exposure: metered on", key, value);
		}
		return 0;
	}
	if (key_is(key, "MaxIntegrationTime")) {
		double us = 0;

		number_of(value, &us);
		/*
		 * redfin (ws-cam-video): the graph sets 25.0 for the video formats -- milliseconds (a 30 fps frame is 33 ms) --, which
		 * was taken as 25 us: the video formats' AE ended at exposure 0.0 ms, gain 8x, digital 5x, green 3 above black, and the
		 * preview and the recordings were black. Below 10: seconds; below 1000: milliseconds; else microseconds.
		 * /private/var/local/camera-maxint-old: the old reading (below 10 seconds, else microseconds).
		 */
		if (access("/private/var/local/camera-maxint-old", F_OK) == 0) {
			s->ae_max_exposure_us = us <= 0 ? 0 : us < 10 ? (uint32_t)(us * 1e6) : (uint32_t)us;
		} else {
			s->ae_max_exposure_us = us <= 0 ? 0 : us < 10 ? (uint32_t)(us * 1e6) : us < 1000 ? (uint32_t)(us * 1e3) : (uint32_t)us;
		}
		s->ae_max_raw = us;
		say("stream: MaxIntegrationTime %.3f taken as %u us", us, s->ae_max_exposure_us);
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "AEMaxGain")) {
		double g = 0;

		number_of(value, &g);
		s->ae_max_gain = (float)(g >= 256 ? g / 256 : g);
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "LimitAERange")) {
		double on = 0;

		number_of(value, &on);
		s->limit_ae_range = on != 0;
		say_once("stream: set", key, value);
		return 0;
	}
	if (key_is(key, "ExposureMode")) {
		double mode = 2;

		/* (AVCaptureExposureMode: 0 locked, 1 auto, 2 continuous, 3 custom) */
		number_of(value, &mode);
		pthread_mutex_lock(&s->ctl_lock);
		s->ae_locked = mode == 0;
		s->ae_manual = mode == 3 && s->manual_us != 0;
		pthread_mutex_unlock(&s->ctl_lock);
		say_value("stream: exposure:", key, value);
		return 0;
	}
	if (key_is(key, "ManualExposureNow") || key_is(key, "IntegrationTimeAndGain") || key_is(key, "ManualExposureParams") ||
	    key_is(key, "ExposureDurationAndISO")) {
		uint32_t us;
		float gain;

		say_value("stream: exposure:", key, value);
		if (exposure_of(value, &us, &gain)) {
			pthread_mutex_lock(&s->ctl_lock);
			s->ae_manual = true;
			s->manual_us = us;
			s->manual_gain = gain;
			pthread_mutex_unlock(&s->ctl_lock);
			say("stream: a custom exposure: %.2f ms at %.2fx", us / 1000.0, gain);
		}
		return 0;
	}
	/* ---- redfin (plan B7): white balance ---- */
	if (key_is(key, "LockAWBNow") || key_is(key, "UnlockAWBNow")) {
		double on = 1;

		number_of(value, &on);          /* (LockAWBNow false: unlocked) */
		pthread_mutex_lock(&s->ctl_lock);
		s->awb_locked = key_is(key, "LockAWBNow") && on != 0;
		if (!s->awb_locked) {
			s->awb_manual = false;
		}
		pthread_mutex_unlock(&s->ctl_lock);
		say("stream: white balance %s", s->awb_locked ? "locked" : "unlocked");
		return 0;
	}
	if (key_is(key, "ManualAWBGainsNow") || key_is(key, "WhiteBalanceGains") || key_is(key, "ManualWhiteBalanceGains")) {
		float g[3];

		say_value("stream: white balance:", key, value);
		if (gains_of(value, g)) {
			pthread_mutex_lock(&s->ctl_lock);
			memcpy(s->wb_manual, g, sizeof(g));
			s->awb_manual = true;
			pthread_mutex_unlock(&s->ctl_lock);
		}
		return 0;
	}
	/* ---- redfin (plan B6): the flash ---- */
	if (key_is(key, "FlashMode")) {
		int mode = flash_mode_of(value, s->flash_mode);

		say_value("stream: set", key, value);
		if (mode != s->flash_mode) {
			say("stream: flash mode %d (%s)", mode, mode == 0 ? "off" : mode == 1 ? "on" : "auto");
		}
		s->flash_mode = mode;
		return 0;
	}
	if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
	    key_is(key, "PeakTrackingFocusNow") || key_is(key, "LockAFNow") || key_is(key, "ManualFocusNow") ||
	    key_is(key, "AFWindowParams") || key_is(key, "AutoFocusMode")) {
		/*
		 * Camera.app's tap: AutoFocusMode "AutoFocusModeWeightedSum", AFWindowParams an array of
		 * { hStart, vStart, width, height, weight } in thousandths of the frame (the first window is
		 * the one taken here; an empty value is the middle), then AutoFocusNow (true). LockAFNow
		 * keeps the lens where it is until focus is asked for again.
		 */
		if (!key_is(key, "AFWindowParams") || (value != NULL && CFGetTypeID(value) == CFArrayGetTypeID() &&
		    CFArrayGetCount(value) > 0)) {
			say_value("stream: focus:", key, value);        /* (an empty window, the middle: often, unsaid) */
		}
		/*
		 * redfin (B5): ContinuousAutoFocusNow is a mode (focus keeps watching the scene and searches again), AutoFocusNow
		 * (and FocusNow, PeakTrackingFocusNow) one search that then stays (AVCaptureFocusModeAutoFocus); ManualFocusNow
		 * takes the lens where it is asked (AVFoundation's lens position) and keeps it there.
		 */
		pthread_mutex_lock(&s->ctl_lock);
		if (key_is(key, "AFWindowParams")) {
			af_window(s, value);
		} else if (key_is(key, "LockAFNow")) {
			double on = 1;

			number_of(value, &on);
			s->af_locked = on != 0;
		} else if (key_is(key, "ManualFocusNow")) {
			int32_t at = focus_of(value);
			double cmd = 0;

			s->af_locked = true;
			if (at >= 0) {
				s->manual_focus = at;
			}
			if (value != NULL && CFGetTypeID(value) == CFDictionaryGetTypeID() &&
			    dict_find(value, "CommandID", &cmd, NULL) && cmd > 0) {
				s->manual_focus_cmd_id = (int32_t)cmd;
			}
		} else if (key_is(key, "AutoFocusNow") || key_is(key, "ContinuousAutoFocusNow") || key_is(key, "FocusNow") ||
		    key_is(key, "PeakTrackingFocusNow")) {
			s->af_mode = key_is(key, "ContinuousAutoFocusNow") ? AF_MODE_CONTINUOUS : AF_MODE_AUTO;
			s->af_locked = false;
			s->manual_focus = -1;
			s->af_now = true;
		}
		pthread_mutex_unlock(&s->ctl_lock);
		return 0;
	}
	say_once("stream: set (not used)", key, value);
	return 0;
}

/*
 * the flashlight: TorchLevel (0 to 1) as thousandths to the kernel (HackiOS: /dev/redwood-torch; redfin: a sysctl).
 *
 * redfin (torch1): Control Centre's flashlight (AVFlashlight -> mediaserverd's FigFlashlight, CMCapture) takes the
 * back wide camera's stream from the device vendor (-[BWFigCaptureDeviceVendor copyStreamForFlashlightWithPosition:1
 * deviceType:2 forDevice:]), sets HighCurrentTorchEnabled on it if listed, then TorchLevel (a float 0..1) for every
 * level change and 0 for off. Its own level, availability (the vendor's active device) and overheating
 * (FigCaptureThermalMonitor's maxTorchLevel < 1) are kept in CMCapture, not asked of the stream.
 * Flag /var/local/camera-torch-ui (no file = on; a file starting with '0' = off, as before): every torch call is
 * written to /var/tmp/camera-torch.log, and while lit the level is written again every TORCH_REARM_S so the
 * kernel's on-time limit (sweettorch_secs, 120 s) does not put out a flashlight Control Centre shows as on; that
 * stops after TORCH_MAX_S, when the camera block reaches TORCH_HOT_DC, or when the kernel no longer has it lit (a
 * fault, or another program turned it off).
 */
#define TORCH_FLAG      "/var/local/camera-torch-ui"
#define TORCH_LOG       "/var/tmp/camera-torch.log"
#define TORCH_REARM_S   100             /* < sweettorch_secs (120) */
#define TORCH_POLL_S    2               /* the kernel's level looked at this often while lit (its own off seen soon) */
#define TORCH_MAX_S     1800            /* half an hour at most, then off */
#define TORCH_HOT_DC    750             /* kern.sweet_temp_camera, deci-degC: off (redfin 2026-11-18: was 600, off within 2 s of a warm phone) */
#define TORCH_WARM_DC   650             /* ... above this, at most TORCH_WARM_LEVEL (back to the level asked below TORCH_COOL_DC) */
#define TORCH_COOL_DC   620
#define TORCH_WARM_LEVEL 500            /* thousandths */

static pthread_mutex_t torch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t torch_cond = PTHREAD_COND_INITIALIZER;
static unsigned torch_want;             /* what the capture stack asked for, thousandths */
static uint64_t torch_generation;
static bool torch_keeper;

static bool
torch_ui(void)
{
	char c = '1';
	int fd = open(TORCH_FLAG, O_RDONLY);

	if (fd >= 0) {
		if (read(fd, &c, 1) != 1) {
			c = '1';
		}
		close(fd);
	}
	return c != '0';
}

static void torch_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void
torch_log(const char *format, ...)
{
	char line[300];
	struct timeval tv;
	va_list ap;
	int fd, n;

	gettimeofday(&tv, NULL);
	n = snprintf(line, sizeof(line), "%ld.%03d [%d] ", (long)tv.tv_sec, (int)(tv.tv_usec / 1000), getpid());
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	say("torch: %s", line);
	line[n++] = '\n';
	if ((fd = open(TORCH_LOG, O_WRONLY | O_APPEND | O_CREAT, 0644)) >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

static int
sysctl_int(const char *name, int *value)
{
	size_t size = sizeof(*value);

	return sysctlbyname(name, value, &size, NULL, 0);
}

static int
torch_write(unsigned thousandths)
{
	int kernel_level = (int)thousandths;

	return sysctlbyname("kern.sweet_torch", NULL, NULL, &kernel_level, sizeof(kernel_level));
}

/*
 * redfin (2026-11-18): the off the kernel or the keeper decided told to Control Centre. AVFlashlight (SpringBoard)
 * follows FigFlashlightRemote's kFigFlashlightNotification_Level ({kFigFlashlightNotificationPayloadKey_Value: level}),
 * which mediaserverd's flashlight server forwards from its FigFlashlight object on the local notification center. That
 * object is learnt from the notifications it posts itself (a listener for any object, added at the first TorchLevel);
 * the off is then posted as from it -- and to no object as well, while none has been seen. Each step is logged.
 */
typedef void (*cmnc_callback)(const void *center, const void *listener, CFStringRef name, const void *object, CFTypeRef payload);
static const void *torch_flashlight;    /* the FigFlashlight object, as seen on its own notifications */

static CFStringRef
torch_symbol(const char *name, CFStringRef otherwise)
{
	CFStringRef *p = dlsym(RTLD_DEFAULT, name);

	return p != NULL && *p != NULL ? *p : otherwise;
}

/* redfin (ws-cam-af): kFigCaptureStreamNotification_AFOperationCompleted from the stream, as H10ISP's (camera-afdone) */
static void
stream_post_af_done(struct stream *s, uint32_t at)
{
	static const void *(*center)(void);
	static OSStatus (*post)(const void *, CFStringRef, const void *, CFTypeRef);
	static unsigned posts;

	if (center == NULL || post == NULL) {
		center = dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter");
		post = dlsym(RTLD_DEFAULT, "CMNotificationCenterPostNotification");
	}
	if (center == NULL || post == NULL || s->self == NULL) {
		say("focus: done, but AFOperationCompleted cannot be posted (no CMNotificationCenter)");
		return;
	}
	OSStatus e = post(center(), torch_symbol("kFigCaptureStreamNotification_AFOperationCompleted", CFSTR("AFOperationCompleted")),
	    s->self, NULL);
	if (posts++ < 20 || e != 0) {
		say("focus: AFOperationCompleted posted (the lens at %u): %d", at, (int)e);
	}
}

static void
torch_heard(const void *center, const void *listener, CFStringRef name, const void *object, CFTypeRef payload)
{
	char n[64] = "?";
	float v = -1;

	(void)center;
	(void)listener;
	if (name != NULL) {
		CFStringGetCString(name, n, sizeof(n), kCFStringEncodingUTF8);
	}
	if (payload != NULL && CFGetTypeID(payload) == CFDictionaryGetTypeID()) {
		CFTypeRef x = CFDictionaryGetValue(payload, torch_symbol("kFigFlashlightNotificationPayloadKey_Value", CFSTR("Value")));

		if (x != NULL && CFGetTypeID(x) == CFNumberGetTypeID()) {
			CFNumberGetValue(x, kCFNumberFloatType, &v);
		}
	}
	if (object != NULL && object != __atomic_load_n(&torch_flashlight, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&torch_flashlight, object, __ATOMIC_RELEASE);
		torch_log("flashlight object %p learnt from its %s (%.3f)", object, n, v);
	} else {
		torch_log("heard %s (%.3f) from %p", n, v, object);
	}
}

static void
torch_ui_listen(void)
{
	static bool done;
	const void *(*center)(void) = dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter");
	OSStatus (*add)(const void *, const void *, cmnc_callback, CFStringRef, const void *, UInt32) =
	    dlsym(RTLD_DEFAULT, "CMNotificationCenterAddListener");

	if (done || center == NULL || add == NULL) {
		return;
	}
	done = true;
	add(center(), &torch_flashlight, torch_heard, torch_symbol("kFigFlashlightNotification_Level", CFSTR("FlashlightLevel")), NULL, 0);
	add(center(), &torch_flashlight, torch_heard, torch_symbol("kFigFlashlightNotification_Available", CFSTR("FlashlightAvailable")), NULL, 0);
}

/*
 * redfin (SEN-04): call FigFlashlight's own SetLevel(fl, 0) via its CMBaseObject vtable
 * (CMBaseObjectGetVTable(fl)->derived->set_level, offset +0x28 on iOS 16 CMCapture) so
 * FigFlashlight updates its internal level (otherwise re-enabling at the same level no-ops),
 * releases its sleep-prevention assertion, lets PowerOff tear down the device, AND posts
 * kFigFlashlightNotification_Level=0 to Control Centre / AVFlashlight.
 */
struct fig_cm_vtable {
	uint64_t version;
	const void *base;
	const void *derived;
};

struct fig_flashlight_vtable {
	uint64_t version;
	OSStatus (*is_available)(const void *, Boolean *);
	OSStatus (*is_overheated)(const void *, Boolean *);
	OSStatus (*power_on)(const void *);
	OSStatus (*power_off)(const void *);
	OSStatus (*set_level)(const void *, float);
	float (*get_level)(const void *);
};

static bool
torch_fig_set_off(const void *fl, const char *why)
{
	const struct fig_cm_vtable *(*get_vtable)(const void *) = dlsym(RTLD_DEFAULT, "CMBaseObjectGetVTable");
	CFTypeID (*get_type_id)(void) = dlsym(RTLD_DEFAULT, "FigFlashlightGetTypeID");

	if (fl == NULL || get_vtable == NULL) {
		return false;
	}
	if (get_type_id != NULL && CFGetTypeID(fl) != get_type_id()) {
		torch_log("off (%s): %p is not FigFlashlight (type %lu != %lu)", why, fl,
		    (unsigned long)CFGetTypeID(fl), (unsigned long)get_type_id());
		return false;
	}
	const struct fig_cm_vtable *vt = get_vtable(fl);
	const struct fig_flashlight_vtable *fvt = vt != NULL ? (const struct fig_flashlight_vtable *)vt->derived : NULL;
	if (fvt == NULL || fvt->set_level == NULL) {
		return false;
	}
	OSStatus e = fvt->set_level(fl, 0.0f);
	torch_log("off told to FigFlashlight (%s): SetLevel(0) on %p -> %d", why, fl, (int)e);
	return e == 0;
}

static void
torch_ui_off(const void *why_fl, const char *why)
{
	const void *(*center)(void) = dlsym(RTLD_DEFAULT, "CMNotificationCenterGetDefaultLocalCenter");
	OSStatus (*post)(const void *, CFStringRef, const void *, CFTypeRef) = dlsym(RTLD_DEFAULT, "CMNotificationCenterPostNotification");
	float zero = 0;
	CFNumberRef value;
	CFDictionaryRef payload;
	const void *k, *v;

	if (torch_fig_set_off(why_fl, why)) {
		return;
	}
	if (center == NULL || post == NULL) {
		torch_log("off not told to Control Centre: no CMNotificationCenter");
		return;
	}
	value = CFNumberCreate(NULL, kCFNumberFloatType, &zero);
	k = torch_symbol("kFigFlashlightNotificationPayloadKey_Value", CFSTR("Value"));
	v = value;
	payload = CFDictionaryCreate(NULL, &k, &v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	OSStatus e = post(center(), torch_symbol("kFigFlashlightNotification_Level", CFSTR("FlashlightLevel")), why_fl, payload);
	torch_log("off told to Control Centre (%s): Level 0 posted from %p (%d)", why, why_fl, (int)e);
	CFRelease(payload);
	CFRelease(value);
}

/* while lit: the level again before the kernel's time limit; see above */
static void *
torch_keep(void *arg)
{
	uint64_t since = mach_absolute_time();
	double rearmed_s = 0;
	const char *off_why = NULL;
	mach_timebase_info_data_t tb;
	bool dimmed = false;

	(void)arg;
	mach_timebase_info(&tb);
	pthread_mutex_lock(&torch_lock);
	while (torch_want > 0) {
		uint64_t generation = torch_generation;
		struct timespec until;
		struct timeval now;

		gettimeofday(&now, NULL);
		until.tv_sec = now.tv_sec + TORCH_POLL_S;
		until.tv_nsec = now.tv_usec * 1000;
		while (torch_want > 0 && generation == torch_generation &&
		    pthread_cond_timedwait(&torch_cond, &torch_lock, &until) == 0) {
		}
		if (torch_want == 0) {
			break;
		}
		if (generation != torch_generation) {
			since = mach_absolute_time();   /* a new level: its own time */
			rearmed_s = 0;
			dimmed = false;                 /* (written as asked by torch_set: looked at again in TORCH_POLL_S) */
			continue;
		}
		unsigned want = torch_want;
		int kernel = 0, camera = 0;
		double lit_s = (double)(mach_absolute_time() - since) * tb.numer / tb.denom / 1e9;
		const char *why = NULL;

		if (sysctl_int("kern.sweet_torch", &kernel) != 0 || kernel == 0) {
			why = "the kernel no longer has it lit (fault, time limit or another program)";

		} else if (sysctl_int("kern.sweet_temp_camera", &camera) == 0 && camera >= TORCH_HOT_DC) {
			why = "the camera block is hot";
		} else if (lit_s >= TORCH_MAX_S) {
			why = "on for the longest time allowed";
		} else if (!torch_ui()) {
			why = "flag " TORCH_FLAG " is 0";
		}
		if (why != NULL) {
			torch_want = 0;
			(void)torch_write(0);
			torch_log("off after %.0f s: %s (kernel %d, camera %d.%d C)", lit_s, why, kernel, camera / 10, camera % 10);
			off_why = why;
			break;
		}
		/* warm: a lower current; cooled: the level asked again */
		if (!dimmed && camera >= TORCH_WARM_DC && want > TORCH_WARM_LEVEL) {
			dimmed = true;
			rearmed_s = -TORCH_REARM_S;     /* (written below, now) */
		} else if (dimmed && camera > 0 && camera < TORCH_COOL_DC) {
			dimmed = false;
			rearmed_s = -TORCH_REARM_S;
		}
		if (dimmed && want > TORCH_WARM_LEVEL) {
			want = TORCH_WARM_LEVEL;
		}
		if (lit_s < rearmed_s + TORCH_REARM_S - TORCH_POLL_S / 2.0) {
			continue;       /* (lit, and not yet time to write it again) */
		}
		if (torch_write(want) != 0) {
			torch_log("again at %u of 1000 NOT TAKEN (%s): off", want, strerror(errno));
			torch_want = 0;
			off_why = "the level not taken again";
			break;
		}
		rearmed_s = lit_s;
		torch_log("again at %u of 1000 after %.0f s (camera %d.%d C)", want, lit_s, camera / 10, camera % 10);
	}
	torch_keeper = false;
	pthread_mutex_unlock(&torch_lock);
	if (off_why != NULL) {
		const void *fl = __atomic_load_n(&torch_flashlight, __ATOMIC_ACQUIRE);
		torch_ui_off(fl, off_why);  /* (outside the lock: SetLevel(0) re-enters torch_set(0)) */
	}
	return NULL;
}

static OSStatus
torch_set(struct stream *s, CFTypeRef value)
{
	float level = 0;
	uint32_t thousandths;
	bool ui = torch_ui();
	OSStatus rc = 0;

	if (ui) {
		torch_ui_listen();
	}
	if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		CFNumberGetValue(value, kCFNumberFloatType, &level);
	}
	level = level < 0 ? 0 : level > 1 ? 1 : level;
	thousandths = (uint32_t)(level * 1000 + 0.5f);
	/* redfin: the kernel's flashlight is sysctl kern.sweet_torch (xnu 0918, sweettorch=2), thousandths as here */
	if (torch_write(thousandths) != 0) {
		int e = errno;

		say("the flashlight at %u of 1000 NOT TAKEN (kern.sweet_torch: %s)", thousandths, strerror(e));
		if (ui) {
			torch_log("%s: TorchLevel %.3f -> %u of 1000 NOT TAKEN (%s)", s->camera->name, level, thousandths, strerror(e));
		}
		if (thousandths > 0) {
			rc = -12780; /* kFigCaptureStreamError_DeviceUnavailable */
		}
		thousandths = 0;
	} else if (ui) {
		torch_log("%s: TorchLevel %.3f -> %u of 1000", s->camera->name, level, thousandths);
	} else {
		say("the flashlight at %u of 1000", thousandths);
	}
	pthread_mutex_lock(&torch_lock);
	torch_want = ui ? thousandths : 0;
	torch_generation++;
	pthread_cond_broadcast(&torch_cond);
	if (torch_want > 0 && !torch_keeper) {
		pthread_t t;

		torch_keeper = pthread_create(&t, NULL, torch_keep, NULL) == 0;
		if (torch_keeper) {
			pthread_detach(t);
		} else {
			torch_log("no keeper thread: the kernel puts it out after its time limit");
		}
	}
	pthread_mutex_unlock(&torch_lock);
	return rc;
}

/* ---- the frames ------------------------------------------------------------------------------------- */

struct render_job {
	const struct isp *isp;
	const struct redwood_camera_frame *f;
	const uint8_t *raw;
	CVPixelBufferRef pb;
	uint32_t format, width, height, pieces;
	bool still;                     /* the photograph: every pixel of the sensor (isp_render_still_nv12) */
	const struct isp_nv12 *nv;      /* ws-cam-ife: an NV12 frame of the kernel's IFE pixel path (else RAW10) */
};

static void
render_piece(void *context, size_t i)
{
	struct render_job *j = context;
	uint32_t rows = (j->height + j->pieces - 1) / j->pieces, first = (uint32_t)i * rows, end = first + rows;

	first &= ~1u;
	end = i + 1 == j->pieces ? j->height : end & ~1u;
	if (j->nv != NULL) {
		/* ws-cam-ife: the hardware's picture, cropped and scaled as the processor's would be */
		if (j->format == PF_BGRA) {
			isp_render_bgra_from_nv12(j->isp, j->f, j->nv, CVPixelBufferGetBaseAddress(j->pb), CVPixelBufferGetBytesPerRow(j->pb),
			    j->width, j->height, first, end);
		} else {
			isp_render_from_nv12(j->isp, j->f, j->nv, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
			    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), CVPixelBufferGetBaseAddressOfPlane(j->pb, 1),
			    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
		}
	} else if (j->format == PF_BGRA) {
		isp_render_bgra(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddress(j->pb), CVPixelBufferGetBytesPerRow(j->pb), j->width,
		    j->height, first, end);
	} else if (j->still) {
		isp_render_still_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), CVPixelBufferGetBaseAddressOfPlane(j->pb, 1),
		    CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end, j->format == PF_420V);
	} else {
		isp_render_nv12(j->isp, j->f, j->raw, CVPixelBufferGetBaseAddressOfPlane(j->pb, 0), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),
		    CVPixelBufferGetBaseAddressOfPlane(j->pb, 1), CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1), j->width, j->height, first, end,
		    j->format == PF_420V);
	}
}

static CVPixelBufferRef
output_buffer(struct output *out)
{
	CVPixelBufferPoolRef pool = NULL;
	CVPixelBufferRef pb = NULL;
	CFTypeRef value = out->config != NULL ? CFDictionaryGetValue(out->config, CFSTR("BufferPool")) : NULL;

	/*
	 * The graph makes the pool itself and hands it over in the output's configuration
	 * (kFigCaptureStreamVideoOutputConfigurationKey_BufferPool), sized and laid out as the node
	 * behind the output wants it (an IOSurface each, extra rows at the bottom where a scaler wants
	 * them, as few buffers as the node holds at once) -- there is nothing for this side to choose,
	 * and a buffer of our own making is not one the graph would take. The configuration carries no
	 * width or height: the pool's buffers have them.
	 */
	if (value != NULL && CFGetTypeID(value) == CVPixelBufferPoolGetTypeID()) {
		pool = (CVPixelBufferPoolRef)value;
	}
	if (pool == NULL) {
		if (!out->said_shape) {
			out->said_shape = true;
			say("%s: no pool of the graph's in the configuration: no pictures", out->name);
		}
		return NULL;
	}
	for (unsigned i = 0; CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) != kCVReturnSuccess && i < HELD; i++) {
		/* a pool that will not grow that far: the oldest picture kept is the one to have */
		unsigned oldest = (out->held_next + i) % HELD;

		if (out->held[oldest] != NULL) {
			CVPixelBufferRelease(out->held[oldest]);
			out->held[oldest] = NULL;
		}
		if (!out->said_pool) {
			out->said_pool = true;
			say("%s: the graph's pool will not grow by %u: fewer pictures kept", out->name, HELD);
		}
	}
	if (pb == NULL) {
		/*
		 * The preview pool holds one buffer (MinimumBufferCount 1): while the graph still has it,
		 * there is none to be had, and this frame is not given out. Said at most every 300th frame.
		 */
		if (out->refused++ % 300 == 0) {
			say("%s: the graph's pool has no buffer to spare (%llu frames so)", out->name,
			    (unsigned long long)out->refused);
		}
		return NULL;
	}
	return pb;
}

typedef void (^pixel_buffer_handler)(CVPixelBufferRef, CMTime);

static void
let_go(struct output *out)
{
	for (unsigned i = 0; i < HELD; i++) {
		if (out->held[i] != NULL) {
			CVPixelBufferRelease(out->held[i]);
			out->held[i] = NULL;
		}
	}
}

static void
md_put(CFMutableDictionaryRef m, int key, CFTypeRef value)
{
	if (md_key[key] != NULL && value != NULL) {
		CFDictionarySetValue(m, md_key[key], value);
	}
	if (value != NULL) {
		CFRelease(value);
	}
}

/* redfin (B4-B7): what the frame's metadata say of the controls */
struct md_extra {
	int             af_status;      /* 2: searching (a photograph waits for it), 0 not */
	bool            af_locked, ae_locked, awb_locked, flash;
	float           cct;
	int32_t         manual_focus_cmd_id;
};

/* the frame's metadata, as H10ISP's stream gives them (see md_names) */
static CFDictionaryRef
frame_metadata(const struct isp *isp, const struct redwood_camera_frame *f, const struct isp_stats *st, CFStringRef port,
    const struct md_extra *x)
{
	CFMutableDictionaryRef m;
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9, analog = f->gain_unity ? (double)f->gain / f->gain_unity : 1;
	double total = analog * isp->sensor_digital * isp->digital, fps = f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 30;
	/* (green's level for a second at 1x, a quarter of it: a room's 70 or so, daylight's tens of thousands) */
	double lux = exposure > 0 && total > 0 ? st->mean[1] / (exposure * total) / 4 : 0;

	if (md_attachment == NULL) {
		return NULL;
	}
	m = (CFMutableDictionaryRef)new_dict();
	md_put(m, MD_PORT, CFRetain(port));
	md_put(m, MD_PTS, CMTimeCopyAsDictionary(CMClockMakeHostTimeFromSystemUnits(frame_time(f)), NULL));
	md_put(m, MD_EXPOSURE, number_f(exposure));
	md_put(m, MD_AGC, number_i((int64_t)(analog * 256 + 0.5)));
	md_put(m, MD_ISP_DGAIN, number_i((int64_t)(isp->digital * 256 + 0.5)));
	md_put(m, MD_SENSOR_DGAIN, number_i((int64_t)(isp->sensor_digital * 256 + 0.5)));
	md_put(m, MD_ISO_BASE, number_f(32));
	md_put(m, MD_FRAME_RATE, number_f(fps));
	md_put(m, MD_LUX, number_i((int64_t)(lux + 0.5)));
	md_put(m, MD_SNR, number_f(40 - 10 * log10(total < 1 ? 1 : total)));
	/* redfin (B4, B5, B7): as they are, not always settled and never locked */
	md_put(m, MD_AF_STATUS, number_i(x->af_status));
	md_put(m, MD_FOCUSING, number_i(0));
	md_put(m, MD_AE_STABLE, CFRetain(isp->ae_stable || x->ae_locked ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_AE_LOCKED, CFRetain(x->ae_locked ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_AWB_STABLE, CFRetain(isp->awb_stable || x->awb_locked ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_AWB_LOCKED, CFRetain(x->awb_locked ? kCFBooleanTrue : kCFBooleanFalse));
	md_put(m, MD_AF_LOCKED, CFRetain(x->af_locked ? kCFBooleanTrue : kCFBooleanFalse));
	if (f->focus != REDWOOD_CAMERA_NO_FOCUS) {
		/* (the kernel's position, 0 infinity to 1023 macro; and AVFoundation's lens position, 0 nearest to 1 furthest) */
		md_put(m, MD_FOCUS_POSITION, number_i(f->focus));
		md_put(m, MD_LENS_POSITION, number_f(f->focus <= AF_NEAR ? 1 : f->focus >= AF_FAR ? 0 :
		    1 - (double)(f->focus - AF_NEAR) / (AF_FAR - AF_NEAR)));
	}
	{
		/* (the gains as AVFoundation has them, the least 1; in 1024ths) */
		float least = isp->wb[0] < isp->wb[2] ? isp->wb[0] : isp->wb[2];

		least = least < isp->wb[1] ? least : isp->wb[1];
		least = least > 0 ? least : 1;
		md_put(m, MD_AWB_R, number_i((int64_t)(isp->wb[0] / least * 1024 + 0.5)));
		md_put(m, MD_AWB_G, number_i((int64_t)(isp->wb[1] / least * 1024 + 0.5)));
		md_put(m, MD_AWB_B, number_i((int64_t)(isp->wb[2] / least * 1024 + 0.5)));
	}
	if (x->cct > 0) {
		md_put(m, MD_AWB_CCT, number_i((int64_t)(x->cct + 0.5)));
		md_put(m, MD_CCT, number_i((int64_t)(x->cct + 0.5)));
	}
	if (x->manual_focus_cmd_id > 0) {
		put(m, "ManualFocusCommandID", number_i(x->manual_focus_cmd_id));
	}
	/*
	 * The zoom the picture was made with: the source node takes it for what the ISP applied
	 * (-[BWMultiStreamCameraSourceNode _ispAppliedZoomFactorFromSampleBufferMetadataDictionary:outputIndex:])
	 * and would make up the rest of what was asked for itself; without it, a zoomed preview stood still.
	 */
	md_put(m, MD_ZOOM, number_f(isp->zoom));
	return m;
}

/*
 * redfin (corrupted photographs): a buffer's layout as CoreVideo has it beside its IOSurface's own -- the size, the
 * format, each plane's offset from plane 0, bytes per row, width and height -- with MISMATCH where they differ, for the
 * first moving picture of a session and for every photograph (under the buffer's base address lock).
 */
static void
layout_check(const char *what, CVPixelBufferRef pb)
{
	IOSurfaceRef surface = CVPixelBufferGetIOSurface(pb);
	size_t planes = CVPixelBufferGetPlaneCount(pb), splanes = surface != NULL ? IOSurfaceGetPlaneCount(surface) : 0;
	uint32_t pf = CVPixelBufferGetPixelFormatType(pb);
	const uint8_t *base = planes ? CVPixelBufferGetBaseAddressOfPlane(pb, 0) : CVPixelBufferGetBaseAddress(pb);
	const uint8_t *sbase = surface != NULL ? (splanes ? IOSurfaceGetBaseAddressOfPlane(surface, 0) : IOSurfaceGetBaseAddress(surface)) : NULL;
	bool mismatch = surface == NULL || planes != splanes || base != sbase;

	say("%s: layout: %zux%zu %c%c%c%c, %zu planes; IOSurface %s %zux%zu %zu planes, base %s CoreVideo's", what,
	    CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb), pf >> 24, pf >> 16 & 255, pf >> 8 & 255, pf & 255, planes,
	    surface != NULL ? "" : "NONE", surface != NULL ? IOSurfaceGetWidth(surface) : 0, surface != NULL ? IOSurfaceGetHeight(surface) : 0,
	    splanes, base == sbase ? "at" : "NOT at");
	if (surface != NULL && (IOSurfaceGetWidth(surface) != CVPixelBufferGetWidth(pb) || IOSurfaceGetHeight(surface) != CVPixelBufferGetHeight(pb) ||
	    IOSurfaceGetPixelFormat(surface) != pf)) {
		mismatch = true;
	}
	for (size_t p = 0; p < (planes > splanes ? planes : splanes); p++) {
		const uint8_t *a = p < planes ? CVPixelBufferGetBaseAddressOfPlane(pb, p) : NULL;
		const uint8_t *b = surface != NULL && p < splanes ? IOSurfaceGetBaseAddressOfPlane(surface, p) : NULL;
		long off = a != NULL && base != NULL ? (long)(a - base) : -1, soff = b != NULL && sbase != NULL ? (long)(b - sbase) : -1;
		size_t bpr = p < planes ? CVPixelBufferGetBytesPerRowOfPlane(pb, p) : 0, sbpr = b != NULL ? IOSurfaceGetBytesPerRowOfPlane(surface, p) : 0;
		size_t w = p < planes ? CVPixelBufferGetWidthOfPlane(pb, p) : 0, sw = b != NULL ? IOSurfaceGetWidthOfPlane(surface, p) : 0;
		size_t h = p < planes ? CVPixelBufferGetHeightOfPlane(pb, p) : 0, sh = b != NULL ? IOSurfaceGetHeightOfPlane(surface, p) : 0;
		bool differs = off != soff || bpr != sbpr || w != sw || h != sh;

		mismatch |= differs;
		say("%s: layout: plane %zu: CoreVideo offset %ld bpr %zu %zux%zu; IOSurface offset %ld bpr %zu %zux%zu%s", what, p, off, bpr, w, h,
		    soff, sbpr, sw, sh, differs ? " MISMATCH" : "");
	}
	say("%s: layout: %s", what, mismatch ? "MISMATCH between CoreVideo and the IOSurface" : "CoreVideo and the IOSurface agree");
}

/*
 * redfin: /private/var/local/camera-dump-still: the photograph as it goes to the encoder (both NV12 planes, whole rows
 * of each plane's bytes per row) to /private/var/local/camera-still-<n>.nv12, at most 3 for mediaserverd's run.
 * (2026-10-30) Every photograph is looked at while the flag is there, and a photograph not dumped says why. mediaserverd
 * runs as mobile and /private/var/local is root's: the files are made there only if they are there already and writable
 * (`: > camera-still-1.nv12; chmod 666 ...`, 1 to 3) or the directory is; otherwise in the process's temporary directory,
 * and the line says where.
 */
static void
still_dump(CVPixelBufferRef pb, uint64_t sequence)
{
	static unsigned dumped;
	char path[256], dir[200];
	int fd, err;
	size_t bpr[2], rows[2], planes;
	bool written = true;

	if (access("/private/var/local/camera-dump-still", F_OK) != 0) {
		return;
	}
	if (dumped >= 3) {
		say("still dump: frame %llu not dumped: 3 dumped already this run", (unsigned long long)sequence);
		return;
	}
	planes = CVPixelBufferGetPlaneCount(pb);
	if (planes != 2) {
		uint32_t pf = CVPixelBufferGetPixelFormatType(pb);

		say("still dump: frame %llu not dumped: %zu planes (%c%c%c%c), not NV12's 2", (unsigned long long)sequence, planes, pf >> 24,
		    pf >> 16 & 255, pf >> 8 & 255, pf & 255);
		return;
	}
	for (size_t p = 0; p < 2; p++) {
		bpr[p] = CVPixelBufferGetBytesPerRowOfPlane(pb, p);
		rows[p] = CVPixelBufferGetHeightOfPlane(pb, p);
		if (CVPixelBufferGetBaseAddressOfPlane(pb, p) == NULL || bpr[p] == 0 || rows[p] == 0) {
			say("still dump: frame %llu not dumped: plane %zu has no address or size (base %p, bpr %zu, rows %zu; locked?)",
			    (unsigned long long)sequence, p, CVPixelBufferGetBaseAddressOfPlane(pb, p), bpr[p], rows[p]);
			return;
		}
	}
	snprintf(path, sizeof(path), "/private/var/local/camera-still-%u.nv12", dumped + 1);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) {
		size_t got = confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof(dir));

		err = errno;
		if (got == 0 || got > sizeof(dir)) {
			snprintf(dir, sizeof(dir), "/private/var/tmp/");
		}
		say("still dump: %s: %s; to the temporary directory %s instead", path, strerror(err), dir);
		snprintf(path, sizeof(path), "%s%scamera-still-%u.nv12", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", dumped + 1);
		if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) {
			say("still dump: frame %llu not dumped: %s: %s", (unsigned long long)sequence, path, strerror(errno));
			return;
		}
	}
	dumped++;
	for (size_t p = 0; p < 2 && written; p++) {
		const uint8_t *plane = CVPixelBufferGetBaseAddressOfPlane(pb, p);

		written = write(fd, plane, bpr[p] * rows[p]) == (ssize_t)(bpr[p] * rows[p]);
	}
	close(fd);
	say("still dump: frame %llu to %s: w %zu h %zu bpr0 %zu bpr1 %zu (plane 0 %zu rows, plane 1 %zu rows)%s", (unsigned long long)sequence,
	    path, CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb), bpr[0], bpr[1], rows[0], rows[1],
	    written ? "" : " NOT WRITTEN WHOLE");
}

/*
 * (ws-cam-lines) /private/var/local/camera-dumpprev: moving pictures as the plug-in leaves them in the graph's buffer
 * (both planes, whole rows of each plane's bytes per row), every 15th one up to 6 for mediaserverd's run, to
 * /private/var/local/camera-prev-<n>.<w>x<h>.<bpr0>.<bpr1>.<fourcc> when the file or directory is writable (else the
 * temporary directory), for finding where in the chain the preview's thin black lines come from.
 */
static void
prev_dump(CVPixelBufferRef pb, uint64_t sequence)
{
	static unsigned dumped, seen;
	char path[300], dir[200];
	int fd;
	size_t planes, bpr[2] = { 0, 0 }, rows[2] = { 0, 0 };
	uint32_t pf = CVPixelBufferGetPixelFormatType(pb);
	bool written = true;

	if (dumped >= 6 || access("/private/var/local/camera-dumpprev", F_OK) != 0 || seen++ % 15 != 14) {
		return;
	}
	planes = CVPixelBufferGetPlaneCount(pb);
	if (planes > 2) {
		return;
	}
	for (size_t p = 0; p < (planes ? planes : 1); p++) {
		bpr[p] = planes ? CVPixelBufferGetBytesPerRowOfPlane(pb, p) : CVPixelBufferGetBytesPerRow(pb);
		rows[p] = planes ? CVPixelBufferGetHeightOfPlane(pb, p) : CVPixelBufferGetHeight(pb);
	}
	char name[160];
	snprintf(name, sizeof(name), "camera-prev-%u.%zux%zu.%zu.%zu.%c%c%c%c", dumped + 1, CVPixelBufferGetWidth(pb),
	    CVPixelBufferGetHeight(pb), bpr[0], bpr[1], pf >> 24, pf >> 16 & 255, pf >> 8 & 255, pf & 255);
	snprintf(path, sizeof(path), "/private/var/local/%s", name);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) {
		size_t got = confstr(_CS_DARWIN_USER_TEMP_DIR, dir, sizeof(dir));

		if (got == 0 || got > sizeof(dir)) {
			snprintf(dir, sizeof(dir), "/private/var/tmp/");
		}
		snprintf(path, sizeof(path), "%s%s%s", dir, dir[strlen(dir) - 1] == '/' ? "" : "/", name);
		if ((fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) {
			say("preview dump: frame %llu not dumped: %s: %s", (unsigned long long)sequence, path, strerror(errno));
			return;
		}
	}
	dumped++;
	for (size_t p = 0; p < (planes ? planes : 1) && written; p++) {
		const uint8_t *plane = planes ? CVPixelBufferGetBaseAddressOfPlane(pb, p) : CVPixelBufferGetBaseAddress(pb);

		written = plane != NULL && write(fd, plane, bpr[p] * rows[p]) == (ssize_t)(bpr[p] * rows[p]);
	}
	close(fd);
	say("preview dump: frame %llu to %s%s", (unsigned long long)sequence, path, written ? "" : " NOT WRITTEN WHOLE");
}

/*
 * A picture of the frame into a buffer of the graph's (the scalers' moving picture, or the photograph: every pixel
 * of the sensor, isp_render_still_nv12), in pieces on every core. redfin (B8): without the stream's lock, so that the
 * capture stack's property calls do not wait for it (a 12 MP photograph took a second or more).
 */
static bool
render_into(struct output *out, CVPixelBufferRef pb, const struct isp *isp, const struct redwood_camera_frame *f, const uint8_t *raw,
    bool still)
{
	uint32_t pf = CVPixelBufferGetPixelFormatType(pb), width = (uint32_t)CVPixelBufferGetWidth(pb),
	    height = (uint32_t)CVPixelBufferGetHeight(pb);

	if (width == 0 || height == 0 || (pf != PF_420F && pf != PF_420V && pf != PF_BGRA)) {
		if (out->delivered == 0 && out->said_shape == false) {
			out->said_shape = true;
			say("%s: %ux%u %c%c%c%c buffers are not for this ISP", out->name, width, height, pf >> 24, pf >> 16 & 255,
			    pf >> 8 & 255, pf & 255);
		}
		return false;
	}
	CVPixelBufferLockBaseAddress(pb, 0);
	if (still || !out->said_layout) {
		out->said_layout |= !still;
		layout_check(out->name, pb);
	}

	struct isp_nv12 nv;
	struct render_job job = { isp, f, raw, pb, pf, width, height, 8, still && pf != PF_BGRA,
		isp_nv12_of(f, NULL, &nv) ? &nv : NULL };
	uint64_t began = mach_absolute_time();

	dispatch_apply_f(job.pieces, dispatch_get_global_queue(still ? QOS_CLASS_USER_INITIATED : QOS_CLASS_USER_INTERACTIVE, 0), &job,
	    render_piece);
	if (job.still) {
		static mach_timebase_info_data_t tb;

		if (tb.denom == 0) {
			mach_timebase_info(&tb);
		}
		double clipped, y = picture_y(pb, &clipped);

		say("%s: %ux%u made of every pixel of frame %llu in %.0f ms: luma mean %.0f, %.1f %% at 250 or above", out->name, width,
		    height, (unsigned long long)f->sequence, (double)(mach_absolute_time() - began) * tb.numer / tb.denom / 1e6, y,
		    clipped * 100);
		still_dump(pb, f->sequence);
	} else {
		prev_dump(pb, f->sequence);
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
	return true;
}

/*
 * redfin (2026-10-30): /private/var/local/camera-stamp (looked for at each stream start): every moving picture carries
 * the plug-in's preview frame number in its top left corner, for telling frames' order from screenshots: a start marker
 * (a white block, a black block), then the number's 16 bits, the most significant first, each a 32x32 block of luma 235
 * (1) or 16 (0), chroma 128 (BGRA: 235/16 grey). Only those 32 rows' first 576 pixels are touched.
 */
static volatile bool camera_stamp;
#define STAMP_BLOCK     32

static void
stamp_check(void)
{
	bool on = access("/private/var/local/camera-stamp", F_OK) == 0;

	if (on && !camera_stamp) {
		say("stamp on: the preview frame number in each moving picture's top left (marker 1 0, 16 bits MSB first, 32 px blocks)");
	} else if (!on && camera_stamp) {
		say("stamp off");
	}
	camera_stamp = on;
}

static void
stamp_picture(CVPixelBufferRef pb, uint32_t number)
{
	size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb), planes = CVPixelBufferGetPlaneCount(pb);
	int bits[18];

	if (w < 18 * STAMP_BLOCK || h < STAMP_BLOCK) {
		return;
	}
	bits[0] = 1;
	bits[1] = 0;
	for (int i = 0; i < 16; i++) {
		bits[2 + i] = number >> (15 - i) & 1;
	}
	CVPixelBufferLockBaseAddress(pb, 0);
	if (planes >= 2) {
		uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
		size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

		for (size_t r = 0; y != NULL && r < STAMP_BLOCK; r++) {
			for (int b = 0; b < 18; b++) {
				memset(y + r * ys + (size_t)b * STAMP_BLOCK, bits[b] ? 235 : 16, STAMP_BLOCK);
			}
		}
		for (size_t r = 0; uv != NULL && r < STAMP_BLOCK / 2; r++) {
			memset(uv + r * uvs, 128, 18 * STAMP_BLOCK);    /* (Cb Cr pairs: 18 blocks of 16 pairs, 2 bytes each = 32 x 18) */
		}
	} else {
		uint8_t *p = CVPixelBufferGetBaseAddress(pb);
		size_t bpr = CVPixelBufferGetBytesPerRow(pb);

		for (size_t r = 0; p != NULL && r < STAMP_BLOCK; r++) {
			for (int b = 0; b < 18; b++) {
				uint8_t v = bits[b] ? 235 : 16;
				uint8_t *q = p + r * bpr + (size_t)b * STAMP_BLOCK * 4;

				for (int x = 0; x < STAMP_BLOCK; x++, q += 4) {
					q[0] = q[1] = q[2] = v;
					q[3] = 255;
				}
			}
		}
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
}

/* redfin (B8): the picture made once for both scalers where their buffers are alike: copied, not made again */
static bool
copy_picture(CVPixelBufferRef from, CVPixelBufferRef to)
{
	size_t planes = CVPixelBufferGetPlaneCount(from);

	if (CVPixelBufferGetPixelFormatType(from) != CVPixelBufferGetPixelFormatType(to) ||
	    CVPixelBufferGetWidth(from) != CVPixelBufferGetWidth(to) || CVPixelBufferGetHeight(from) != CVPixelBufferGetHeight(to) ||
	    planes != CVPixelBufferGetPlaneCount(to)) {
		return false;
	}
	CVPixelBufferLockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
	CVPixelBufferLockBaseAddress(to, 0);
	for (size_t p = 0; p < (planes ? planes : 1); p++) {
		const uint8_t *a = planes ? CVPixelBufferGetBaseAddressOfPlane(from, p) : CVPixelBufferGetBaseAddress(from);
		uint8_t *b = planes ? CVPixelBufferGetBaseAddressOfPlane(to, p) : CVPixelBufferGetBaseAddress(to);
		size_t sa = planes ? CVPixelBufferGetBytesPerRowOfPlane(from, p) : CVPixelBufferGetBytesPerRow(from);
		size_t sb = planes ? CVPixelBufferGetBytesPerRowOfPlane(to, p) : CVPixelBufferGetBytesPerRow(to);
		size_t rows = planes ? CVPixelBufferGetHeightOfPlane(from, p) : CVPixelBufferGetHeight(from);

		for (size_t y = 0; a != NULL && b != NULL && y < rows; y++) {
			memcpy(b + y * sb, a + y * sa, sa < sb ? sa : sb);
		}
	}
	CVPixelBufferUnlockBaseAddress(to, 0);
	CVPixelBufferUnlockBaseAddress(from, kCVPixelBufferLock_ReadOnly);
	return true;
}

static void
attach(CVPixelBufferRef pb, CFDictionaryRef metadata)
{
	CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
	CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
	    kCVAttachmentMode_ShouldPropagate);
	if (metadata != NULL) {
		CFMutableDictionaryRef m = CFDictionaryCreateMutableCopy(NULL, 0, metadata);

		CVBufferSetAttachment(pb, md_attachment, m, kCVAttachmentMode_ShouldPropagate);
		CFRelease(m);
	}
}

/* the picture to the graph (under the stream's lock, the graph running, the handler the one the buffer was taken for) */
static void
give(struct output *out, CVPixelBufferRef pb, const struct redwood_camera_frame *f, bool still)
{
	CMTime pts;

	/* (redfin, after HakiOS 002b6d9: a NULL picture never reaches the graph -- dropped and said, not handed on) */
	if (pb == NULL || out->handler == NULL) {
		static unsigned dropped;

		if (dropped++ % 100 == 0) {
			say("give: a %s with no %s dropped (%u)", still ? "photograph" : "moving picture", pb == NULL ? "buffer" : "handler", dropped);
		}
		return;
	}
	pts = CMClockMakeHostTimeFromSystemUnits(frame_time(f));
	((pixel_buffer_handler)out->handler)(pb, pts);
	/*
	 * The moving picture's buffers are kept for HELD frames after they are given. The preview's pool
	 * would otherwise hand a buffer straight back -- the graph lets go of it as soon as it has passed
	 * it on -- while it is still on its way to the screen (the preview sink, Camera.app's image queue,
	 * the window server copying it), and the next frame drawn into it showed as bands of two frames,
	 * torn across. Kept, they make the pool take others. (One kept was not enough.)
	 */
	if (!still) {
		if (out->held[out->held_next] != NULL) {
			CVPixelBufferRelease(out->held[out->held_next]);
		}
		out->held[out->held_next] = pb;
		out->held_next = (out->held_next + 1) % HELD;
	} else {
		CVPixelBufferRelease(pb);
	}
	if (out->delivered++ == 0) {
		uint32_t pf = CVPixelBufferGetPixelFormatType(pb);

		say("%s: the first picture given (%zux%zu %c%c%c%c)", out->name, CVPixelBufferGetWidth(pb), CVPixelBufferGetHeight(pb),
		    pf >> 24, pf >> 16 & 255, pf >> 8 & 255, pf & 255);
	}
}

/*
 * redfin (B8): the photograph made on a queue of its own, from a copy of the frame and of the processor's state, while
 * the worker goes on with the moving picture; given to the graph only if the graph still runs and still has the
 * handler the buffer was taken for.
 */
struct still_job {
	CMBaseObjectRef o;
	int             output;
	CVPixelBufferRef pb;
	void            *handler;
	struct isp      isp;
	uint8_t         *frame;         /* the header and the RAW10 */
	CFDictionaryRef metadata;
};

static void
still_made(void *context)
{
	struct still_job *j = context;
	struct stream *s = stream_of(j->o);
	struct output *out = &s->out[j->output];
	const struct redwood_camera_frame *f = (const void *)j->frame;
	bool made = render_into(out, j->pb, &j->isp, f, j->frame + f->header_bytes, true);

	if (made) {
		attach(j->pb, j->metadata);
	}
	pthread_mutex_lock(&s->lock);
	if (made && s->graph_running && out->handler == j->handler) {
		give(out, j->pb, f, true);
		say("the photograph is given (%llu so far)", (unsigned long long)++s->stills_given);
	} else {
		CVPixelBufferRelease(j->pb);
		say("a photograph made and not given (%s)", made ? "the graph stopped or changed" : "its buffer is not for this ISP");
	}
	pthread_mutex_unlock(&s->lock);
	_Block_release(j->handler);
	if (j->metadata != NULL) {
		CFRelease(j->metadata);
	}
	free(j->frame);
	CFRelease(j->o);
	free(j);
}

static dispatch_queue_t
still_queue(void)
{
	static dispatch_once_t once;
	static dispatch_queue_t queue;

	dispatch_once(&once, ^{
		queue = dispatch_queue_create("redwood.camera-still", DISPATCH_QUEUE_SERIAL);
	});
	return queue;
}

/*
 * The scene's light as the cameras' tuning measures it (Qualcomm's lux index, higher is darker): about
 * 46 a doubling of exposure times gain, 197 at a 33 ms exposure and 1x -- the black level's ranges in
 * the tuning of the wide camera pair lux indexes with gains, 195-200 with 1-1.1x and 380-385 with
 * 15.9-16x, at the longest exposure a frame at 30 a second allows.
 */
static float
lux_index(const struct isp *isp, const struct redwood_camera_frame *f)
{
	double exposure = f->exposure_lines * (double)f->line_ns / 1e9 * f->gain / f->gain_unity * isp->digital;

	return (float)(197 + 46 * log2(exposure > 1e-6 ? exposure / 0.0333 : 1e-6 / 0.0333));
}

/*
 * The light's colour temperature: where the white balance is on the line of the tuning's reference
 * lights; without them, guessed from how much more the blue is raised than the red, by what is typical of a phone's sensor --
 * blue's gain over red's about 0.8 in daylight (6500 K), 1.3 under a fluorescent tube (4000 K), 2 under
 * a filament lamp (2850 K) -- between those on the logarithm of the ratio, and no further.
 */
static float
colour_temperature(const struct isp *isp)
{
	static const float ratio[3] = { 0.8f, 1.3f, 2.0f }, kelvin[3] = { 6500, 4000, 2850 };
	float r = isp->wb[0] > 0 ? isp->wb[2] / isp->wb[0] : 1, cct = isp_cct(isp);

	if (cct > 0) {
		return cct;     /* (by the tuning's reference lights) */
	}

	if (r <= ratio[0]) {
		return kelvin[0];
	}
	for (int i = 1; i < 3; i++) {
		if (r <= ratio[i]) {
			float t = logf(r / ratio[i - 1]) / logf(ratio[i] / ratio[i - 1]);

			return kelvin[i - 1] + t * (kelvin[i] - kelvin[i - 1]);
		}
	}
	return kelvin[2];
}

/*
 * Focus, where the camera has a lens motor (the frames' focus is a position, not REDWOOD_CAMERA_NO_FOCUS:
 * the wide camera's): by contrast, as there is nothing else to go by -- the sensor's phase-detection
 * pixels are not read. A search climbs from where the lens is: a step of AF_STEP one way, on that way
 * while the middle of the picture gets sharper, back the other way if the first step was not, until
 * two steps in a row are less sharp than the sharpest (or the travel, AF_NEAR to AF_FAR, ends); then
 * around the sharpest in steps of AF_FINE, and there it stays. Each place is measured two frames after
 * the lens was told to go there (it settles in less than one). The lens is only ever moved a step at a
 * time: thrown across its travel it knocked, audibly, against its stop at 0. In focus, it stays until
 * the middle has been a good deal less sharp or quite differently lit for a second, and then until
 * the picture has kept still for a third of one: no searching while the phone is being moved.
 * A focus asked for (a tap: AutoFocusNow, on the window AFWindowParams gave) sweeps instead: the
 * lens is walked to the nearer end of its travel, then measured towards the other in steps of
 * AF_STEP until it is past the sharpest (two steps in a row well under it), then around the sharpest
 * -- it finds what was tapped however far out of focus it was, where the climb gave up on the flat
 * of the curve.
 */
enum { AF_WATCH, AF_STEADY, AF_CLIMB, AF_SWEEP, AF_FINE_SEARCH, AF_SETTLE, AF_MANUAL };

struct af {
	int             state;
	uint32_t        at, target;     /* where the lens was told to go; where it is going a step at a time */
	unsigned        wait;           /* frames before the next measurement */
	int             way;            /* +1 nearer, -1 further */
	bool            turned;
	unsigned        worse;          /* steps in a row less sharp than the sharpest */
	uint32_t        start, best, fine_to;
	float           best_sharpness;
	float           sharpness, level;       /* in focus: the middle's, to watch */
	float           last_sharpness, last_level;
	unsigned        unlike, steady, steps;
	bool            now;            /* asked for: no waiting for the picture to keep still */
	bool            sweep;          /* ... and the whole travel measured */
	bool            sweep_fallback; /* KMV-11: tap-to-focus tries fast climb first; sweeps only if flat */
	float           best_prev_s, best_next_s;  /* KMV-11: 3-point parabolic peak bracket */
	float           prev_s;         /* sharpness at the previous coarse step */
	bool            has_prev, has_bracket;
	float           sum_sharpness, sum_level;
	unsigned        measured;
	/* redfin (B5) */
	bool            hold;           /* a one-off search (AF_MODE_AUTO) done: the lens stays until focus is asked for again */
	int32_t         manual_at;      /* the ManualFocusNow position being gone to or held (-1: none) */
	bool            started;        /* at and target are the kernel's */
	/* ws-cam-af: no search goes on for ever */
	unsigned        busy;           /* frames since this search (or move) began */
	unsigned        moving;         /* frames in a row the kernel said LENS_MOVING */
	uint32_t        good;           /* where the lens was last in focus (or the kernel put it): the fallback */
	bool            op;             /* a focus asked for (AutoFocusNow, ManualFocusNow) not done yet */
	bool            done;           /* ... done now: AFOperationCompleted to be posted (the worker clears it) */
};

/*
 * ws-cam-af: a search (or a walk somewhere) gets AF_BUSY_MAX frames (~6 s at 24 fps; a sweep of the whole travel in the dark is ~80);
 * then it is given up and the lens goes back to where it was last in focus. A LENS_MOVING flag that does not clear
 * (AF_MOVING_MAX frames in a row) is taken as stuck: the frames are measured anyway. Frames are never held back:
 * focus only ever skips its own measurement.
 */
#define AF_BUSY_MAX     150u
#define AF_MOVING_MAX   6u

/* whether focus is looking for the sharpest, or the lens is on its way somewhere (AFStatus; a photograph waits for it) */
static bool
af_searching(const struct af *af)
{
	return af->state == AF_CLIMB || af->state == AF_SWEEP || af->state == AF_FINE_SEARCH || af->state == AF_SETTLE ||
	    af->state == AF_MANUAL || (af->state == AF_STEADY && af->now) || af->at != af->target;
}

static void
af_go(int device, struct af *af, uint32_t target)
{
	struct redwood_camera_command c = { .command = REDWOOD_CAMERA_FOCUS };

	af->target = target < AF_NEAR ? AF_NEAR : target > AF_FAR ? AF_FAR : target;
	c.a = af->at < af->target ? (af->target - af->at > AF_STEP ? af->at + AF_STEP : af->target) :
	    (af->at - af->target > AF_STEP ? af->at - AF_STEP : af->target);
	af->at = c.a;
	/*
	 * The lens settles in a few milliseconds; what is spoilt is the frame being exposed while it moved
	 * (written at a frame's end, the next one's exposure has begun): one frame let go by before a
	 * measurement, none on the way.
	 */
	af->wait = af->at == af->target ? 1 : 0;
	af->steps++;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	(void)write(device, &c, sizeof(c));
}

static void
af_frame(int device, struct af *af, const struct redwood_camera_frame *f, const uint8_t *raw, const struct isp_nv12 *nv,
    const float window[4], bool locked, int mode, int32_t manual)
{
	float level, sharpness;
	unsigned needed = f->gain >= 16 * f->gain_unity ? 2 : 1;      /* (in the dark, two frames to a measurement) */

	if (f->focus == REDWOOD_CAMERA_NO_FOCUS) {
		af->done |= af->op;
		af->op = false;
		return;
	}
	if (!af->started) {
		af->started = true;
		af->at = af->target = af->good = f->focus;      /* (where the kernel put it) */
		af->manual_at = -1;
	}
	if (af_searching(af)) {
		if (++af->busy > AF_BUSY_MAX) {
			say("focus: gave up after %u frames (state %d, the lens at %u for %u, moving %u): back to %u", af->busy,
			    af->state, af->at, af->target, af->moving, af->good);
			af->busy = 0;
			af->moving = 0;
			af->now = af->sweep = false;
			af->state = AF_WATCH;
			af->hold = true;
			af->sharpness = 0;      /* (watching starts again from what it sees) */
			af->unlike = 0;
			af->wait = 0;
			af->target = af->at;
			if (af->at != af->good) {
				af_go(device, af, af->good);
			}
			af->done |= af->op;
			af->op = false;
			return;
		}
	} else {
		af->busy = 0;
	}
	/* redfin (B5): ManualFocusNow: the lens there, a step at a time, and held */
	if (manual >= 0 && manual != af->manual_at) {
		af->manual_at = manual;
		af->op = true;
		af->state = AF_MANUAL;
		af->now = af->sweep = false;
		af_go(device, af, (uint32_t)manual);
		return;
	}
	if (af->wait > 0) {
		af->wait--;
		return;
	}
	if (af->at != af->target) {
		af_go(device, af, af->target);          /* (the next step of a longer way) */
		return;
	}
	if (af->state == AF_MANUAL) {
		af->state = AF_WATCH;
		af->hold = true;
		say("focus: the lens at %u, as asked", af->at);
		af->done |= af->op;
		af->op = false;
		return;
	}
	/* redfin (B5): a frame exposed while the lens moved (the kernel's LENS_MOVING) is no measure of where it is */
	if (f->reserved[REDWOOD_CAMERA_R_FLAGS] & REDWOOD_CAMERA_LENS_MOVING) {
		if (++af->moving <= AF_MOVING_MAX) {
			return;
		}
		if (af->moving == AF_MOVING_MAX + 1) {
			say("focus: LENS_MOVING for %u frames in a row (the lens at %u): measured anyway", af->moving, af->at);
		}
	} else {
		af->moving = 0;
	}
	if (af->state == AF_WATCH && (locked || af->hold)) {
		return;                 /* (nothing to measure for) */
	}
	sharpness = nv != NULL ? isp_sharpness_nv12(f, nv, window[0], window[1], window[2], window[3], &level) :
	    isp_sharpness(f, raw, window[0], window[1], window[2], window[3], &level);         /* (ws-cam-ife) */
	af->sum_sharpness += sharpness;
	af->sum_level += level;
	if (++af->measured < needed) {
		return;
	}
	sharpness = af->sum_sharpness / af->measured;
	level = af->sum_level / af->measured;
	af->sum_sharpness = af->sum_level = 0;
	af->measured = 0;
	switch (af->state) {
	case AF_WATCH:
		if (locked || (af->sharpness > 0 && sharpness > af->sharpness * 0.75f && level > af->level * 0.75f &&
		    level < af->level * 1.35f)) {
			af->unlike = 0;
			return;
		}
		if (af->sharpness > 0 && ++af->unlike < 15) {
			return;
		}
		af->state = AF_STEADY;
		af->steady = 0;
		af->last_sharpness = sharpness;
		af->last_level = level;
		return;
	case AF_STEADY:
		if (fabsf(sharpness - af->last_sharpness) < 0.15f * af->last_sharpness && fabsf(level - af->last_level) < 0.1f * af->last_level) {
			af->steady++;
		} else {
			af->steady = 0;
		}
		af->last_sharpness = sharpness;
		af->last_level = level;
		if (af->steady < 10 && !af->now) {
			return;
		}
		af->now = false;
		/* KMV-11: even on tap-to-focus (af->sweep), try fast bidirectional climb first; only fall back to
		 * full-travel sweep if the initial +/-AF_STEP probe sees a flat sharpness curve (deeply defocused). */
		af->sweep_fallback = af->sweep;
		af->sweep = false;
		af->state = AF_CLIMB;
		af->best = af->start = af->at;
		af->best_sharpness = sharpness;
		af->prev_s = sharpness;
		af->best_prev_s = af->best_next_s = 0;
		af->has_prev = true;
		af->has_bracket = false;
		af->way = af->at + AF_STEP > AF_FAR ? -1 : 1;
		af->turned = false;
		af->worse = 0;
		af->steps = 0;
		af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
		return;
	case AF_CLIMB: {
		int next = (int)af->at + af->way * AF_STEP;
		bool end = next < AF_NEAR || next > AF_FAR;

		if (sharpness > af->best_sharpness * 1.02f) {
			af->best_prev_s = af->prev_s;
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->has_bracket = false;
			af->worse = 0;
		} else {
			if (af->worse == 0 && af->best != af->start && af->best_prev_s > 0 && sharpness < af->best_sharpness) {
				af->best_next_s = sharpness;
				af->has_bracket = true;
			}
			af->worse++;
		}
		af->prev_s = sharpness;
		if (af->worse < 2 && !end) {
			af_go(device, af, (uint32_t)next);
			return;
		}
		next = (int)af->best - af->way * AF_STEP;
		if (!af->turned && af->best == af->start && next >= AF_NEAR && next <= AF_FAR) {
			/* not sharper that way at all: the other way, from where it started */
			af->turned = true;
			af->way = -af->way;
			af->worse = 0;
			af->prev_s = af->best_sharpness;
			af->has_bracket = false;
			af_go(device, af, (uint32_t)next);
			return;
		}
		if (af->sweep_fallback && af->best == af->start && af->best_sharpness < sharpness * 1.06f) {
			/* Tap-to-focus on a flat defocused region: fall back to full-travel sweep. */
			af->sweep_fallback = false;
			af->state = AF_SWEEP;
			af->best_sharpness = -1;
			af->best_prev_s = af->best_next_s = 0;
			af->has_prev = false;
			af->has_bracket = false;
			af->worse = 0;
			af->way = af->at - AF_NEAR < AF_FAR - af->at ? 1 : -1;
			af_go(device, af, af->way > 0 ? AF_NEAR : AF_FAR);
			return;
		}
		af->sweep_fallback = false;
		if (af->has_bracket) {
			/* KMV-11: 3-point parabolic vertex jump straight to sub-step peak (1 move vs 5 fine steps). */
			float denom = 2.0f * (af->best_prev_s - 2.0f * af->best_sharpness + af->best_next_s);
			int est = (int)af->best;
			if (denom < -1e-6f) {
				float delta = (float)AF_STEP * (af->best_prev_s - af->best_next_s) / denom;
				if (delta > (float)AF_STEP) delta = (float)AF_STEP;
				if (delta < -(float)AF_STEP) delta = -(float)AF_STEP;
				est = (int)af->best + af->way * (int)lroundf(delta);
			}
			if (est < (int)AF_NEAR) est = (int)AF_NEAR;
			if (est > (int)AF_FAR) est = (int)AF_FAR;
			af->best = (uint32_t)est;
			af->state = AF_SETTLE;
			af_go(device, af, af->best);
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + AF_FINE > AF_FAR ? AF_FAR : af->best + AF_FINE;
		af_go(device, af, af->best > AF_FINE + AF_NEAR ? af->best - AF_FINE : AF_NEAR);
		return;
	}
	case AF_SWEEP:
		say("focus: sweep: %u %.4f", af->at, sharpness);
		if (sharpness > af->best_sharpness) {
			af->best_prev_s = af->has_prev ? af->prev_s : 0;
			af->best = af->at;
			af->best_sharpness = sharpness;
			af->has_bracket = false;
			af->worse = 0;
		} else {
			if (!af->has_bracket && af->best_prev_s > 0 && sharpness < af->best_sharpness) {
				af->best_next_s = sharpness;
				af->has_bracket = true;
			}
			if (sharpness < af->best_sharpness * 0.85f) {
				af->worse++;
			}
		}
		af->prev_s = sharpness;
		af->has_prev = true;
		if (af->worse < 2 && (int)af->at + af->way * AF_STEP >= AF_NEAR && (int)af->at + af->way * AF_STEP <= AF_FAR) {
			af_go(device, af, (uint32_t)((int)af->at + af->way * AF_STEP));
			return;
		}
		if (af->has_bracket) {
			float denom = 2.0f * (af->best_prev_s - 2.0f * af->best_sharpness + af->best_next_s);
			int est = (int)af->best;
			if (denom < -1e-6f) {
				float delta = (float)AF_STEP * (af->best_prev_s - af->best_next_s) / denom;
				if (delta > (float)AF_STEP) delta = (float)AF_STEP;
				if (delta < -(float)AF_STEP) delta = -(float)AF_STEP;
				est = (int)af->best + af->way * (int)lroundf(delta);
			}
			if (est < (int)AF_NEAR) est = (int)AF_NEAR;
			if (est > (int)AF_FAR) est = (int)AF_FAR;
			af->best = (uint32_t)est;
			af->state = AF_SETTLE;
			af_go(device, af, af->best);
			return;
		}
		af->state = AF_FINE_SEARCH;
		af->fine_to = af->best + AF_FINE > AF_FAR ? AF_FAR : af->best + AF_FINE;
		af_go(device, af, af->best > AF_FINE + AF_NEAR ? af->best - AF_FINE : AF_NEAR);
		return;
	case AF_FINE_SEARCH:
		if (sharpness > af->best_sharpness) {
			af->best = af->at;
			af->best_sharpness = sharpness;
		}
		if (af->at + AF_FINE <= af->fine_to) {
			af_go(device, af, af->at + AF_FINE);
			return;
		}
		af->state = AF_SETTLE;
		af_go(device, af, af->best);
		return;
	case AF_SETTLE:
		af->state = AF_WATCH;
		af->sharpness = sharpness;
		af->level = level;
		af->unlike = 0;
		af->hold = mode == AF_MODE_AUTO;        /* (redfin, B5: one search, and the lens stays) */
		af->good = af->at;                      /* (ws-cam-af: the fallback) */
		af->done |= af->op;
		af->op = false;
		say("focus: the lens at %u after %u moves (sharpness %.3f)%s", af->at, af->steps, sharpness, af->hold ? ", held" : "");
		return;
	case AF_MANUAL:
		return;
	}
}

/* the sensor's colour tuning, when the image has one (fw/camera-<sensor>.isp, tools/redfin-camtune.py) */
static void
load_tuning(struct isp *isp, uint32_t sensor)
{
	/* redfin: the kernel's sensors 1 back IMX363, 2 front IMX355, 3 ultra-wide IMX481 (xnu 0923); no macro camera */
	static const char *const names[] = { "none", "imx363", "imx355", "imx481" };
	char path[96];

	if (sensor >= sizeof(names) / sizeof(names[0])) {
		return;
	}
	snprintf(path, sizeof(path), "/private/var/local/fw/camera-%s.isp", names[sensor]);
	if (isp_load_tuning(isp, path)) {
		say("the %s's colour tuning from %s: %u colour matrices' lights, %u lens shadings'", names[sensor], path,
		    isp->tuning->ccm.lights, isp->tuning->lsc.lights);
	} else {
		say("no colour tuning for the %s (%s): no colour matrix, no lens shading", names[sensor], path);
		isp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });
		isp->lsc.on = false;
	}
}

static const char *
mode_name(uint32_t kind)
{
	return kind == REDWOOD_CAMERA_MODE_PHOTO ? "photo" : kind == REDWOOD_CAMERA_MODE_VIDEO ? "video" :
	    kind == REDWOOD_CAMERA_MODE_VIDEO60 ? "video60" : "auto";
}

/* the start of the frame's exposure, where the kernel gives it (reserved[1..2]), else when it was done */
static uint64_t
frame_time(const struct redwood_camera_frame *f)
{
	uint64_t sof = (uint64_t)f->reserved[REDWOOD_CAMERA_R_SOF_HI] << 32 | f->reserved[REDWOOD_CAMERA_R_SOF_LO];

	return sof != 0 && sof <= f->time ? sof : f->time;
}

/*
 * redfin (ws-cam-smooth): /private/var/local/camera-pace (looked for at each stream start): where the worker's time
 * goes, frame by frame -- the wait in read(), the processing (measure, AE, AF), the photograph's work, the picture's
 * render, the graph's handler (give) -- said once a second, and at once for a frame that came more than 250 ms after
 * the last one, with the sensor's own frame interval and the frames the kernel skipped (sequence gaps).
 */
struct pace {
	bool            on;
	uint64_t        sec_t0, last_read, last_sof;
	uint64_t        last_seq;
	unsigned        reads, given, refused, lost;
	double          gap_max, sof_max, wait_max, proc_max, still_max, render_max, give_max;
	double          proc_sum, render_sum, give_sum;
};

static double
pace_ms(uint64_t a, uint64_t b)
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return b > a ? (double)(b - a) * tb.numer / tb.denom / 1e6 : 0;
}

#define PACE_MAX(m, v)  do { double v_ = (v); if (v_ > (m)) { (m) = v_; } } while (0)

static void
pace_frame(struct pace *p, const struct redwood_camera_frame *f, uint64_t sof, uint64_t t0, uint64_t t1, uint64_t t2, uint64_t t3,
    uint64_t t4, uint64_t t5, int taken, unsigned given)
{
	double gap = p->last_read ? pace_ms(p->last_read, t1) : 0, sofd = p->last_sof ? pace_ms(p->last_sof, sof) : 0;
	unsigned lost = p->last_seq && f->sequence > p->last_seq + 1 ? (unsigned)(f->sequence - p->last_seq - 1) : 0;

	if (gap > 250) {
		say("pace: GAP %.0f ms before frame %llu (sensor %.0f ms, %u skipped by the kernel): read wait %.1f, proc %.1f, "
		    "still %.1f, render %.1f, give %.1f ms; exposure %.1f ms, frame %.1f ms", gap, (unsigned long long)f->sequence, sofd,
		    lost, pace_ms(t0, t1), pace_ms(t1, t2), pace_ms(t2, t3), pace_ms(t3, t4), pace_ms(t4, t5),
		    f->exposure_lines * (double)f->line_ns / 1e6, f->frame_lines * (double)f->line_ns / 1e6);
	}
	p->last_read = t1;
	p->last_sof = sof;
	p->last_seq = f->sequence;
	p->reads++;
	p->lost += lost;
	p->given += given;
	p->refused += taken == 0;
	PACE_MAX(p->gap_max, gap);
	PACE_MAX(p->sof_max, sofd);
	PACE_MAX(p->wait_max, pace_ms(t0, t1));
	PACE_MAX(p->proc_max, pace_ms(t1, t2));
	PACE_MAX(p->still_max, pace_ms(t2, t3));
	PACE_MAX(p->render_max, pace_ms(t3, t4));
	PACE_MAX(p->give_max, pace_ms(t4, t5));
	p->proc_sum += pace_ms(t1, t2);
	p->render_sum += pace_ms(t3, t4);
	p->give_sum += pace_ms(t4, t5);
	if (p->sec_t0 == 0) {
		p->sec_t0 = t1;
	} else if (pace_ms(p->sec_t0, t5) >= 1000) {
		double n = p->reads ? p->reads : 1;

		say("pace: %.2f s: %u frames read (%u skipped by the kernel), %u given, %u with no pool buffer; gap max %.0f ms, sensor "
		    "max %.0f; wait max %.0f; proc avg %.1f max %.0f; still max %.0f; render avg %.1f max %.0f; give avg %.1f max %.0f; "
		    "exposure %.1f ms, %.1f fps", pace_ms(p->sec_t0, t5) / 1000, p->reads, p->lost, p->given, p->refused, p->gap_max,
		    p->sof_max, p->wait_max, p->proc_sum / n, p->proc_max, p->still_max, p->render_sum / n, p->render_max, p->give_sum / n,
		    p->give_max, f->exposure_lines * (double)f->line_ns / 1e6,
		    f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 0);
		bool on = p->on;

		memset(p, 0, sizeof(*p));
		p->on = on;
		p->sec_t0 = t5;
		p->last_read = t1;
		p->last_sof = sof;
		p->last_seq = f->sequence;
	}
}

/* whether the frames are of the kind of mode the format wants (by their proportions and rate: the kernel says no more) */
static bool
mode_fits(const struct redwood_camera_frame *f, uint32_t kind)
{
	double aspect = f->height ? (double)f->width / f->height : 0;
	uint32_t fps_milli = f->reserved[REDWOOD_CAMERA_R_FPS_MILLI];

	switch (kind) {
	case REDWOOD_CAMERA_MODE_PHOTO:
		return aspect < 1.5;
	case REDWOOD_CAMERA_MODE_VIDEO:
		return aspect > 1.6;
	case REDWOOD_CAMERA_MODE_VIDEO60:
		return aspect > 1.6 && (fps_milli == 0 || fps_milli >= 59000);
	default:
		return true;
	}
}

/*
 * (ws-cam-binned) With /private/var/local/camera-binned, the back camera's photo format streams the IMX363's 2x2
 * binned mode (8: 2016x1512, a quarter of the bytes) while only the moving picture is wanted, and switches to the
 * full mode (the photo class: 4032x3024) for a photograph and back after it. The file may hold another mode's number.
 * ~0u: not for this camera, or no file.
 */
static uint32_t
binned_mode(const struct camera *camera)
{
	char text[16] = "";
	int fd = camera->sensor == 1 ? open("/private/var/local/camera-binned", O_RDONLY) : -1;
	ssize_t n;

	if (fd < 0) {
		return ~0u;
	}
	n = read(fd, text, sizeof(text) - 1);
	close(fd);
	return n > 0 && text[0] >= '0' && text[0] <= '9' ? (uint32_t)strtoul(text, NULL, 10) : 8;
}
enum { BIN_OFF, BIN_PREVIEW, BIN_FULL };

/*
 * The frame rate AE keeps to (redfin, B3): no slower than MinimumFrameRate -- but not below 15 a second unless the
 * graph asked for less than the format's 2 on purpose: the formats say 2, and AVFoundation passes that on as the
 * default --, no faster than MaximumFrameRate, as frame lengths in lines.
 */
static void
fps_limits(const struct stream *s, const struct redwood_camera_frame *f, struct isp *isp)
{
	double min_fps = s->min_fps_set && (s->min_fps > 2.5 || s->limit_ae_range) ? s->min_fps : 15, max_fps = s->max_fps;

	if (camera_min_fps > min_fps && !s->ae_manual) {
		/* (ws-cam-smooth: camera-minfps; at most the graph's MaximumFrameRate) */
		min_fps = max_fps > 0 && camera_min_fps > max_fps ? max_fps : camera_min_fps;
	}

	isp->max_frame_lines = 0;
	isp->min_frame_lines = 0;
	if (f->line_ns == 0) {
		return;
	}
	if (min_fps > 0) {
		double lines = 1e9 / (min_fps * f->line_ns);

		isp->max_frame_lines = lines < f->frame_lines_min ? f->frame_lines_min : f->frame_lines_max && lines > f->frame_lines_max ?
		    f->frame_lines_max : (uint32_t)lines;
	}
	if (max_fps > 0) {
		double lines = ceil(1e9 / (max_fps * f->line_ns));

		isp->min_frame_lines = lines > f->frame_lines_min ? (uint32_t)lines : 0;
		if (isp->max_frame_lines && isp->min_frame_lines > isp->max_frame_lines) {
			isp->max_frame_lines = isp->min_frame_lines;
		}
	}
}

static bool
worker_wanted(const struct stream *s, unsigned generation)
{
	return s->running && s->generation == generation;
}

/* a pause of `ms', cut short when the worker is not wanted any more */
static void
worker_pause(const struct stream *s, unsigned generation, unsigned ms)
{
	for (unsigned waited = 0; waited < ms && worker_wanted(s, generation); waited += 50) {
		usleep(50000);
	}
}

/*
 * redfin (cam-idle): a worker whose frames nobody wants goes. mediaserverd's format probe at its start
 * (csu_getBackings) reserves the streams and gives them back, never starting the graph: the frames went on for
 * ever (35% of a core, the sensor on). With no graph running, no PixelBufferHandler and no photograph asked for
 * for IDLE_MS (and no stream_begin in that time), the worker stops the stream itself and the kernel turns the
 * sensor off; the next RequestStreams or start begins it again. /var/local/redwood-cam-keepalive: as before.
 */
#define IDLE_MS         2000u
#define KEEPALIVE_FLAG  "/private/var/local/redwood-cam-keepalive"

static uint64_t
monotonic_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

static bool
camera_keepalive(void)
{
	return access(KEEPALIVE_FLAG, F_OK) == 0;
}

/* whether the stream was stopped for want of anyone wanting its frames (under the stream's lock: no race with stream_begin) */
static bool
stream_idle(struct stream *s, unsigned generation, uint64_t *since)
{
	uint64_t now = monotonic_ms();
	bool busy, stopped = false;

	if (now - *since < IDLE_MS) {
		/* (checked below only once the time is up: a lock a frame is cheap, but not needed) */
		pthread_mutex_lock(&s->lock);
		busy = s->graph_running || s->stills_wanted > 0;
		for (int i = 0; !busy && i < OUTPUTS; i++) {
			busy = s->out[i].handler != NULL;
		}
		if (busy) {
			*since = now;
		}
		pthread_mutex_unlock(&s->lock);
		return false;
	}
	if (camera_keepalive()) {
		*since = now;
		return false;
	}
	pthread_mutex_lock(&s->lock);
	busy = s->graph_running || s->stills_wanted > 0 || now - s->asked_ms < IDLE_MS;
	for (int i = 0; !busy && i < OUTPUTS; i++) {
		busy = s->out[i].handler != NULL;
	}
	if (busy) {
		*since = now;
	} else if (s->running && s->generation == generation) {
		s->running = false;
		s->generation++;
		stopped = true;
	}
	pthread_mutex_unlock(&s->lock);
	if (stopped) {
		say("stream: nobody has wanted the %s's frames for %u ms (no graph, no handler): they stop, the sensor off (%llu frames)",
		    s->camera->name, IDLE_MS, (unsigned long long)s->frames);
	}
	return stopped;
}

/* one worker has the kernel's camera open at a time: the next waits for the last to close it */
static pthread_mutex_t device_owner = PTHREAD_MUTEX_INITIALIZER;

/*
 * redfin (B6; 2026-10-30 as a phone does it): a photograph with the flash, on its way. PREFLASH: the LED at the torch's
 * current (FLASH c=1) for ~350 ms while AE meters the lit scene; METERED: the pre-flash off, the photograph's exposure
 * (from the ambient and the pre-flash's levels, the flash's part scaled by the main/pre current ratio) set; EXPOSING:
 * waiting for frames of that exposure, unlit; FIRING: the main flash asked for, the frame with FLASH_LIT the photograph.
 */
enum { SHOT_IDLE, SHOT_PREFLASH, SHOT_METERED, SHOT_EXPOSING, SHOT_FIRING };
#define PREFLASH_MA     100u    /* (the kernel caps a pre-flash at the torch's own most, sweettorch_ma, default 100) */
#define MAINFLASH_MA    300u    /* (the kernel's flash cap, 0933) */
#define PREFLASH_MS     350u
struct shot {
	int             state;
	unsigned        frames, waited, lit;
	uint32_t        lines, gain;    /* the exposure asked for it */
	float           digital;        /* ... and the processor's gain with it */
	uint32_t        dgain;          /* redfin (camera-flashae2): ... and the sensor's digital gain (EXPOSURE.d, 256 = 1x; 0: 1x as before) */
	uint64_t        t0, asked_at, fired_at;         /* ms (redwood_camera_ms) and frame numbers */
	unsigned        fires, lit_frames;              /* main flashes asked for (a lit frame missed: asked again), frames lit by one */
	char            seen[96];                       /* the frames read while waiting for the lit one ("+n" after fired_at, "*" lit) */
	/* the ambient exposure before the pre-flash (put back after the photograph) and its levels */
	uint32_t        amb_lines, amb_gain, amb_frame_lines, amb_dgain;
	float           amb_digital, amb_sensor_digital;
	double          amb_e, amb_mean, amb_bright;    /* exposure (lines x the sensor's gains), metered green, its brightest 1 % */
	double          pre_e, pre_mean, pre_bright;    /* the same on the last pre-flash-lit frame */
};

/* the frame's exposure as the levels measure it: lines x the sensor's analog and digital gain (the processor's not in it) */
static double
sensor_exposure(const struct isp *isp, const struct redwood_camera_frame *f)
{
	return f->exposure_lines * (double)f->gain / (f->gain_unity ? f->gain_unity : 256) * isp->sensor_digital;
}

/*
 * ws-cam-ife: /private/var/local/camera-ife (looked for at each opening of the kernel's camera): the back camera's moving
 * picture from the kernel's IFE pixel path (kernel 1257 with kern.sweet_ife >= 1): FORMAT NV12 is asked for and the
 * binned mode (camera-binned's, else 8) streams; the hardware demosaics, white balances (the gains AWB sends each
 * frame, with the processor's digital gain), applies the colour matrix (the tuning's, sent when it moves) and the gamma
 * (sRGB's, sent once), and the plug-in only crops and scales the NV12 into the graph's buffers. AE, AWB and AF measure
 * the NV12 back to the sensor's levels. Photographs: the full mode, which the kernel gives as RAW10, through the
 * processor as before. Frames that come as RAW10 (no pixel path in this kernel, or it failed) go the processor's way.
 * No file: exactly as before.
 */
#define IFE_FLAG        "/private/var/local/camera-ife"
/*
 * ws-cam-ife2 (kernel 1257 r4): /private/var/local/camera-ife-still: the photograph's full mode (4032x3024) also through
 * the IFE (FORMAT's b asks for it; without the flag, or a kernel before r4, the full mode comes as RAW10 and the
 * processor makes the photograph as before). /private/var/local/camera-ife-noshade: the tuning's lens shading is not sent
 * to the kernel (REDWOOD_CAMERA_COLOUR a 3; also kern.sweet_ife_lsc 0). Both looked for at each opening.
 */
#define IFE_STILL_FLAG  "/private/var/local/camera-ife-still"
#define IFE_NOSHADE_FLAG "/private/var/local/camera-ife-noshade"
#define IFE_LSC_FRAMES  15              /* a new shading at most every 15 frames */

struct ife_link {
	bool            on;
	uint32_t        wb_sent[3];     /* R, G, B, 256 = 1x */
	float           ccm_sent[3][3]; /* the colour matrix as the kernel has it (the frames' made with it) */
	bool            ccm_set;
	uint64_t        nv12_frames, raw_frames;
	/* (ws-cam-ife2) */
	bool            still, shade, lsc_set, lsc_failed;
	float           lsc_sent[3][LSC_H][LSC_W];      /* the shading as the kernel has it (R, G, B) */
	uint64_t        lsc_calls, lsc_tables;
};

static void
ife_start(int device, struct ife_link *l)
{
	struct {
		struct redwood_camera_command c;
		uint16_t        k[65];
	} g = { { .command = REDWOOD_CAMERA_COLOUR, .bytes = sizeof(g.k), .a = 2 } };
	struct redwood_camera_command fmt = { .command = REDWOOD_CAMERA_FORMAT, .a = REDWOOD_CAMERA_FORMAT_NV12 };
	bool still = cam_flag_bool("kern.sweet_cam_ife_still", IFE_STILL_FLAG, false, 5), shade = access(IFE_NOSHADE_FLAG, F_OK) != 0;

	size_t gn = sizeof(g.c) + sizeof(g.k);  /* (the command and its 65 knots: not the structure's padding) */
	ssize_t wg = 0;

	memset(l, 0, sizeof(*l));
	l->on = true;
	l->still = still;
	l->shade = shade;
	fmt.b = still ? 0xffffffffu : 0xfffffffeu;      /* (ws-cam-ife2) the modes wanted as NV12: mode 0 only with camera-ife-still */
	isp_gamma_knots(g.k);
	errno = 0;
	if ((wg = write(device, &g, gn)) != (ssize_t)gn || write(device, &fmt, sizeof(fmt)) != (ssize_t)sizeof(fmt)) {
		say("IFE pixel path: the kernel takes no COLOUR/FORMAT command (%zd of %zu bytes, %s): RAW10 frames", wg, gn,
		    errno ? strerror(errno) : "short");
		l->on = false;
		return;
	}
	say("IFE pixel path: NV12 asked for (camera-ife), the gamma sent; photographs %s; lens shading %s", still ?
	    "through the IFE too (camera-ife-still)" : "from RAW10 by the processor", shade ? "sent to the kernel" : "not sent (camera-ife-noshade)");
}

/*
 * (ws-cam-ife2) the tuning's lens shading (as the processor would apply it, R G B, interpolated by light and colour
 * temperature) to the kernel when it has moved by 1 % somewhere, at most every IFE_LSC_FRAMES frames: 17 x 13 grids of
 * R, Gr, Gb (both the green's), B in 1/4096ths. None (no tuning): the kernel's shading off. A kernel without it
 * (EINVAL): not asked again this opening.
 */
static void
ife_shading(int device, struct ife_link *l, const struct isp *isp)
{
	struct {
		struct redwood_camera_command c;
		uint16_t        h[4];
		uint16_t        g[4][LSC_H][LSC_W];
	} t;
	float moved = l->lsc_set ? 0 : 1;

	if (!l->shade || l->lsc_failed || l->lsc_calls++ % IFE_LSC_FRAMES != 0) {
		return;
	}
	if (!isp->lsc.on) {
		if (l->lsc_set) {
			struct redwood_camera_command off = { .command = REDWOOD_CAMERA_COLOUR, .a = 3 };

			(void)write(device, &off, sizeof(off));
			l->lsc_set = false;
			say("IFE pixel path: no lens shading in the tuning: the kernel's off");
		}
		return;
	}
	for (int c = 0; c < 3; c++) {
		for (int y = 0; y < LSC_H; y++) {
			for (int x = 0; x < LSC_W; x++) {
				float d = fabsf(isp->lsc.gain[c][y][x] - l->lsc_sent[c][y][x]) / (l->lsc_sent[c][y][x] > 0.1f ? l->lsc_sent[c][y][x] : 1);

				moved = d > moved ? d : moved;
			}
		}
	}
	if (moved <= 0.01f) {
		return;
	}
	memset(&t, 0, sizeof(t));
	t.c.command = REDWOOD_CAMERA_COLOUR;
	t.c.a = 3;
	t.c.bytes = sizeof(t.h) + sizeof(t.g);
	t.h[0] = LSC_W;
	t.h[1] = LSC_H;
	t.h[2] = 4;
	t.h[3] = 12;
	for (int y = 0; y < LSC_H; y++) {
		for (int x = 0; x < LSC_W; x++) {
			for (int k = 0; k < 4; k++) {
				float v = isp->lsc.gain[k == 0 ? 0 : k == 3 ? 2 : 1][y][x] * 4096;

				t.g[k][y][x] = (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : lrintf(v));
			}
		}
	}
	errno = 0;
	if (write(device, &t, sizeof(t)) != (ssize_t)sizeof(t)) {
		l->lsc_failed = true;
		say("IFE pixel path: the kernel takes no lens shading (%s): the hardware's picture unshaded", errno ? strerror(errno) : "short");
		return;
	}
	memcpy(l->lsc_sent, isp->lsc.gain, sizeof(l->lsc_sent));
	if (l->lsc_tables++ < 3) {
		say("IFE pixel path: lens shading sent (corners R %.2f G %.2f B %.2f, middle G %.2f)", isp->lsc.gain[0][0][0],
		    isp->lsc.gain[1][0][0], isp->lsc.gain[2][0][0], isp->lsc.gain[1][LSC_H / 2][LSC_W / 2]);
	}
	l->lsc_set = true;
}

/* the colour matrix, when it has moved, and the white balance (with the processor's gain), with AE's command if there is one */
static void
ife_send(int device, struct ife_link *l, const struct isp *isp, struct redwood_camera_command *ae, bool ae_now)
{
	struct {
		struct redwood_camera_command c;
		int32_t         m[9];
	} cm = { { .command = REDWOOD_CAMERA_COLOUR, .bytes = sizeof(cm.m), .a = 1 } };
	struct {
		struct redwood_camera_command c;
		uint32_t        wb[3];
	} e;
	float moved = l->ccm_set ? 0 : 1;
	uint32_t wb[3];
	bool wb_moved = false;

	ife_shading(device, l, isp);    /* (ws-cam-ife2) */

	for (int r = 0; r < 3; r++) {
		for (int c = 0; c < 3; c++) {
			float d = fabsf(isp->ccm[r][c] - l->ccm_sent[r][c]);

			moved = d > moved ? d : moved;
		}
	}
	if (moved > 0.01f) {
		for (int i = 0; i < 9; i++) {
			cm.m[i] = (int32_t)lrintf(isp->ccm[i / 3][i % 3] * 4096);
		}
		if (write(device, &cm, sizeof(cm)) == (ssize_t)sizeof(cm)) {
			memcpy(l->ccm_sent, isp->ccm, sizeof(l->ccm_sent));
			l->ccm_set = true;
		}
	}
	for (int c = 0; c < 3; c++) {
		float g = isp->wb[c] * isp->digital * 256;

		wb[c] = g < 16 ? 16 : g > 8191 ? 8191 : (uint32_t)lrintf(g);
		wb_moved = wb_moved || wb[c] * 1000 > l->wb_sent[c] * 1004 || wb[c] * 1004 < l->wb_sent[c] * 1000;
	}
	if (!ae_now && !wb_moved) {
		return;
	}
	if (ae_now) {
		e.c = *ae;
	} else {
		memset(&e.c, 0, sizeof(e.c));
		e.c.command = REDWOOD_CAMERA_EXPOSURE;  /* (a 0: the white balance alone) */
	}
	e.c.bytes = sizeof(e.wb);
	memcpy(e.wb, wb, sizeof(wb));
	if (write(device, &e, sizeof(e)) == (ssize_t)sizeof(e)) {
		memcpy(l->wb_sent, wb, sizeof(wb));
	}
}

struct worker_start {
	CMBaseObjectRef o;
	unsigned        generation;
};

/*
 * The frames of one opening of the kernel's camera: until the worker is not wanted, or the kernel's camera fails
 * (then the caller opens it again, a little later). The frame's size is learned from its header: a buffer that
 * is too small is made larger (a mode with more pixels: MODE_CHANGED), one that is larger is used as it is.
 */
static const char *
frames(CMBaseObjectRef o, unsigned generation, int device)
{
	struct stream *s = stream_of(o);
	struct redwood_camera_frame head;
	struct isp isp;
	struct isp_stats st;
	uint8_t *buffer = malloc(sizeof(head));
	size_t bytes = sizeof(head);
	uint32_t tuned_for = ~0u, width = 0, height = 0;
	bool switched = false, mode_asked = false;
	float lux = -1, cct = -1;
	struct af af = { 0 };
	struct shot shot = { 0 };
	unsigned failures = 0;
	const char *why = "stopped";
	uint64_t idle_since = monotonic_ms();
	/* (ws-cam-binned) the binned mode for the moving picture; the last frame's exposure, carried over a mode change */
	uint32_t bin_mode = binned_mode(s->camera), bin_gain = 0, bin_line_ns = 0, bin_settle = 0;
	struct ife_link ife = { 0 };

	if (s->camera->sensor == 1 && cam_flag_bool("kern.sweet_cam_ife", IFE_FLAG, false, 6)) {
		ife_start(device, &ife);        /* (ws-cam-ife) */
		bin_mode = ife.on && bin_mode == ~0u ? 8 : bin_mode;
	}
	int bin = bin_mode != ~0u ? BIN_PREVIEW : BIN_OFF;
	uint64_t bin_ns = 0, bin_since = 0;
	/*
	 * redfin (ws-cam-video): /private/var/local/camera-vid-binned: the back camera's video formats stream the binned 4:3 mode
	 * too (8, 2016x1512, through the IFE pixel path as NV12) instead of the 16:9 video mode (2016x1136), which the kernel's
	 * IFE does not take: those frames came as RAW10 and were demosaicked here at 120-150 ms a frame on every core (7 fps,
	 * mediaserverd ~600 % CPU, the recording's software encoder starved). The picture is the 16:9 middle of the 4:3 frame
	 * (the NV12 render crops to the output's proportions), as the 16:9 mode's own field of view is.
	 */
	bool vid_bin = bin != BIN_OFF && ife.on && s->camera->sensor == 1 && cam_flag_bool("kern.sweet_cam_vid_binned", "/private/var/local/camera-vid-binned", false, 7);

	if (vid_bin) {
		say("video formats from the binned mode %u through the IFE (camera-vid-binned)", bin_mode);
	}

	struct pace pace = { .on = access("/private/var/local/camera-pace", F_OK) == 0 };
	uint64_t pt0 = 0, pt1 = 0, pt2 = 0, pt3 = 0, pt4 = 0;

	if (pace.on) {
		say("pace: on (camera-pace)");
	}
	isp_init(&isp);
	while (buffer != NULL && worker_wanted(s, generation)) {
		if (stream_idle(s, generation, &idle_since)) {
			why = "nobody wants them";
			break;
		}
		pt0 = mach_absolute_time();
		ssize_t n = read(device, buffer, bytes);

		pt1 = mach_absolute_time();
		const struct redwood_camera_frame *f = (const void *)buffer;
		size_t need;

		if (n < 0 && errno == EIO) {
			why = "the kernel's camera has had a fault";
			break;
		}
		bool nv12 = n >= (ssize_t)offsetof(struct redwood_camera_frame, reserved) && f->format == REDWOOD_CAMERA_FORMAT_NV12;

		if (n < (ssize_t)offsetof(struct redwood_camera_frame, reserved) || memcmp(f->magic, REDWOOD_CAMERA_MAGIC, 8) != 0 ||
		    f->header_bytes < offsetof(struct redwood_camera_frame, reserved) || f->header_bytes > 4096 ||
		    f->stride < (nv12 ? f->width : f->width * 10 / 8) || f->height == 0) {
			if (!(n < 0 && (errno == EAGAIN || errno == EINTR)) && ++failures >= 5) {
				why = n < 0 ? strerror(errno) : "frames that are not frames";
				break;
			}
			continue;
		}
		need = f->header_bytes + (size_t)f->stride * f->height;
		need += nv12 ? (size_t)f->stride * ((f->height + 1) / 2) : 0;   /* (ws-cam-ife: the CbCr plane) */
		if (f->sensor != s->camera->sensor) {
			/* another camera's frames (the kernel's last sensor): changed, and the next ones are this one's */
			if (!switched) {
				struct redwood_camera_command c = { .command = REDWOOD_CAMERA_SENSOR, .a = s->camera->sensor, .b = REDWOOD_CAMERA_MODE_ANY,
					.c = s->camera->formats[s->format_index & 1].kind };

				c.b = bin == BIN_PREVIEW && c.c == REDWOOD_CAMERA_MODE_PHOTO ? bin_mode : c.b;      /* (ws-cam-binned) */
				if (vid_bin && c.c != REDWOOD_CAMERA_MODE_PHOTO) {
					c.b = bin_mode;         /* (ws-cam-video: camera-vid-binned) */
					c.c = REDWOOD_CAMERA_MODE_PHOTO;
				}

				switched = mode_asked = true;
				s->mode_wanted = false;
				say("the kernel's frames are camera %u's: to %u, the %s (a %s mode)", f->sensor, s->camera->sensor, s->camera->name,
				    mode_name(c.c));
				(void)write(device, &c, sizeof(c));
			}
			continue;
		}
		if (need > bytes) {
			uint8_t *larger = realloc(buffer, need);

			if (larger == NULL) {
				why = "no memory for a frame";
				break;
			}
			buffer = larger;
			bytes = need;
			continue;       /* (this frame is lost: its bytes did not fit) */
		}
		if ((size_t)n < need) {
			if (++failures >= 5) {
				why = "frames shorter than their headers say";
				break;
			}
			continue;
		}
		failures = 0;
		if (f->width != width || f->height != height || (f->reserved[REDWOOD_CAMERA_R_FLAGS] & REDWOOD_CAMERA_MODE_CHANGED)) {
			say("frames of %ux%u from the kernel (the %s, %.1f fps mode%s)", f->width, f->height, s->camera->name,
			    f->reserved[REDWOOD_CAMERA_R_FPS_MILLI] / 1000.0, f->reserved[REDWOOD_CAMERA_R_FLAGS] & REDWOOD_CAMERA_MODE_CHANGED ?
			    ", a new mode" : "");
			width = f->width;
			height = f->height;
		}
		/*
		 * (ws-cam-binned) a mode change of the back camera's: the exposure kept in time, not lines (the modes' lines differ),
		 * and AE waits for it. The photo format's binned mode is asked for with the flag; without it, one left over from
		 * an earlier opening is not kept.
		 */
		const struct camera_format *fmt = &s->camera->formats[s->format_index & 1];
		bool small = (int)f->width < fmt->width, bin_able = s->camera->sensor == 1 && fmt->kind == REDWOOD_CAMERA_MODE_PHOTO;
		bool bin_want = bin_able && bin == BIN_PREVIEW;

		if (bin != BIN_OFF && bin_ns != 0 && f->line_ns != 0 && f->line_ns != bin_line_ns &&
		    (f->reserved[REDWOOD_CAMERA_R_FLAGS] & REDWOOD_CAMERA_MODE_CHANGED)) {
			struct redwood_camera_command e = { .command = REDWOOD_CAMERA_EXPOSURE, .a = (uint32_t)(bin_ns / f->line_ns), .b = bin_gain };

			e.a = e.a < 4 ? 4 : e.a;
			isp.asked = true;
			isp.asked_lines = e.a;
			isp.asked_gain = e.b;
			isp.asked_frame_lines = 0;
			isp.asked_digital = 0;
			isp.asked_frames = 0;
			bin_settle = 0;
			(void)write(device, &e, sizeof(e));
		}
		bin_ns = (uint64_t)f->exposure_lines * f->line_ns;
		bin_gain = f->gain;
		bin_line_ns = f->line_ns;
		/* the format's kind of mode (B3): asked once a format, if the frames are not of it */
		bool video_bin = vid_bin && fmt->kind != REDWOOD_CAMERA_MODE_PHOTO;     /* (ws-cam-video: camera-vid-binned) */
		bool fits = video_bin ? small && f->height != 0 && (double)f->width / f->height < 1.5 : mode_fits(f, fmt->kind);

		if (s->mode_wanted || (!mode_asked && (!fits || (bin_able && small != bin_want)))) {
			struct redwood_camera_command c = { .command = REDWOOD_CAMERA_SENSOR, .a = s->camera->sensor,
				.b = bin_want || video_bin ? bin_mode : REDWOOD_CAMERA_MODE_ANY, .c = video_bin ? REDWOOD_CAMERA_MODE_PHOTO : fmt->kind };

			s->mode_wanted = false;
			mode_asked = true;
			if (video_bin) {
				say("the video format's moving picture from the binned mode %u (camera-vid-binned): asked of the kernel", bin_mode);
			} else if (bin_want) {
				say("the format's moving picture from the binned mode %u: asked of the kernel", bin_mode);
			} else {
				say("the format wants a %s mode: asked of the kernel", mode_name(c.c));
			}
			(void)write(device, &c, sizeof(c));
		}

		const uint8_t *raw = buffer + f->header_bytes;
		struct redwood_camera_command c;
		float window[4];
		bool af_locked, af_now, give_still = false, has_flash = s->camera->sensor != 2;
		int af_mode, flash = 0;
		int32_t manual_focus, manual_focus_cmd_id;

		/* redfin (B4-B7): the controls as the capture stack has set them, for this frame */
		pthread_mutex_lock(&s->ctl_lock);
		isp.ae_locked = s->ae_locked || (shot.state != SHOT_IDLE && shot.state != SHOT_PREFLASH);
		isp.ae_target = camera_ae_target;
		isp.ae_unshaded = camera_ae_unshaded;
		isp.awb2 = camera_awb2;
		isp.antiband_hz = camera_antiband;
		isp.ae_settle = camera_ae_settle;
		isp.ae_bias = s->ae_bias;
		memcpy(isp.ae_roi, s->ae_roi, sizeof(isp.ae_roi));
		isp.ae_max_gain = s->ae_max_gain;
		isp.ae_max_exposure_us = s->ae_max_exposure_us;
		isp.manual = s->ae_manual;
		isp.manual_us = s->manual_us;
		isp.manual_gain = s->manual_gain;
		isp.awb_locked = s->awb_locked;
		isp.awb_manual = s->awb_manual;
		memcpy(isp.wb_manual, s->wb_manual, sizeof(isp.wb_manual));
		memcpy(window, s->af_window, sizeof(window));
		af_locked = s->af_locked;
		af_mode = s->af_mode;
		manual_focus = s->manual_focus;
		manual_focus_cmd_id = s->manual_focus_cmd_id;
		af_now = s->af_now;
		s->af_now = false;
		pthread_mutex_unlock(&s->ctl_lock);
		if (f->focus != REDWOOD_CAMERA_NO_FOCUS && !s->has_focus) {
			s->has_focus = true;
			say("the %s's lens moves (the kernel says where it is: %u)", s->camera->name, f->focus);
		}

		struct isp_nv12 nv;
		bool hw = nv12 && isp_nv12_of(f, ife.ccm_set ? (const float (*)[3])ife.ccm_sent : NULL, &nv);

		if (hw && nv.shaded && ife.lsc_set) {
			nv.hw_lsc = (const float (*)[LSC_H][LSC_W])ife.lsc_sent;        /* (ws-cam-ife2) measured unshaded */
		}

		if (hw) {
			/* ws-cam-ife: the hardware's picture measured back to the sensor's levels */
			if (ife.nv12_frames++ == 0) {
				say("IFE pixel path: NV12 frames %ux%u (WB %.2f/%.2f/%.2f)", f->width, f->height, nv.wb[0], nv.wb[1], nv.wb[2]);
			}
			isp_measure_nv12(&isp, f, &nv, &st);
		} else {
			ife.raw_frames += ife.on;
			isp_measure(&isp, f, raw, &st);
		}
		isp_awb(&isp, &st);
		if (f->sensor != tuned_for) {
			tuned_for = f->sensor;
			load_tuning(&isp, f->sensor);
		}
		/*
		 * Slowly, a second or so: the colour temperature is guessed from the white balance, the tuning it
		 * picks changes what the white balance sees, and the colour matrix makes every swing of it plain.
		 */
		lux = lux < 0 ? lux_index(&isp, f) : lux * 0.9f + lux_index(&isp, f) * 0.1f;
		cct = cct < 0 ? colour_temperature(&isp) : cct * 0.97f + colour_temperature(&isp) * 0.03f;
		isp_tune(&isp, lux, cct);
		isp.zoom = s->zoom;
		isp.turned = s->camera->turned;
		fps_limits(s, f, &isp);
		bool ae_now = isp_ae(&isp, f, &st, &c);

		if (ife.on) {
			ife_send(device, &ife, &isp, &c, ae_now);       /* (ws-cam-ife: with the white balance and colour matrix) */
		} else if (ae_now) {
			(void)write(device, &c, sizeof(c));
		}
		if (af_now) {
			/* (whatever it was doing: at once, from the next frame; a tap sweeps, continuous focus climbs) */
			af.state = AF_STEADY;
			af.now = true;
			af.sweep = af_mode != AF_MODE_CONTINUOUS;
			af.hold = false;
			af.manual_at = -1;
			af.op = true;
		}
		af_frame(device, &af, f, raw, hw ? &nv : NULL, window, af_locked, af_mode, manual_focus);
		if (af.done) {
			af.done = false;
			if (camera_afdone) {
				stream_post_af_done(s, af.at);
			}
		}
		s->frames++;
		pt2 = mach_absolute_time();

		/*
		 * redfin (B6): a photograph. Not while focus is still searching (up to 20 frames). Without the flash, the next
		 * frame. With it (asked for, or FlashMode on, or auto in the dark): (2026-10-30) a pre-flash at the torch's current
		 * for ~350 ms while AE meters the lit frames, then the exposure for the photograph worked out from the ambient
		 * and the pre-flash levels (the flash's part times the main/pre current ratio; at most 1/60 s, the rest gain),
		 * the pre-flash off, and once the frames have that exposure the main flash for one frame (lit by the kernel
		 * from the start of the frame before it, so the whole of that frame's rolling exposure has the light); the
		 * frame that carries FLASH_LIT is the photograph. A kernel that never says so: the photograph without flash.
		 */
		pthread_mutex_lock(&s->lock);
		unsigned stills_wanted = s->graph_running ? s->stills_wanted : 0;
		int wish = s->still_flash;

		pthread_mutex_unlock(&s->lock);
		bool lit = (f->reserved[REDWOOD_CAMERA_R_FLAGS] & REDWOOD_CAMERA_FLASH_LIT) != 0;
		uint64_t now_ms = redwood_camera_ms();
		double frame_ms = f->frame_lines && f->line_ns ? f->frame_lines * (double)f->line_ns / 1e6 : 33.3;

		if (stills_wanted == 0) {
			if (shot.state != SHOT_IDLE) {
				struct redwood_camera_command off = { .command = REDWOOD_CAMERA_FLASH, .a = 0 };

				(void)write(device, &off, sizeof(off));
				say("flash: the photograph no longer wanted (state %d): flash off", shot.state);
			}
			shot.state = SHOT_IDLE;
			shot.waited = 0;
		} else if (shot.state == SHOT_IDLE) {
			flash = wish >= 0 ? wish : s->flash_mode;
			flash = flash == 2 ? lux > 335 : flash;         /* (auto: about 8x at 1/30 s and darker) */
			if (af_searching(&af) && af.state != AF_WATCH && shot.waited++ < 20) {
				/* (focus first) */
			} else if (bin != BIN_OFF && bin_able && (small || (isp.asked && bin_settle++ < 3)) &&
			    (bin_since == 0 || monotonic_ms() - bin_since < 2000)) {
				/* (ws-cam-binned) the full mode for the photograph first, and its exposure; the frames go on meanwhile */
				if (bin == BIN_PREVIEW) {
					struct redwood_camera_command m = { .command = REDWOOD_CAMERA_SENSOR, .a = s->camera->sensor,
						.b = REDWOOD_CAMERA_MODE_ANY, .c = REDWOOD_CAMERA_MODE_PHOTO };

					bin = BIN_FULL;
					bin_since = monotonic_ms();
					bin_settle = 0;
					(void)write(device, &m, sizeof(m));
					say("a photograph: the full mode asked for");
				}
			} else if (!flash || !has_flash) {
				give_still = true;
			} else {
				unsigned frames_lit = (unsigned)(PREFLASH_MS / frame_ms + 0.5);
				struct redwood_camera_command pre = { .command = REDWOOD_CAMERA_FLASH, .a = PREFLASH_MA, .c = 1 };

				frames_lit = frames_lit < 3 ? 3 : frames_lit > 8 ? 8 : frames_lit;      /* (the kernel's FLASH_FRAMES_MAX) */
				pre.b = frames_lit;
				shot.t0 = now_ms;
				shot.asked_at = f->sequence;
				shot.amb_lines = f->exposure_lines;
				shot.amb_gain = f->gain;
				shot.amb_frame_lines = f->frame_lines;
				shot.amb_dgain = isp.asked_digital;
				shot.amb_digital = isp.digital;
				shot.amb_sensor_digital = isp.sensor_digital;
				shot.amb_e = sensor_exposure(&isp, f);
				shot.amb_mean = isp_metered(&isp, &st, &shot.amb_bright);
				shot.state = SHOT_PREFLASH;
				shot.frames = shot.lit = 0;
				(void)write(device, &pre, sizeof(pre));
				say("flash: +0 ms frame %llu: pre-flash %u mA for %u frames (%.0f ms); AE before: %.2f ms x %.2fx x %.2fx, "
				    "metered %.1f (target %.1f), brightest %.0f, lux index %.0f", (unsigned long long)f->sequence, pre.a, pre.b,
				    pre.b * frame_ms, f->exposure_lines * (double)f->line_ns / 1e6, (double)f->gain / (f->gain_unity ? f->gain_unity : 256),
				    isp.digital, shot.amb_mean, isp.ae_target_level, shot.amb_bright, lux);
			}
		} else if (shot.state == SHOT_PREFLASH) {
			/* AE runs on the lit frames (isp_ae above); the last lit frame's levels are kept */
			shot.frames++;
			if (lit) {
				shot.lit++;
				shot.pre_e = sensor_exposure(&isp, f);
				shot.pre_mean = isp_metered(&isp, &st, &shot.pre_bright);
				say("flash: +%llu ms frame %llu lit (pre-flash %u): %.2f ms x %.2fx x %.2fx, metered %.1f, brightest %.0f%s",
				    (unsigned long long)(now_ms - shot.t0), (unsigned long long)f->sequence, shot.lit,
				    f->exposure_lines * (double)f->line_ns / 1e6, (double)f->gain / (f->gain_unity ? f->gain_unity : 256), isp.digital,
				    shot.pre_mean, shot.pre_bright, isp.ae_stable ? ", AE settled" : "");
			}
			if ((shot.lit >= 3 && isp.ae_stable) || (shot.lit > 0 && !lit) || shot.lit >= 8 || (now_ms - shot.t0 > 600) ||
			    (shot.lit == 0 && shot.frames >= 6)) {
				struct redwood_camera_command off = { .command = REDWOOD_CAMERA_FLASH, .a = 0 };
				double unity = f->gain_unity ? f->gain_unity : 256, analog_max = f->gain_max > f->gain_unity ? f->gain_max / unity : 1;
				double ratio = (double)MAINFLASH_MA / PREFLASH_MA, target = isp.ae_target_level > 0 ? isp.ae_target_level : 0.15 * 959;
				double amb_rate = shot.amb_e > 0 ? shot.amb_mean / shot.amb_e : 0, amb_brate = shot.amb_e > 0 ? shot.amb_bright / shot.amb_e : 0;
				double fl_rate = 0, fl_brate = 0, want, bright;
				uint32_t sixtieth = f->line_ns ? (uint32_t)(1e9 / 60 / f->line_ns) : f->exposure_lines;
				uint32_t most_lines = f->frame_lines > f->margin + 4 ? f->frame_lines - f->margin : f->exposure_lines;

				(void)write(device, &off, sizeof(off));
				if (shot.lit > 0 && shot.pre_e > 0) {
					fl_rate = shot.pre_mean / shot.pre_e - amb_rate;
					fl_brate = shot.pre_bright / shot.pre_e - amb_brate;
					fl_rate = fl_rate < 0 ? 0 : fl_rate;
					fl_brate = fl_brate < 0 ? 0 : fl_brate;
				}
				/* (lines x total gain for the target with the main flash; then no more than 90 % of white in the brightest 1 %) */
				want = amb_rate + ratio * fl_rate > 0 ? target / (amb_rate + ratio * fl_rate) : shot.amb_e * shot.amb_digital / 4;
				bright = want * (amb_brate + ratio * fl_brate);
				if (bright > 0.9 * 959) {
					want *= 0.9 * 959 / bright;
				}
				if (fl_rate == 0) {
					/* (the pre-flash did nothing that could be seen: as before 2026-10-30, a quarter of the ambient exposure) */
					want = shot.amb_e * shot.amb_digital / 4;
				}
				uint32_t lines = sixtieth < most_lines ? sixtieth : most_lines;
				double g, sensor_dg = 1;
				/*
				 * redfin (2026-11-18, /private/var/local/camera-flashae2): in a dim room the photograph with the flash came
				 * out 10x darker than without (metered 30.7 for a target of 767): it was given 1/60 s, the analog gain
				 * (8x) and at most 4x of the processor's, with the sensor's digital gain put back to 1x -- the ambient
				 * exposure had 66 ms x 8x x 10x of the sensor's digital gain, and the main flash (300 mA, a weak LED for
				 * a room) adds less than the room's own light. With it: up to 1/30 s (no longer than the ambient
				 * exposure; the kernel's 100 ms flash still lights a whole frame of that) when the analog gain is not
				 * enough at 1/60 s, then the sensor's digital gain as AE uses it, then the processor's.
				 */
				bool flashae2 = cam_flag_bool("kern.sweet_cam_flashae2", "/private/var/local/camera-flashae2", false, 8);
				uint32_t dg_unity = f->reserved[REDWOOD_CAMERA_R_DGAIN] & 0xffff, dg_top = f->reserved[REDWOOD_CAMERA_R_DGAIN] >> 16;
				double dg_max = dg_unity != 0 && dg_top > dg_unity ? (double)dg_top / dg_unity : 1;

				lines = lines < 4 ? 4 : lines;
				if (flashae2 && want > lines * analog_max) {
					uint32_t thirtieth = f->line_ns ? (uint32_t)(1e9 / 30 / f->line_ns) : lines;
					uint32_t longest = thirtieth < shot.amb_lines ? thirtieth : shot.amb_lines;

					longest = longest > lines ? longest : lines;
					lines = want / analog_max < longest ? (uint32_t)(want / analog_max) : longest;
					lines = lines < 4 ? 4 : lines;
				}
				if (want < lines) {
					lines = want < 4 ? 4 : (uint32_t)want;
				}
				g = want / lines;
				g = g < 1 ? 1 : g;
				double analog = g < analog_max ? g : analog_max, digital = g / analog;

				if (flashae2 && digital > 1 && dg_max > 1) {
					sensor_dg = digital < dg_max ? digital : dg_max;
					digital /= sensor_dg;
				}
				digital = digital > 4 ? 4 : digital < 1 ? 1 : digital;
				shot.lines = lines;
				shot.gain = (uint32_t)(analog * unity + 0.5);
				shot.digital = (float)digital;
				shot.dgain = flashae2 && dg_max > 1 ? (uint32_t)(sensor_dg * 256 + 0.5) : 0;
				if (flashae2) {
					say("flash: camera-flashae2: %.2f ms x %.2fx analog x %.2fx sensor x %.2fx ISP for %.0f line-gains (sensor digital "
					    "up to %.1fx)", lines * (double)f->line_ns / 1e6, analog, sensor_dg, digital, want, dg_max);
				}
				shot.state = SHOT_METERED;
				shot.frames = 0;
				say("flash: +%llu ms frame %llu: pre-flash done (%u lit frames): ambient %.3f/unit, flash %.3f/unit at %u mA (x%.1f "
				    "at %u mA); for target %.1f: %.0f line-gains = %.2f ms x %.2fx x %.2fx (pre-flash AE had %.2f ms x %.2fx)",
				    (unsigned long long)(now_ms - shot.t0), (unsigned long long)f->sequence, shot.lit, amb_rate, fl_rate, PREFLASH_MA,
				    ratio, MAINFLASH_MA, target, want, lines * (double)f->line_ns / 1e6, analog, digital,
				    f->exposure_lines * (double)f->line_ns / 1e6, (double)f->gain / unity);
				if (shot.lit == 0) {
					say("flash: no frame lit by the pre-flash (FLASH c=1 refused? the torch on?): the photograph's exposure guessed");
				}
			}
		}
		if (shot.state == SHOT_METERED) {
			/* (the photograph's exposure asked for, after the pre-flash's off: one FLASH command waits in the kernel at a time) */
			bool has_dgain = (f->reserved[REDWOOD_CAMERA_R_DGAIN] >> 16) != 0;
			struct redwood_camera_command e = { .command = REDWOOD_CAMERA_EXPOSURE, .a = shot.lines, .b = shot.gain, .c = 0,
				.d = has_dgain ? (shot.dgain ? shot.dgain : 256) : 0 };

			(void)write(device, &e, sizeof(e));
			isp.sensor_digital = has_dgain ? e.d / 256.0f : isp.sensor_digital;
			isp.asked = false;
			isp.digital = shot.digital;
			shot.state = SHOT_EXPOSING;
			shot.frames = 0;
		} else if (shot.state == SHOT_EXPOSING) {
			bool there = f->exposure_lines + 1 >= shot.lines && f->exposure_lines <= shot.lines + 1 && f->gain <= shot.gain + shot.gain / 50 &&
			    f->gain + f->gain / 50 + 1 >= shot.gain;

			isp.digital = shot.digital;
			if ((there && !lit) || ++shot.frames >= 6) {
				struct redwood_camera_command l = { .command = REDWOOD_CAMERA_FLASH, .a = MAINFLASH_MA, .b = 1, .c = 0 };
				/* (lit from the next start of frame to the end of the frame after it: that frame's every line's exposure) */
				double exposure_ms = f->exposure_lines * (double)f->line_ns / 1e6;

				/*
				 * (the kernel lights from frame k+1's start of frame to frame k+2's end, k+2 being the one marked: every line
				 * of k+2 exposes within that, its exposure being at most a frame. b = 2 only where a frame is so short that
				 * the exposure would start before k+1's start -- it cannot -- or the kernel's 100 ms would cut a long
				 * frame short: then the light ends early and the frame is not marked; said here)
				 */
				l.b = exposure_ms > frame_ms ? 2 : 1;
				/*
				 * (2026-11-18: one lit frame was missed -- the reader is given the newest frame and, a frame late with a
				 * whole-sensor frame's work, steps over it. Two lit frames where the kernel's 100 ms holds them, and the
				 * flash asked for again (once) when the frames read have gone past the lit ones)
				 */
				if (3 * frame_ms + 16 <= 100) {
					l.b = 2;
				}
				if (2 * frame_ms + 16 > 100) {
					say("flash: frames of %.1f ms: the kernel's 100 ms flash cannot light the whole of frame k+2", frame_ms);
				}
				(void)write(device, &l, sizeof(l));
				shot.state = SHOT_FIRING;
				shot.frames = 0;
				shot.fired_at = f->sequence;
				shot.fires = 1;
				shot.lit_frames = l.b;
				shot.seen[0] = '\0';
				say("flash: +%llu ms frame %llu: main flash %u mA for %u frame(s) (exposure %.2f ms in %.1f ms frames)%s",
				    (unsigned long long)(now_ms - shot.t0), (unsigned long long)f->sequence, l.a, l.b, exposure_ms, frame_ms,
				    there ? "" : " -- the exposure asked for not seen in 6 frames");
			}
		} else if (shot.state == SHOT_FIRING) {
			size_t n = strlen(shot.seen);

			isp.digital = shot.digital;
			if (n + 12 < sizeof(shot.seen)) {
				snprintf(shot.seen + n, sizeof(shot.seen) - n, "%s+%lld%s", n ? " " : "",
				    (long long)(f->sequence - shot.fired_at), lit ? "*" : "");
			}
			if (lit) {
				give_still = true;
				say("flash: +%llu ms frame %llu lit by the main flash (asked at frame %llu, fired at %llu, try %u; frames read %s): "
				    "the photograph; %.2f ms x %.2fx x %.2fx", (unsigned long long)(now_ms - shot.t0), (unsigned long long)f->sequence,
				    (unsigned long long)shot.asked_at, (unsigned long long)shot.fired_at, shot.fires, shot.seen,
				    f->exposure_lines * (double)f->line_ns / 1e6, (double)f->gain / (f->gain_unity ? f->gain_unity : 256), isp.digital);
			} else if (f->sequence > shot.fired_at + 3 + shot.lit_frames && shot.fires < 2) {
				/*
				 * (asked after frame fired_at, the kernel lights frames fired_at + 3 .. + 2 + b -- one later if it was a
				 * frame ahead of us: past that and none lit, the lit ones were stepped over; the same flash again)
				 */
				struct redwood_camera_command l = { .command = REDWOOD_CAMERA_FLASH, .a = MAINFLASH_MA, .b = shot.lit_frames, .c = 0 };

				say("flash: +%llu ms frame %llu: the frame(s) lit by the main flash not read (frames read %s): the flash again",
				    (unsigned long long)(now_ms - shot.t0), (unsigned long long)f->sequence, shot.seen);
				(void)write(device, &l, sizeof(l));
				shot.fires++;
				shot.frames = 0;
				shot.fired_at = f->sequence;
				shot.seen[0] = '\0';
			} else if (++shot.frames >= 8) {
				give_still = true;
				say("flash: +%llu ms frame %llu: no frame lit by the main flash (the kernel's FLASH; %u tries, frames read %s): the "
				    "photograph without it", (unsigned long long)(now_ms - shot.t0), (unsigned long long)f->sequence, shot.fires, shot.seen);
			}
		}

		struct md_extra extra = {
			.af_status = af_searching(&af) ? 2 : 0, .af_locked = af_locked || af.hold, .ae_locked = isp.ae_locked && shot.state == SHOT_IDLE,
			.awb_locked = isp.awb_locked || isp.awb_manual, .cct = cct, .flash = give_still && shot.state == SHOT_FIRING,
			.manual_focus_cmd_id = !af_searching(&af) ? manual_focus_cmd_id : 0,
		};
		CFDictionaryRef metadata = frame_metadata(&isp, f, &st, s->port, &extra);

		/*
		 * Only once the graph has started the stream. Its PixelBufferHandler blocks hand the buffer
		 * to multiStreamCameraSourceNode_sendBufferToBufferServicingThread, which reaches into the
		 * source node's innards: called before the graph is started (or after it has been torn down)
		 * it walks a pointer that is not there yet and mediaserverd dies of SIGSEGV. The frames
		 * before that are read and thrown away, which is also what settles the exposure.
		 */
		if (metadata != NULL) {
			pthread_mutex_lock(&s->metadata_lock);
			if (s->metadata != NULL) {
				CFRelease(s->metadata);
			}
			s->metadata = CFRetain(metadata);
			pthread_mutex_unlock(&s->metadata_lock);
		}
		/*
		 * The scalers' outputs are the moving picture and are given every frame. The still image output is the whole
		 * sensor (4032x3024) and is the photograph: a frame goes to it only when the graph has asked for one, which
		 * is not something to make thirty times a second. redfin (B8): the buffers are taken under the stream's lock,
		 * the pictures made without it (once, where both scalers' buffers are alike), and given under it again --
		 * the photograph on a queue of its own.
		 */
		struct { int output; CVPixelBufferRef pb; void *handler; } moving[OUTPUTS];
		struct still_job *job = NULL;
		int taken = 0;

		pthread_mutex_lock(&s->lock);
		for (int i = 0; s->graph_running && i < OUTPUTS; i++) {
			struct output *out = &s->out[i];
			bool still = strcmp(out->name, "StillImage") == 0;
			CVPixelBufferRef pb;

			if (out->handler == NULL || out->config == NULL || !(out->enabled || i == 0)) {
				continue;
			}
			if (still && (!give_still || s->stills_wanted == 0)) {
				continue;
			}
			if ((pb = output_buffer(out)) == NULL) {
				continue;
			}
			if (!still) {
				moving[taken].output = i;
				moving[taken].pb = pb;
				moving[taken].handler = (void *)_Block_copy(out->handler);
				taken++;
				continue;
			}
			s->stills_wanted--;
			give_still = false;
			if ((job = calloc(1, sizeof(*job))) == NULL || (job->frame = malloc(need)) == NULL) {
				free(job);
				job = NULL;
				CVPixelBufferRelease(pb);
				say("no memory for a photograph");
				continue;
			}
			memcpy(job->frame, buffer, need);
			{
				double bright, metered = isp_metered(&isp, &st, &bright);

				say("still: frame %llu (one frame, copied whole: %zu bytes) for the photograph asked for %s: %.2f ms x %.2fx analog "
				    "x %.2fx sensor x %.2fx ISP; AE metered %.1f (x ISP %.1f) target %.1f, brightest %.0f, %s; white balance R %.2f "
				    "B %.2f%s", (unsigned long long)f->sequence, need, shot.state == SHOT_FIRING ? "with the flash" : "without flash",
				    f->exposure_lines * (double)f->line_ns / 1e6, (double)f->gain / (f->gain_unity ? f->gain_unity : 256),
				    isp.sensor_digital, isp.digital, metered, metered * isp.digital, isp.ae_target_level, bright,
				    isp.ae_stable ? "settled" : "NOT settled", isp.wb[0], isp.wb[2], f->reserved[REDWOOD_CAMERA_R_FLAGS] &
				    REDWOOD_CAMERA_FLASH_LIT ? ", FLASH_LIT" : "");
			}
			job->o = (CMBaseObjectRef)CFRetain(o);
			job->output = i;
			job->pb = pb;
			job->handler = (void *)_Block_copy(out->handler);
			job->isp = isp;
			job->isp.tuning = NULL;         /* (the worker's, which it may change: the picture needs none of it) */
			job->metadata = metadata != NULL ? CFRetain(metadata) : NULL;
		}
		if (give_still && s->stills_wanted > 0) {
			/* (no still image output to give it to: not asked for again and again, the flash with it) */
			s->stills_wanted--;
			say("a photograph asked for, and no still image output to give it to");
		}
		pthread_mutex_unlock(&s->lock);
		if (job != NULL || give_still) {
			if (shot.state == SHOT_FIRING) {
				/* (the ambient exposure from before the pre-flash put back: AE goes on from there, not from the flash's) */
				struct redwood_camera_command e = { .command = REDWOOD_CAMERA_EXPOSURE, .a = shot.amb_lines, .b = shot.amb_gain,
					.c = shot.amb_frame_lines, .d = shot.amb_dgain };

				(void)write(device, &e, sizeof(e));
				isp.digital = shot.amb_digital;
				isp.sensor_digital = shot.amb_dgain ? shot.amb_sensor_digital : isp.sensor_digital;
				say("flash: +%llu ms: done; the ambient exposure put back", (unsigned long long)(now_ms - shot.t0));
			}
			shot.state = SHOT_IDLE;
			shot.waited = 0;
			isp.asked = false;      /* (AE goes on from what the frames say) */
			if (bin == BIN_FULL && stills_wanted <= 1) {
				/* (ws-cam-binned) the last photograph asked for: the binned mode again */
				struct redwood_camera_command m = { .command = REDWOOD_CAMERA_SENSOR, .a = s->camera->sensor, .b = bin_mode,
					.c = REDWOOD_CAMERA_MODE_PHOTO };

				say("a photograph from %ux%u, %llu ms after the full mode was asked for: the binned mode again", f->width,
				    f->height, (unsigned long long)(monotonic_ms() - bin_since));
				bin = BIN_PREVIEW;
				bin_since = 0;
				(void)write(device, &m, sizeof(m));
			}
		}
		if (job != NULL) {
			dispatch_async_f(still_queue(), job, still_made);
		}
		uint64_t preview_number = taken > 0 ? ++s->previews : s->previews;

		pt3 = mach_absolute_time();

		for (int k = 0; k < taken; k++) {
			struct output *out = &s->out[moving[k].output];
			bool made = k > 0 && moving[0].pb != NULL && copy_picture(moving[0].pb, moving[k].pb);

			if (!made && !render_into(out, moving[k].pb, &isp, f, raw, false)) {
				CVPixelBufferRelease(moving[k].pb);
				moving[k].pb = NULL;
				continue;
			}
			if (k == 0 && s->frames % 150 == 75) {
				/* (ws-cam-ife2) the picture's shading, for comparing the hardware's (camera-ife) and the processor's */
				double middle, corners, clipped, mean = 0;

				picture_shading(moving[k].pb, &middle, &corners);
				CVPixelBufferLockBaseAddress(moving[k].pb, kCVPixelBufferLock_ReadOnly);
				mean = picture_y(moving[k].pb, &clipped);
				CVPixelBufferUnlockBaseAddress(moving[k].pb, kCVPixelBufferLock_ReadOnly);
				say("picture %llu (%s%s): luma mean %.1f, middle %.1f, corners %.1f, corners/middle %.3f", (unsigned long long)f->sequence,
				    nv12 ? "the IFE's" : "the processor's", nv12 && hw && nv.shaded ? ", lens-shaded" : "", mean, middle, corners,
				    middle > 0 ? corners / middle : 0);
			}
			if (camera_stamp) {
				stamp_picture(moving[k].pb, (uint32_t)preview_number);
			}
			attach(moving[k].pb, metadata);
		}
		pt4 = mach_absolute_time();
		pthread_mutex_lock(&s->lock);
		for (int k = 0; k < taken; k++) {
			struct output *out = &s->out[moving[k].output];

			if (moving[k].pb != NULL && s->graph_running && out->handler == moving[k].handler) {
				give(out, moving[k].pb, f, false);
			} else if (moving[k].pb != NULL) {
				CVPixelBufferRelease(moving[k].pb);
			}
		}
		pthread_mutex_unlock(&s->lock);
		if (pace.on) {
			unsigned given_now = 0;

			for (int k = 0; k < taken; k++) {
				given_now += moving[k].pb != NULL;
			}
			pace_frame(&pace, f, frame_time(f), pt0, pt1, pt2, pt3, pt4, mach_absolute_time(), taken, given_now);
		}
		for (int k = 0; k < taken; k++) {
			_Block_release(moving[k].handler);
		}
		if (metadata != NULL) {
			CFRelease(metadata);
		}
		if (s->frames == 1 || s->frames % 300 == 0) {
			if (s->frames % 300 == 0) {
				camera_settings_check();
			}
			if (ife.on) {
				say("IFE pixel path: %llu NV12 frames, %llu RAW10 frames; WB sent %u/%u/%u", (unsigned long long)ife.nv12_frames,
				    (unsigned long long)ife.raw_frames, ife.wb_sent[0], ife.wb_sent[1], ife.wb_sent[2]);
			}
			say("frame %llu: exposure %.1f ms, gain %.1fx, sensor digital %.2fx, digital %.2fx, green %.0f above black (lens-shaded "
			    "%.0f); AE metered %.1f target %.1f%s; white balance R %.2f "
			    "B %.2f, lux index %.0f, about %.0f K; %.1f fps%s%s", f->sequence, f->exposure_lines * (double)f->line_ns / 1e6,
			    (double)f->gain / f->gain_unity, isp.sensor_digital, isp.digital, st.mean[1], st.shaded_mean, isp.ae_metered,
			    isp.ae_target_level, isp.ae_stable ? " (settled)" : "", isp.wb[0], isp.wb[2], lux, cct,
			    f->frame_lines && f->line_ns ? 1e9 / ((double)f->frame_lines * f->line_ns) : 0, isp.ae_locked ? ", AE locked" : "",
			    isp.manual ? ", custom exposure" : "");
		}
	}
	free(buffer);
	if (isp.tuning != NULL) {
		free(isp.tuning->file);
		free(isp.tuning);
	}
	return buffer == NULL ? "no memory" : why;
}

/*
 * The worker: the kernel's camera opened, its frames (frames()), and opened again after a fault or a run of
 * failed reads, a little later each time (redfin, B8: it used to give up after five failed reads, for good).
 */
static void *
worker(void *context)
{
	struct worker_start start = *(struct worker_start *)context;
	struct stream *s = stream_of(start.o);
	unsigned again = 0;

	free(context);
	pthread_setname_np("redwood-camera");
	pthread_mutex_lock(&device_owner);
	while (worker_wanted(s, start.generation)) {
		int device = open(REDWOOD_CAMERA_DEVICE, O_RDWR);
		const char *why;
		unsigned pause;

		if (device < 0) {
			why = strerror(errno);
		} else {
			why = frames(start.o, start.generation, device);
			close(device);
		}
		if (!worker_wanted(s, start.generation)) {
			break;
		}
		pause = again < 5 ? 250u << again : 5000;
		if (again++ < 10 || again % 20 == 0) {
			say("the frames stopped (%s): the kernel's camera opened again in %u ms (%u)", why, pause, again);
		}
		worker_pause(s, start.generation, pause);
	}
	pthread_mutex_unlock(&device_owner);
	say("the frames stopped (%llu)", (unsigned long long)s->frames);
	pthread_mutex_lock(&s->worker_lock);
	s->workers--;
	pthread_cond_broadcast(&s->worker_gone);
	pthread_mutex_unlock(&s->worker_lock);
	CFRelease(start.o);
	return NULL;
}

/*
 * Reading frames from the kernel and giving them to the graph are two things: the first begins when
 * the capture graph reserves the stream (`graph` false, from the device's RequestStreams: the sensor
 * takes a moment to settle and the exposure longer), the second only when the graph starts the
 * stream itself (`graph` true, the FigCaptureStream start method).
 */
static CMBaseObjectRef all_streams[CAMERAS];    /* the device's, back, front (and ultra-wide) */
static OSStatus stream_stop(CMBaseObjectRef o);

/* the stream's workers gone, or `ms' passed: whether they are */
static bool
workers_gone(struct stream *s, unsigned ms)
{
	struct timespec until;
	struct timeval now;
	bool gone;

	gettimeofday(&now, NULL);
	until.tv_sec = now.tv_sec + (time_t)(ms / 1000);
	until.tv_nsec = now.tv_usec * 1000L + (long)(ms % 1000) * 1000000L;
	if (until.tv_nsec >= 1000000000L) {
		until.tv_sec++;
		until.tv_nsec -= 1000000000L;
	}
	pthread_mutex_lock(&s->worker_lock);
	while (s->workers > 0 && pthread_cond_timedwait(&s->worker_gone, &s->worker_lock, &until) == 0) {
	}
	gone = s->workers == 0;
	pthread_mutex_unlock(&s->worker_lock);
	return gone;
}

static OSStatus
stream_begin(CMBaseObjectRef o, bool graph)
{
	struct stream *s = stream_of(o);
	struct worker_start *start;
	pthread_attr_t attributes;
	pthread_t thread;
	bool running;

	/* (redfin, cam-idle: asked_ms and running under the lock, as the worker's idle stop reads and sets them) */
	pthread_mutex_lock(&s->lock);
	s->asked_ms = monotonic_ms();
	if (graph) {
		s->graph_running = true;
	}
	running = s->running;
	pthread_mutex_unlock(&s->lock);
	if (graph) {
		say("stream: the graph starts the stream (format %d)", s->format_index);
	}
	if (running) {
		return 0;
	}
	/* one camera at a time: the kernel gives one sensor's frames (the other stream's worker stopped first) */
	for (int i = 0; i < CAMERAS; i++) {
		if (all_streams[i] != NULL && all_streams[i] != o && stream_of(all_streams[i])->running) {
			say("stream: the %s's frames stop for the %s's", stream_of(all_streams[i])->camera->name, s->camera->name);
			(void)stream_stop(all_streams[i]);
		}
	}
	if ((start = malloc(sizeof(*start))) == NULL) {
		return ERR_UNSUPPORTED;
	}
	s->frames = 0;
	s->mode_wanted = false;
	start->o = o;
	pthread_mutex_lock(&s->lock);
	start->generation = ++s->generation;
	s->running = true;
	pthread_mutex_unlock(&s->lock);
	pthread_mutex_lock(&s->worker_lock);
	s->workers++;
	pthread_mutex_unlock(&s->worker_lock);
	CFRetain(o);                    /* (the worker's, until it goes) */
	say("stream: frames begin (format %d, a %s mode)", s->format_index, mode_name(s->camera->formats[s->format_index & 1].kind));
	pthread_attr_init(&attributes);
	pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&thread, &attributes, worker, start) != 0) {
		pthread_attr_destroy(&attributes);
		s->running = false;
		pthread_mutex_lock(&s->worker_lock);
		s->workers--;
		pthread_mutex_unlock(&s->worker_lock);
		CFRelease(o);
		free(start);
		return ERR_UNSUPPORTED;
	}
	pthread_attr_destroy(&attributes);
	return 0;
}

static OSStatus
stream_start(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	/* (ws-cam-1030's start-of-session checks; the worker itself as redfin-int's cam-idle starts it) */
	pthread_mutex_lock(&s->lock);
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].said_layout = false;  /* (a session's first moving picture's layout said again) */
	}
	pthread_mutex_unlock(&s->lock);
	redwood_camera_log_check("stream start");
	camera_settings_check();
	stamp_check();
	return stream_begin(o, true);
}

static OSStatus
stream_stop(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	say("stream: stop (%llu frames, %llu pictures given)", (unsigned long long)s->frames,
	    (unsigned long long)s->out[0].delivered);
	pthread_mutex_lock(&s->lock);
	s->graph_running = false;
	s->stills_wanted = 0;           /* (redfin, B6: a photograph asked for and not given is not given to the next session) */
	for (int i = 0; i < OUTPUTS; i++) {
		let_go(&s->out[i]);
	}
	s->running = false;
	s->generation++;
	pthread_mutex_unlock(&s->lock);
	/* (redfin, B8: not for ever: the worker may be in the kernel's read while the sensor starts or stops; it goes when that returns) */
	if (!workers_gone(s, 1500)) {
		say("stream: its worker is still in the kernel: left to finish on its own");
	}
	return 0;
}

static void
add_absent(const void *key, const void *value, void *context)
{
	if (!CFDictionaryContainsKey(context, key)) {
		CFDictionarySetValue(context, key, value);
	}
}

/*
 * The frame's metadata into the sample buffer the graph made of our pixel buffer: the pixel buffer's
 * own dictionary (deliver()), the same object, else the last frame's; whatever the graph has put in a
 * dictionary of the sample buffer's already stays as it is.
 */
static OSStatus
stream_add_attachments(CMBaseObjectRef o, CMSampleBufferRef sbuf, CFDictionaryRef options)
{
	struct stream *s = stream_of(o);
	static bool said;
	CVImageBufferRef image = sbuf != NULL ? CMSampleBufferGetImageBuffer(sbuf) : NULL;
	CFTypeRef ours = image != NULL && md_attachment != NULL ? CVBufferGetAttachment(image, md_attachment, NULL) : NULL, theirs;
	CFMutableDictionaryRef m;

	if (!said) {
		said = true;
		say("stream: AddAttachmentsToSampleBuffer (options %s): the frames' metadata %s", options ? "given" : "none",
		    md_attachment != NULL ? "attached" : "NOT THERE");
	}
	if (md_attachment == NULL || sbuf == NULL) {
		return 0;
	}
	if (ours != NULL && CFGetTypeID(ours) == CFDictionaryGetTypeID()) {
		CFRetain(ours);
	} else {
		pthread_mutex_lock(&s->metadata_lock);
		ours = s->metadata != NULL ? CFDictionaryCreateMutableCopy(NULL, 0, s->metadata) : NULL;
		pthread_mutex_unlock(&s->metadata_lock);
	}
	if (ours == NULL) {
		return 0;
	}
	theirs = CMGetAttachment(sbuf, md_attachment, NULL);
	if (theirs == ours) {
		CFRelease(ours);
		return 0;
	}
	if (theirs != NULL && CFGetTypeID(theirs) == CFDictionaryGetTypeID()) {
		m = CFDictionaryCreateMutableCopy(NULL, 0, theirs);
		CFDictionaryApplyFunction(ours, add_absent, m);
	} else {
		m = (CFMutableDictionaryRef)CFRetain(ours);
	}
	CMSetAttachment(sbuf, md_attachment, m, kCMAttachmentMode_ShouldPropagate);
	CFRelease(m);
	CFRelease(ours);
	return 0;
}

static OSStatus
stream_invalidate(CMBaseObjectRef o)
{
	(void)stream_stop(o);
	return 0;
}

static void
stream_finalize(CMBaseObjectRef o)
{
	struct stream *s = stream_of(o);

	(void)stream_stop(o);
	for (int i = 0; i < OUTPUTS; i++) {
		if (s->out[i].config) {
			CFRelease(s->out[i].config);
		}
		if (s->out[i].handler) {
			_Block_release(s->out[i].handler);
		}
	}
	if (s->formats) {
		CFRelease(s->formats);
	}
	if (s->supported) {
		CFRelease(s->supported);
	}
	if (s->colour_info) {
		CFRelease(s->colour_info);
	}
	if (s->metadata) {
		CFRelease(s->metadata);
	}
	if (s->torch >= 0) {
		close(s->torch);
	}
}

static CFStringRef
stream_description(CMBaseObjectRef o)
{
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("<RedwoodCaptureStream: the %s>"), stream_of(o)->camera->name);
}

static const struct base_class stream_base = {
	1, sizeof(struct stream), NULL, stream_invalidate, stream_finalize, stream_description, stream_copy_property, stream_set_property,
	NULL, NULL, NULL
};
static const struct stream_class stream_derived = { 2, stream_start, stream_stop, stream_add_attachments };
static const struct vtable stream_vtable = { NULL, &stream_base, &stream_derived };

static CMBaseObjectRef
stream_create(CFAllocatorRef allocator, const struct camera *camera, CFStringRef port)
{
	CMBaseObjectRef o = NULL;
	struct stream *s;

	if (derived_create(allocator, &stream_vtable, stream_class_id(), &o) != 0 || o == NULL) {
		say("the stream cannot be made");
		return NULL;
	}
	s = stream_of(o);
	memset(s, 0, sizeof(*s));
	s->self = o;
	pthread_mutex_init(&s->lock, NULL);
	pthread_mutex_init(&s->metadata_lock, NULL);
	pthread_mutex_init(&s->worker_lock, NULL);
	pthread_mutex_init(&s->ctl_lock, NULL);
	s->af_mode = AF_MODE_CONTINUOUS;
	s->manual_focus = -1;
	s->still_flash = -1;
	pthread_cond_init(&s->worker_gone, NULL);
	s->torch = -1;
	s->min_fps = 2;
	s->zoom = 1;
	s->af_window[0] = s->af_window[1] = 0.3f;
	s->af_window[2] = s->af_window[3] = 0.7f;
	s->max_fps = 30;
	s->camera = camera;
	s->port = port;
	for (int i = 0; i < OUTPUTS; i++) {
		s->out[i].name = output_names[i];
	}

	CFDictionaryRef f[2] = { format(camera->formats[0].width, camera->formats[0].height, camera->formats[0].fps, false, camera->fov,
		camera->pixel_size), format(camera->formats[1].width, camera->formats[1].height, camera->formats[1].fps, false, camera->fov,
		camera->pixel_size) };

	s->formats = CFArrayCreate(NULL, (const void **)f, 2, &kCFTypeArrayCallBacks);
	/*
	 * (redfin: /private/var/local/camera-plain-props: the properties r18f listed and no more -- the guessed names of
	 * custom exposure and white balance left out, for telling whether they change what the capture stack does)
	 */
	size_t listed = sizeof(stream_props) / sizeof(stream_props[0]);

	if (access("/private/var/local/camera-plain-props", F_OK) == 0) {
		for (size_t i = 0; i < listed; i++) {
			if (strcmp(stream_props[i].name, "AEWindowParams") == 0) {
				listed = i;
				say("stream: the properties r18f listed only (camera-plain-props)");
				break;
			}
		}
	}
	s->supported = supported(stream_props, listed);
	CFRelease(f[0]);
	CFRelease(f[1]);
	return o;
}

/* ---- the device ------------------------------------------------------------------------------------- */

struct device {
	CFArrayRef      streams;
	CFDictionaryRef supported;
};

static OSStatus
device_copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef allocator, void *out)
{
	struct device *d = derived_storage(o);
	CFTypeRef value = NULL;

	(void)allocator;
	if (key_is(key, "StreamArray")) {
		value = CFRetain(d->streams);
	} else if (key_is(key, "Clock")) {
		value = CFRetain(CMClockGetHostTimeClock());
	} else if (key_is(key, "SupportedPropertiesDictionary")) {
		value = CFRetain(d->supported);
	} else if (key_is(key, "SupportedSynchronizedStreamsGroups")) {
		value = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	} else {
		say_once("device: no answer for", key, NULL);
		return ERR_NOT_AVAILABLE;
	}
	*(CFTypeRef *)out = value;
	return 0;
}

static OSStatus
device_set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	(void)o;
	say_once("device: set (not used)", key, value);
	return 0;
}

static unsigned requests, relinquishes;

static OSStatus
device_request_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	if (requests++ < 3) {
		say("device: streams asked for (%ld)%s", streams ? (long)CFArrayGetCount(streams) : 0L, options ? ", with options" : "");
		if (options != NULL) {
			say_once("device: the request's options", CFSTR("RequestStreams"), options);
		}
	}
	/*
	 * Requesting a stream is this device's cue to begin producing: mediaserverd's capture graph
	 * configures the stream (it installs the PrimaryScaler PixelBufferHandler) and then reserves the
	 * streams through here, but it never calls the FigCaptureStream start method, so start the stream's
	 * frame worker from the reservation. stream_start is idempotent (it no-ops when already running),
	 * and relinquish does not stop the worker, so the reservation thrash does not tear it down.
	 * redfin (cam-idle): a worker nobody takes frames from stops itself after IDLE_MS (stream_idle()).
	 */
	if (streams != NULL) {
		CFIndex n = CFArrayGetCount(streams);

		for (CFIndex i = 0; i < n; i++) {
			CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(streams, i);

			if (st != NULL) {
				(void)stream_begin(st, false);
			}
		}
	}
	return 0;
}

static OSStatus
device_relinquish_streams(CMBaseObjectRef o, CFArrayRef streams, CFDictionaryRef options)
{
	(void)o;
	(void)options;
	if (relinquishes++ < 3) {
		say("device: streams given back (%ld)", streams ? (long)CFArrayGetCount(streams) : 0L);
	} else if (relinquishes % 1000 == 0) {
		say("device: streams given back %u times", relinquishes);
	}
	return 0;
}

/*
 * redfin (cam-idle): the device going (invalidated, or its last reference gone) stops its streams' frames: the
 * workers hold a reference to their stream each, so the stream's own finalize never comes while one runs.
 * /var/local/redwood-cam-keepalive: as before (nothing stopped).
 */
static void
device_stop_streams(struct device *d, const char *why)
{
	if (d->streams == NULL || camera_keepalive()) {
		return;
	}
	for (CFIndex i = 0, n = CFArrayGetCount(d->streams); i < n; i++) {
		CMBaseObjectRef st = (CMBaseObjectRef)CFArrayGetValueAtIndex(d->streams, i);

		if (st != NULL && stream_of(st)->running) {
			say("device: %s: the %s's frames stop", why, stream_of(st)->camera->name);
			(void)stream_stop(st);
		}
	}
}

static OSStatus
device_invalidate(CMBaseObjectRef o)
{
	device_stop_streams(derived_storage(o), "invalidated");
	return 0;
}

static void
device_finalize(CMBaseObjectRef o)
{
	struct device *d = derived_storage(o);

	device_stop_streams(d, "finalized");
	if (d->streams) {
		CFRelease(d->streams);
	}
	if (d->supported) {
		CFRelease(d->supported);
	}
}

static CFStringRef
device_description(CMBaseObjectRef o)
{
	(void)o;
	return CFRetain(CFSTR("<RedwoodCaptureDevice: the Pixel 5's cameras>"));
}

static const struct base_class device_base = {
	1, sizeof(struct device), NULL, device_invalidate, device_finalize, device_description, device_copy_property, device_set_property,
	NULL, NULL, NULL
};
static const struct device_class device_derived = { 3, NULL, device_request_streams, device_relinquish_streams, NULL };
static const struct vtable device_vtable = { NULL, &device_base, &device_derived };

/* The vendor's device create function (as H10ISPCaptureDeviceCreate is called). */
OSStatus redwood_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out);

OSStatus
redwood_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, CMBaseObjectRef *out)
{
	static bool found, usable;
	CMBaseObjectRef device = NULL, stream[CAMERAS];
	CFStringRef ports[CAMERAS];
	struct device *d;
	int n = 0;

	(void)options;
	if (!found) {
		found = true;
		usable = find_functions();
	}
	if (!usable || out == NULL) {
		return ERR_UNSUPPORTED;
	}
	ports[0] = port_back;
	ports[1] = port_front;
	/* redfin (B3): the ultra-wide camera, where asked for and CMCapture has its port */
	ports[2] = access("/private/var/local/camera-ultrawide", F_OK) == 0 ? port_ultra_wide : NULL;
	if (access("/private/var/local/camera-ultrawide", F_OK) == 0 && port_ultra_wide == NULL) {
		say("no ultra-wide camera: kFigCapturePortType_BackFacingSuperWideCamera is not there");
	}
	for (int i = 0; i < CAMERAS; i++) {
		if (ports[i] == NULL) {
			continue;
		}
		if ((stream[n] = stream_create(allocator, i == 0 ? back_camera() : &cameras[i], ports[i])) == NULL) {
			while (n > 0) {
				CFRelease(stream[--n]);
			}
			return ERR_UNSUPPORTED;
		}
		n++;
	}
	if (derived_create(allocator, &device_vtable, device_class_id(), &device) != 0 || device == NULL) {
		while (n > 0) {
			CFRelease(stream[--n]);
		}
		say("the device cannot be made");
		return ERR_UNSUPPORTED;
	}
	d = derived_storage(device);
	memset(d, 0, sizeof(*d));
	d->streams = CFArrayCreate(NULL, (const void **)stream, n, &kCFTypeArrayCallBacks);
	for (int i = 0; i < CAMERAS; i++) {
		all_streams[i] = i < n ? stream[i] : NULL;      /* (kept by the device's array) */
	}
	d->supported = supported(device_props, sizeof(device_props) / sizeof(device_props[0]));
	for (int i = 0; i < n; i++) {
		CFRelease(stream[i]);
	}
	*out = device;
	say("the device made: %d streams, the back camera, the front one%s", n, n > 2 ? " and the ultra-wide one" : "");
	return 0;
}
