#import "HMPluginInternal.h"

__thread int hmt_depth;
__thread double hmt_tl_blocked;   /* ms this thread waited (waitUntil*) not yet given to a record */

int hm_print_fd = -1;    /* where hm_print writes: stderr, the console, or (metal_m2v=1) a copy of stderr kept aside */

/* To stderr, as one write: a launchd job's stderr is the console (userland/mkjobs.py sets StandardErrorPath) and its
 * stdout is nowhere, so the window server's lines -- the client this plug-in is for -- reached no log while they went
 * to stdout; one write keeps two threads' lines from interleaving. Flushed every time for the same reason as before:
 * the processes that reach a refusal are the ones that then abort, and a line not written dies with them. */
void
hm_print(const char *fmt, ...)
{
	static char who[96];
	char line[1024];
	va_list ap;
	int n;

	if (who[0] == '\0') {
		snprintf(who, sizeof(who), "HakiosMetal[%s %d]", getprogname(), getpid());
	}
	{   /* (redfin hmv8) HM_LOG_TIME */
		static int stamp = -1;
		if (stamp < 0) { const char *e = getenv("HM_LOG_TIME"); stamp = e == NULL || e[0] != '0'; }
		if (stamp) {
			struct timeval tv;
			struct tm tmv;
			gettimeofday(&tv, NULL);
			localtime_r(&tv.tv_sec, &tmv);
			n = snprintf(line, sizeof(line), "%.*s %02d:%02d:%02d.%03d]: ", (int)strlen(who) - 1, who, tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
				     (int)(tv.tv_usec / 1000));
		} else {
			n = snprintf(line, sizeof(line), "%s: ", who);
		}
	}
	va_start(ap, fmt);
	if (vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap) >= (int)(sizeof(line) - (size_t)n)) {
		line[sizeof(line) - 2] = '\n';   /* (cut: the line still ends where a line ends) */
	}
	va_end(ap);
	/* An application's stderr is /dev/null (a launchd job's is the log); there the line goes to the console instead, as
	 * libhakios.sb.dylib's does in the programs it is given to, so that what this plug-in says inside Maps is read too */
	{
		int fd = hm_print_fd;

		if (fd < 0) {
			struct stat err, null;

			fd = 2;
			if (fstat(2, &err) == 0 && stat("/dev/null", &null) == 0 && S_ISCHR(err.st_mode) && err.st_rdev == null.st_rdev) {
				int console = open("/dev/console", O_WRONLY | O_NOCTTY);

				if (console >= 0) fd = console;
			}
		}
		hm_print_fd = fd;
		(void)!write(fd, line, strlen(line));
		{   /* (redfin H3) a copy into $HAKIOS_METAL_LOG; (redfin hm-int2) past 16 MB it becomes NAME.1, a new one starts */
			static int log_fd = -2;
			static long long log_bytes;
			static char *log_path;
			static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
			pthread_mutex_lock(&log_lock);
			if (log_fd == -2) {
				const char *p = getenv("HAKIOS_METAL_LOG");
				struct stat ls;
				log_path = p ? strdup(p) : NULL;
				log_fd = log_path ? open(log_path, O_WRONLY | O_APPEND | O_CREAT, 0666) : -1;
				log_bytes = log_fd >= 0 && fstat(log_fd, &ls) == 0 ? (long long)ls.st_size : 0;
			}
			if (log_fd >= 0 && log_bytes > 16LL * 1024 * 1024) {
				char old[1100];
				snprintf(old, sizeof(old), "%s.1", log_path);
				rename(log_path, old);
				close(log_fd);
				log_fd = open(log_path, O_WRONLY | O_APPEND | O_CREAT, 0666);
				log_bytes = 0;
			}
			if (log_fd >= 0) { (void)!write(log_fd, line, strlen(line)); log_bytes += (long long)strlen(line); }
			pthread_mutex_unlock(&log_lock);
		}
	}
}

/* a sentence that is true every time and says nothing new after the first */

/*
 * Who sent the selector. backtrace(3) gives the frames; the ones inside this image, libobjc and CoreFoundation (the
 * forwarding machinery itself) are skipped, and the first frame beyond them is named by image and address, the
 * address also unslid (the shared cache's load address taken off), because every measurement of Metal on this port
 * is written in the cache's own addresses.
 */
static void
hm_caller(char *out, size_t size)
{
	void *frames[16];
	int n = backtrace(frames, (int)(sizeof(frames) / sizeof(frames[0])));

	for (int i = 1; i < n; i++) {
		Dl_info info;
		const char *image;
		intptr_t slide = 0;

		if (dladdr(frames[i], &info) == 0 || info.dli_fname == NULL) {
			continue;
		}
		image = strrchr(info.dli_fname, '/');
		image = image != NULL ? image + 1 : info.dli_fname;
		if (strcmp(image, "HakiosMetal") == 0 || strcmp(image, "libobjc.A.dylib") == 0 ||
		    strcmp(image, "CoreFoundation") == 0 || strcmp(image, "Foundation") == 0) {
			continue;
		}
		for (uint32_t k = 0; k < _dyld_image_count(); k++) {
			if ((const void *)_dyld_get_image_header(k) == info.dli_fbase) {
				slide = _dyld_get_image_vmaddr_slide(k);
				break;
			}
		}
		snprintf(out, size, "%s%s%s at %#lx (unslid %#lx)", image, info.dli_sname != NULL ? " " : "",
			 info.dli_sname != NULL ? info.dli_sname : "", (unsigned long)(uintptr_t)frames[i],
			 (unsigned long)((uintptr_t)frames[i] - (uintptr_t)slide));
		return;
	}
	snprintf(out, size, "(no frame outside the runtime among %d)", n);
}

/*
 * One refusal line per (class, selector), then again on powers of two of that pair's count. Per pair and not per call
 * site, because one -forwardInvocation: is the call site of every refused selector of a class; and not on every call,
 * because the window server asked the earlier plug-in for one thing 862 times in a boot and the repetitions pushed
 * the rest of the log out of the loader's window.
 */
void
hm_refusal(id self, SEL sel, const char *how)
{
	static struct {
		Class cls;
		SEL sel;
		unsigned long times;
	} seen[64];
	static unsigned nseen;
	static unsigned long beyond;
	Class cls = object_getClass(self);
	unsigned long *times = NULL;
	char caller[256];

	for (unsigned i = 0; i < nseen; i++) {
		if (seen[i].cls == cls && seen[i].sel == sel) {
			times = &seen[i].times;
			break;
		}
	}
	if (times == NULL && nseen < sizeof(seen) / sizeof(seen[0])) {
		seen[nseen].cls = cls;
		seen[nseen].sel = sel;
		times = &seen[nseen].times;
		nseen++;
	}
	if (times == NULL) {
		times = &beyond;
	}
	if ((++*times & (*times - 1)) != 0) {
		return;
	}
	hm_caller(caller, sizeof(caller));
	hm_print("refused: -[%s %s] %s; asked by %s\n", class_getName(cls), sel_getName(sel), how, caller);
	if (*times > 1) {
		hm_print("  ... and that is the %lu'th time%s\n", *times,
			 times == &beyond ? ", counting every pair past the 64 this keeps apart" : "");
	}
}

/* --- the catch-all for selectors nobody here answers -------------------------------------------------------- */

/* the type encoding a protocol (or one it adopts) declares for SEL, or NULL */
static const char *
hm_protocol_types(Protocol *protocol, SEL sel, unsigned depth)
{
	struct objc_method_description d = protocol_getMethodDescription(protocol, sel, YES, YES);
	const char *types = d.types;
	unsigned n = 0;
	Protocol *__unsafe_unretained *adopted;

	if (types == NULL) {
		d = protocol_getMethodDescription(protocol, sel, NO, YES);
		types = d.types;
	}
	if (types != NULL || depth > 8) {
		return types;
	}
	adopted = protocol_copyProtocolList(protocol, &n);
	for (unsigned i = 0; i < n && types == NULL; i++) {
		types = hm_protocol_types(adopted[i], sel, depth + 1);
	}
	free(adopted);
	return types;
}

/*
 * The signature of a selector this class does not implement but one of its protocols declares. That is what makes a
 * refusal SAFE to return from: a method returning a struct is handed a hidden pointer to the caller's buffer, one
 * returning a float is read out of d0, and only the declared encoding says which -- a guessed signature would leave
 * the caller reading what happened to be there. <MTLDeviceSPI>'s 337 encodings are in Metal.framework's metadata, so
 * they are found here; a selector of a protocol that is not in this process at all (the AGX bundle's SPIs) has no
 * signature and goes to -doesNotRecognizeSelector: instead, which raises.
 */
NSMethodSignature *
hm_protocol_signature(Class cls, SEL sel)
{
	for (Class c = cls; c != Nil; c = class_getSuperclass(c)) {
		unsigned n = 0;
		Protocol *__unsafe_unretained *protocols = class_copyProtocolList(c, &n);
		const char *types = NULL;

		for (unsigned i = 0; i < n && types == NULL; i++) {
			types = hm_protocol_types(protocols[i], sel, 0);
		}
		free(protocols);
		if (types != NULL) {
			return [NSMethodSignature signatureWithObjCTypes:types];
		}
	}
	return nil;
}

/* the refusal itself: the line, then zeros of the declared return width, which is what Metal's own nil-stubs return */
void
hm_forward(id self, NSInvocation *invocation)
{
	NSMethodSignature *signature = [invocation methodSignature];
	NSUInteger length = [signature methodReturnLength];

	hm_refusal(self, [invocation selector], "is not implemented in this plug-in; it returns zeros");
	if (length > 0) {
		void *zero = calloc(1, length);

		if (zero != NULL) {
			[invocation setReturnValue:zero];
			free(zero);
		}
	}
}

/* The three methods every class of this file carries. -methodSignatureForSelector: asks super first so that a method
 * that exists is never forwarded; -doesNotRecognizeSelector: prints before super raises, so that the exception's
 * sentence -- which names the RECEIVER and reads exactly like a missing method -- has a line beside it that names the
 * sender. */

/* a protocol declared on a class at runtime: the compiler put the protocol object into this image by the @protocol()
 * reference, so it exists in the process whether or not Metal's own metadata declares it (the public MTLCommandQueue,
 * for one, is declared only in the AGX bundle on this phone, which never loads here) */
void
hm_adopt(Class cls, Protocol *protocol, const char *name)
{
	if (protocol == NULL) {
		hm_print("protocol %s is not in this process; %s cannot declare it\n", name, class_getName(cls));
		return;
	}
	if (!class_conformsToProtocol(cls, protocol) && !class_addProtocol(cls, protocol)) {
		hm_print("class_addProtocol(%s, %s) refused\n", class_getName(cls), name);
	}
}

/* an ivar of Apple's, by name, in the Metal this process runs: never an offset written down */
Ivar
hm_ivar(const char *className, const char *ivarName)
{
	Class cls = objc_getClass(className);

	return cls != Nil ? class_getInstanceVariable(cls, ivarName) : NULL;
}

/* host time as Metal's CFTimeInterval reports it (seconds of mach_absolute_time) */
double
hm_now(void)
{
	static mach_timebase_info_data_t timebase;

	if (timebase.denom == 0) {
		mach_timebase_info(&timebase);
	}
	return (double)mach_absolute_time() * timebase.numer / timebase.denom / 1e9;
}

/* (ws-hm-perf) HM_PERF: hakios_metal_perf's bits, read once */
static unsigned
hm_perf_bits(void)
{
	static int bits = -1;

	if (bits < 0) bits = (int)hakios_metal_perf();
	return (unsigned)bits;
}

void
hm_perf_begin(hakios_metal_cb *cb, unsigned kind)
{
	if ((hm_perf_bits() & 11u) != 0 && cb != NULL) hakios_metal_cb_perf_begin(cb, kind);
}

void
hm_perf_end(hakios_metal_cb *cb, id encoder)
{
	if ((hm_perf_bits() & 11u) == 0 || cb == NULL) return;
	NSString *label = [encoder label];
	hakios_metal_cb_perf_end(cb, label != nil ? [label UTF8String] : NULL);
}

/* HM_PERF=1: the GPU's own start and end of a completed buffer, as hm_now's seconds; 0 when there are none */
int
hm_perf_gpu_times(hakios_metal_cb *cb, double committedAt, double *start, double *end)
{
	static mach_timebase_info_data_t tb;
	int64_t a = 0, b = 0, cns = 0, kin = 0, kout = 0;

	if ((hm_perf_bits() & 1u) == 0 || cb == NULL) return 0;
	if (hakios_metal_cb_gpu_times(cb, &a, &b) != 0 || b < a) return 0;
	(void)hakios_metal_cb_submit_times(cb, &cns, &kin, &kout);
	if (cns <= 0) {
		*start = committedAt + (double)a / 1e9;
		*end = committedAt + (double)b / 1e9;
		return 1;
	}
	if (tb.denom == 0) mach_timebase_info(&tb);
	/* the core's clock is mach_continuous_time: less the time asleep, mach_absolute_time's */
	const uint64_t c = mach_continuous_time(), m = mach_absolute_time();
	const double asleep = c > m ? (double)(c - m) * tb.numer / tb.denom : 0.0;
	*start = ((double)(cns + a) - asleep) / 1e9;
	*end = ((double)(cns + b) - asleep) / 1e9;
	return 1;
}

/* --- the private base classes, by name only ---------------------------------------------------------------- */

/* The designated initialisers are the ones Apple's own driver sends to super (IOGPUMetalCommandQueue,
 * IOGPUMetalCommandEncoder, AGXA11FamilyComputePipeline), read out of the cache by the earlier work; nothing of any
 * layout is declared. */

void
hm_notice(const char *text)
{
	hm_print("%s\n", text);
}

/* (redfin hmv2) HM_PROF in the environment: 1 the metal_fps report (every 2 s; boot-arg metal_fps does the same), 2 that
 * and every 5 s where the GPU's time goes: passes a frame, draws a pass, each kind of pass's GPU time from its
 * CP_ALWAYS_ON_COUNTER stamps, sysmem or GMEM (tiles), the target's format and layout, and the bytes cleared, loaded
 * into GMEM and stored from it. (hmv3) and colour attachment 0's load/store actions, by class and over all draw passes.
 * (hmv3) A frame is a presentDrawable where the process presents so; the window server never does (it draws into the
 * display's IOSurfaces), so there a frame is a command buffer with a render pass into an IOSurface as large as the
 * largest drawn so far (hm_frame_target): hmv2's "frames" stayed 0 and its "a frame" figures were per 5 s window */
int hm_presents_seen;   /* (redfin hmv3) a presentDrawable completed in this process */
int
hm_prof_level(void)
{
	static int level = -1;

	if (level < 0) {
		const char *e = getenv("HM_PROF");
		level = e != NULL ? atoi(e) : 0;
	}
	return level;
}

/* (redfin hm-int8) HM_PROF>=2 pace line (defined before hm_completed) */
#define HM_PROF_CLASSES 24
struct hm_prof_class {
	unsigned kind, format, width, height, tiling, gmem, count, draws, tiles;
	unsigned load, store;   /* (redfin hmv3) colour attachment 0's MTLLoadAction / MTLStoreAction, 255 none */
	double us;
	unsigned long long cleared, loaded, stored;
};
static struct {
	pthread_mutex_t lock;
	double since;
	unsigned presents, buffers, passes, draws, gmemPasses, tiles, other;
	unsigned loads[4];   /* (redfin hmv3) draw passes by colour attachment 0's load action: DontCare, Load, Clear, none */
	double gpuUs, passUs;
	unsigned long long cleared, loaded, stored;
	unsigned hist[6];   /* draw passes by their draws: 0, 1, 2-4, 5-15, 16-55, 56 and more */
	unsigned long long sync[28];   /* (ws-hm-perf2) hakios_metal_cb_sync_counts summed over the buffers ((ws-hm-int6) 28: the UBWC classes) */
	unsigned synced;
	struct hm_prof_class cls[HM_PROF_CLASSES];
} hm_prof = { PTHREAD_MUTEX_INITIALIZER };

static int
hm_prof_cmp(const void *a, const void *b)
{
	const double x = ((const struct hm_prof_class *)a)->us, y = ((const struct hm_prof_class *)b)->us;
	return x < y ? 1 : x > y ? -1 : 0;
}

/* (ws-hm-sbar) HM_PROF=3: HM_PROF=2 and every draw of a sysmem pass timed alone (a wait for idle before and after it, so
 * the frame rate drops: for finding WHICH draws cost, not how fast things are), every 5 s by the target's size and the
 * program's name (the core adds " FETCH" for a framebuffer-fetching draw), with where the draws lie; and how many draws
 * of the display-sized passes lie in the status bar's rows (0-169 of 2436: the bar is 132) */
#define HM_PROF_DRAWS 96
static struct {
	unsigned n, fetchN, sbN, sbFetchN;
	double us, fetchUs, sbUs;
	struct { unsigned w, h, count, sb; double us, aw, ah, ay; char name[160]; } d[HM_PROF_DRAWS];
	unsigned other;
} hm_prof_draws;

static void
hm_prof_draw_add(unsigned w, unsigned h, const char *name, double us, const unsigned area[4])
{
	const BOOL fetch = strstr(name, " FETCH") != NULL;
	const BOOL screen = w >= 1000 && h >= 2000;
	const BOOL sb = screen && area[3] < 170;
	int k;

	hm_prof_draws.n++, hm_prof_draws.us += us;
	if (fetch) hm_prof_draws.fetchN++, hm_prof_draws.fetchUs += us;
	if (sb) hm_prof_draws.sbN++, hm_prof_draws.sbUs += us, hm_prof_draws.sbFetchN += fetch ? 1 : 0;
	for (k = 0; k < HM_PROF_DRAWS; k++) {
		if (hm_prof_draws.d[k].count == 0 || (hm_prof_draws.d[k].w == w && hm_prof_draws.d[k].h == h &&
		    strncmp(hm_prof_draws.d[k].name, name, sizeof(hm_prof_draws.d[k].name) - 1) == 0)) {
			break;
		}
	}
	if (k == HM_PROF_DRAWS) {
		hm_prof_draws.other++;
		return;
	}
	if (hm_prof_draws.d[k].count == 0) {
		hm_prof_draws.d[k].w = w, hm_prof_draws.d[k].h = h;
		strlcpy(hm_prof_draws.d[k].name, name, sizeof(hm_prof_draws.d[k].name));
	}
	hm_prof_draws.d[k].count++;
	hm_prof_draws.d[k].sb += sb ? 1 : 0;
	hm_prof_draws.d[k].us += us;
	hm_prof_draws.d[k].aw += area[2] >= area[0] ? area[2] - area[0] + 1 : 0;
	hm_prof_draws.d[k].ah += area[3] >= area[1] ? area[3] - area[1] + 1 : 0;
	hm_prof_draws.d[k].ay += area[1];
}

static int
hm_prof_draw_cmp(const void *a, const void *b)
{
	const double x = ((const __typeof__(hm_prof_draws.d[0]) *)a)->us, y = ((const __typeof__(hm_prof_draws.d[0]) *)b)->us;
	return x < y ? 1 : x > y ? -1 : 0;
}

/* (ws-hm-alib) HM_BLIT_WB / HM_WB_SYNC: see bench/plugin.py */
volatile long hm_wb_blit, hm_wb_blit_deferred, hm_wb_blit_skipped, hm_wb_blit_reads, hm_wb_put, hm_wb_sync_runs;
int
hm_blit_wb(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_BLIT_WB");

		on = e == NULL || e[0] != '0';
	}
	return on;
}
int
hm_wb_sync(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_WB_SYNC");

		on = e == NULL || e[0] != '0';
	}
	return on;
}

void
hm_prof_note(hakios_metal_cb *cb, double gpu, BOOL present)
{
	static const char *const kinds[] = {"draw", "copy", "clear", "dispatch"};
	double now;

	if (hm_prof_level() < 2) {
		return;
	}
	pthread_mutex_lock(&hm_prof.lock);
	now = hm_now();
	if (hm_prof.since == 0) {
		hm_prof.since = now;
	}
	if (present) {
		hm_prof.presents++;
	} else if (cb != NULL) {
		hm_prof.buffers++;
		hm_prof.gpuUs += gpu * 1e6;
		{   /* (ws-hm-perf2) the sync line: the GPU's own time, the census, the pass switches' counts */
			unsigned long long v[28];
			const int got = hakios_metal_cb_sync_counts(cb, v, 28);

			for (int k = 0; k < got; k++) {
				hm_prof.sync[k] += v[k];
			}
			if (got > 0) {
				hm_prof.synced++;
			}
		}
		for (unsigned i = 0;; i++) {
			unsigned kind = 0, w = 0, h = 0, draws = 0, format = 0, tiling = 0, gmem, la = 255, sa = 255;
			unsigned long long c = 0, l = 0, st = 0;
			double us = 0;
			int tiles, k;

			if (hakios_metal_cb_pass_time(cb, i, &kind, &w, &h, &draws, &us) <= (int)i) {
				break;
			}
			hakios_metal_cb_pass_info(cb, i, &format, &tiling, &c, &l, &st);
			tiles = hakios_metal_cb_pass_tiles(cb, i);
			hakios_metal_cb_pass_actions(cb, i, &la, &sa);   /* (redfin hmv3) */
			gmem = tiles > 0;
			if (kind == 0) {
				hm_prof.loads[la < 3 ? la : 3]++;
			}
			hm_prof.passes++;
			hm_prof.draws += draws;
			hm_prof.passUs += us;
			hm_prof.cleared += c, hm_prof.loaded += l, hm_prof.stored += st;
			if (gmem) {
				hm_prof.gmemPasses++;
				hm_prof.tiles += (unsigned)tiles;
			}
			if (kind == 0) {
				hm_prof.hist[draws == 0 ? 0 : draws == 1 ? 1 : draws < 5 ? 2 : draws < 16 ? 3 : draws < 56 ? 4 : 5]++;
			}
			for (k = 0; k < HM_PROF_CLASSES; k++) {
				struct hm_prof_class *x = &hm_prof.cls[k];
				if (x->count == 0 || (x->kind == kind && x->format == format && x->width == w && x->height == h && x->tiling == tiling && x->gmem == gmem &&
				    x->load == la && x->store == sa)) {
					break;
				}
			}
			if (k == HM_PROF_CLASSES) {
				hm_prof.other++;
				continue;
			}
			{
				struct hm_prof_class *x = &hm_prof.cls[k];
				x->kind = kind, x->format = format, x->width = w, x->height = h, x->tiling = tiling, x->gmem = gmem;
				x->load = la, x->store = sa;
				x->count++, x->draws += draws, x->tiles += gmem ? (unsigned)tiles : 0, x->us += us;
				x->cleared += c, x->loaded += l, x->stored += st;
			}
		}
		for (unsigned i = 0; hm_prof_level() >= 3; i++) {   /* (ws-hm-sbar) HM_PROF=3: the buffer's draws, each timed alone */
			const char *name = NULL;
			unsigned pass = 0, area[4] = {0, 0, 0, 0}, kind = 0, w = 0, h = 0, draws = 0;
			double dus = 0, pus = 0;

			if (hakios_metal_cb_draw_time(cb, i, &name, &dus) <= (int)i || name == NULL ||
			    hakios_metal_cb_draw_place(cb, i, &pass, area) <= (int)i) {
				break;
			}
			hakios_metal_cb_pass_time(cb, pass, &kind, &w, &h, &draws, &pus);
			hm_prof_draw_add(w, h, name, dus, area);
		}
	}
	if (now - hm_prof.since >= 5.0) {
		const double secs = now - hm_prof.since;
		const double frames = hm_prof.presents != 0 ? hm_prof.presents : 1;

		hm_print("prof: %.1f s: %u frames (%.1f fps), %u buffers, %u passes (%.1f a frame), %u draws (%.1f a pass); GPU %.2f ms a frame "
			 "(buffers), %.2f (passes' stamps); GMEM %u passes, %u tiles; MB a frame cleared %.2f, loaded %.2f, stored %.2f; draw passes by "
			 "draws 0:%u 1:%u 2-4:%u 5-15:%u 16-55:%u 56+:%u; draw passes by load DontCare:%u Load:%u Clear:%u none:%u (%s)%s\n",
			 secs, hm_prof.presents, hm_prof.presents / secs, hm_prof.buffers, hm_prof.passes, hm_prof.passes / frames, hm_prof.draws,
			 hm_prof.passes != 0 ? (double)hm_prof.draws / hm_prof.passes : 0.0, hm_prof.gpuUs / 1e3 / frames, hm_prof.passUs / 1e3 / frames,
			 hm_prof.gmemPasses, hm_prof.tiles, hm_prof.cleared / 1e6 / frames, hm_prof.loaded / 1e6 / frames, hm_prof.stored / 1e6 / frames,
			 hm_prof.hist[0], hm_prof.hist[1], hm_prof.hist[2], hm_prof.hist[3], hm_prof.hist[4], hm_prof.hist[5],
			 hm_prof.loads[0], hm_prof.loads[1], hm_prof.loads[2], hm_prof.loads[3],
			 hm_presents_seen ? "frames = presentDrawable" : "frames = buffers that drew the display's IOSurface",
			 hm_prof.other != 0 ? " (passes past the classes not listed)" : "");
		{   /* (redfin hm-int4) HM_DEADFILL: draws taken back in these seconds; and the pool */
			static unsigned long long droppedBefore;
			const unsigned long long dropped = hakios_metal_fills_dropped();
			const char *df = getenv("HM_DEADFILL");

			hm_print("prof: fills dropped %llu (%.1f a frame; HM_DEADFILL=%s)\n", dropped - droppedBefore, (dropped - droppedBefore) / frames,
				 df != NULL ? df : "1");
			droppedBefore = dropped;
			{   /* (ws-hm-cull) HM_CULL / HM_DEADFILL=2: draws culled under a later opaque cover in these seconds */
				static unsigned long long cullBefore[8];
				unsigned long long cs[8];
				const char *cl = getenv("HM_CULL");

				hakios_metal_cull_stats(cs);
				hm_print("prof: cull HM_CULL=%s: %llu draws culled (%.1f a frame), %.2f Mpx a frame (%.2f screens); by full cover %llu, "
					 "part cover %llu; kept by a reader %llu; passes %llu; deadfill2 full-cover take-backs %llu (%.1f a frame, %.2f Mpx a frame)\n",
					 cl != NULL ? cl : "0", cs[0] - cullBefore[0], (cs[0] - cullBefore[0]) / frames,
					 (cs[1] - cullBefore[1]) / 1e6 / frames, (cs[1] - cullBefore[1]) / 2740500.0 / frames,
					 cs[3] - cullBefore[3], cs[4] - cullBefore[4], cs[5] - cullBefore[5], cs[2] - cullBefore[2],
					 cs[6] - cullBefore[6], (cs[6] - cullBefore[6]) / frames, (cs[7] - cullBefore[7]) / 1e6 / frames);
				for (int i = 0; i < 8; i++) cullBefore[i] = cs[i];
			}
			{   /* (ws-hm-pool) HM_RT_CACHE: render targets made from the reuse cache in these seconds, and GEM objects asked for */
				static unsigned long long rcBefore[12];
				unsigned long long rc[12];

				hakios_metal_rt_cache_stats(rc);
				hm_print("prof: rtcache %lluMB: hits %llu misses %llu (%.1f MB reused), held %.1f MB in %llu, evicted %llu, let go %llu, "
					 "too big %llu; gem-new %llu (%.1f ms, %.2f ms each), retried %llu; HM_POOL_KEEP_MB=%s\n",
					 rc[11] >> 20, rc[0] - rcBefore[0], rc[1] - rcBefore[1], (rc[2] - rcBefore[2]) / 1048576.0, rc[3] / 1048576.0, rc[4],
					 rc[5] - rcBefore[5], rc[6] - rcBefore[6], rc[7] - rcBefore[7], rc[8] - rcBefore[8], (rc[9] - rcBefore[9]) / 1e6,
					 rc[8] != rcBefore[8] ? (rc[9] - rcBefore[9]) / 1e6 / (rc[8] - rcBefore[8]) : 0.0, rc[10] - rcBefore[10],
					 getenv("HM_POOL_KEEP_MB") != NULL ? getenv("HM_POOL_KEEP_MB") : "0");
				for (int i = 0; i < 12; i++) rcBefore[i] = rc[i];
			}
			hm_pool_note(now, 1);
		}
		{   /* (ws-hm-perf2) the sync line, a frame: the GPU's stamped time against the passes' stamps, what lies outside them */
			static unsigned long long was[4];
			unsigned long long sp[4];
			const unsigned long long *y = hm_prof.sync;
			const double gpuMs = y[0] / 1e6 / frames, preMs = y[1] / 1e6 / frames, passMs = hm_prof.passUs / 1e3 / frames;

			hakios_metal_pass_splits(sp);
			hm_print("prof: sync: a frame: GPU stamped %.2f ms (+%.2f in decode buffers), passes' stamps %.2f, outside them %.2f; "
				 "%.1f passes, %.1f WFIs, CCU flushes %.1f colour %.1f depth, %.1f cache flushes, %.1f waits, %.1f CACHE_INVALIDATE, "
				 "%.1f CCU invalidates, %.0f words (%.0f register), %.0f words by CP_MEMCPY, %.1f CP copies/fills (%.0f KB, unstamped), "
				 "%.1f blits; HM_PASS_FLUSH tails left out %.1f, barriers %.1f full %.1f invalidate, %.1f late tails; HM_PASS_STATIC heads carried %.1f; "
				 "HM_PASS_MERGE store joins %.1f; reopened on the same target (5 s) by a Clear %llu, state %llu, GMEM %llu, between %llu (%s)\n",
				 gpuMs, preMs, passMs, gpuMs - passMs, y[20] / frames, y[4] / frames, y[5] / frames, y[6] / frames, y[7] / frames,
				 y[8] / frames, y[9] / frames, y[10] / frames, y[2] / frames, y[3] / frames, y[11] / frames, y[18] / frames,
				 y[19] / 1e3 / frames, y[22] / frames, y[12] / frames, y[13] / frames, y[14] / frames, y[15] / frames, y[16] / frames,
				 y[17] / frames, sp[0] - was[0], sp[1] - was[1], sp[2] - was[2], sp[3] - was[3],
				 getenv("HM_PASS_FLUSH") ? getenv("HM_PASS_FLUSH") : "lazy");
			memcpy(was, sp, sizeof(was));
		}
		{   /* (ws-hm-int6) the UBWC pass classes a frame, and HM_BLEND_OPT's / the flag zeroing's running totals */
			static unsigned long long wasU[3];
			unsigned long long u[3];
			const unsigned long long *y = hm_prof.sync;

			hakios_metal_ubwc_counts(u);
			hm_print("prof: sync: ubwc: a frame: %.1f UBWC draw passes (%.1f in GMEM), %.1f UBWC 2D copies, %.1f compressed/linear switches; "
				 "blendsMadeWrites %llu (+%llu, HM_BLEND_OPT=%s), UBWC textures made %llu (+%llu), flag buffers zeroed %llu (+%llu); "
				 "HM_UBWC_RT=%s HM_GMEM=%s\n",
				 y[24] / frames, y[25] / frames, y[26] / frames, y[27] / frames, u[0], u[0] - wasU[0],
				 getenv("HM_BLEND_OPT") ? getenv("HM_BLEND_OPT") : "unset", u[1], u[1] - wasU[1], u[2], u[2] - wasU[2],
				 getenv("HM_UBWC_RT") ? getenv("HM_UBWC_RT") : "unset", getenv("HM_GMEM") ? getenv("HM_GMEM") : "unset");
			memcpy(wasU, u, sizeof(wasU));
		}
		{   /* (ws-hm-sbar) HM_FETCH_ORDER: framebuffer-fetch barriers in sysmem passes, and fetching draws ordered without one */
			static unsigned long long wasF[2];
			unsigned long long f[3];

			hakios_metal_fetch_counts(f);
			hm_print("prof: sync: fetch: a frame: %.1f fetch barriers, %.1f fetching draws ordered without one (HM_FETCH_ORDER=%llu)\n",
				 (f[0] - wasF[0]) / frames, (f[1] - wasF[1]) / frames, f[2]);
			wasF[0] = f[0], wasF[1] = f[1];
		}
		if (hm_prof_level() >= 3 && hm_prof_draws.n != 0) {   /* (ws-hm-sbar) HM_PROF=3's draw table */
			hm_print("prof: draws: %u timed alone (%.1f a frame), %.2f ms a frame; FETCH %.1f a frame, %.2f ms; status-bar rows of "
				 "display-sized passes: %.1f a frame (%.1f FETCH), %.2f ms%s\n",
				 hm_prof_draws.n, hm_prof_draws.n / frames, hm_prof_draws.us / 1e3 / frames, hm_prof_draws.fetchN / frames,
				 hm_prof_draws.fetchUs / 1e3 / frames, hm_prof_draws.sbN / frames, hm_prof_draws.sbFetchN / frames,
				 hm_prof_draws.sbUs / 1e3 / frames, hm_prof_draws.other != 0 ? " (draws past the table not listed)" : "");
			qsort(hm_prof_draws.d, HM_PROF_DRAWS, sizeof(hm_prof_draws.d[0]), hm_prof_draw_cmp);
			for (int k = 0; k < 24 && hm_prof_draws.d[k].count != 0; k++) {
				const double n = hm_prof_draws.d[k].count;

				hm_print("prof:   draw into %4ux%-4u %5.1f a frame, %7.1f us each, %6.2f ms a frame; ~%.0fx%.0f at y %.0f; %u in the bar rows | %s\n",
					 hm_prof_draws.d[k].w, hm_prof_draws.d[k].h, n / frames, hm_prof_draws.d[k].us / n, hm_prof_draws.d[k].us / 1e3 / frames,
					 hm_prof_draws.d[k].aw / n, hm_prof_draws.d[k].ah / n, hm_prof_draws.d[k].ay / n, hm_prof_draws.d[k].sb,
					 hm_prof_draws.d[k].name);
			}
			memset(&hm_prof_draws, 0, sizeof(hm_prof_draws));
		}
		{   /* (ws-hm-alib) HM_BLIT_WB */
			static long wbB, wbD, wbS, wbR, wbP, wbY;
			const long b = hm_wb_blit, d = hm_wb_blit_deferred, sk = hm_wb_blit_skipped, r = hm_wb_blit_reads, p = hm_wb_put, y = hm_wb_sync_runs;

			hm_print("prof: shadow write-backs: blit targets written back %ld, deferred to a later writer %ld, not written (level/YCbCr) %ld; "
					 "blit sources refreshed %ld; replaceRegion %ld; write-backs run at completion %ld (HM_BLIT_WB=%d HM_WB_SYNC=%d)\n",
					 b - wbB, d - wbD, sk - wbS, r - wbR, p - wbP, y - wbY, hm_blit_wb(), hm_wb_sync());
			wbB = b, wbD = d, wbS = sk, wbR = r, wbP = p, wbY = y;
		}
		qsort(hm_prof.cls, HM_PROF_CLASSES, sizeof(hm_prof.cls[0]), hm_prof_cmp);
		for (int k = 0; k < 12 && hm_prof.cls[k].count != 0; k++) {
			const struct hm_prof_class *x = &hm_prof.cls[k];
			char tiles[32] = "";

			if (x->gmem) {
				snprintf(tiles, sizeof(tiles), ", %.1f tiles", (double)x->tiles / x->count);
			}
			hm_print("prof:   %-8s fmt %3u %4ux%-4u %-6s %-6s %s/%s x%-5u %5.1f draws, %7.1f us a pass, %6.2f ms a frame; KB a pass cleared %.0f loaded %.0f stored %.0f%s\n",
				 x->kind < 4 ? kinds[x->kind] : "?", x->format, x->width, x->height, x->tiling ? "UBWC" : "linear",
				 x->load == 0 ? "dontcare" : x->load == 1 ? "load" : x->load == 2 ? "clear" : "-",
				 x->store == 0 ? "dontcare" : x->store == 1 ? "store" : "-",
				 x->gmem ? "GMEM" : "sysmem", x->count, (double)x->draws / x->count, x->us / x->count, x->us / 1e3 / frames,
				 x->cleared / 1e3 / x->count, x->loaded / 1e3 / x->count, x->stored / 1e3 / x->count,
				 tiles);
		}
		memset(&hm_prof.since, 0, sizeof(hm_prof) - offsetof(__typeof__(hm_prof), since));
	}
	pthread_mutex_unlock(&hm_prof.lock);
}

/* (redfin hmv2) HM_UBWC_RT=1: CoreAnimation's own render targets compressed too -- a private 2D, one-level, single-sampled
 * RGBA8 or BGRA8 (or sRGB) texture drawn into and sampled, never written by a kernel. 0 (default) linear, as before */
BOOL
hm_ubwc_rt(MTLTextureDescriptor *descriptor, MTLTextureUsage usage)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_UBWC_RT");
		on = e == NULL || e[0] != '0';
		hm_print("HM_UBWC_RT=%s: render targets %s (ws-hm-ubwc2: HM_UBWC_MIN=%s HM_UBWC_ALIGN=%s HM_UBWC_FETCH=%s HM_UBWC_ZERO=%s HM_UBWC_LOG=%s)\n",
			 e != NULL ? e : "unset", on ? "compressed (UBWC) where served" : "linear",
			 getenv("HM_UBWC_MIN") ? getenv("HM_UBWC_MIN") : "unset(512x512)", getenv("HM_UBWC_ALIGN") ? getenv("HM_UBWC_ALIGN") : "unset(0)",
			 getenv("HM_UBWC_FETCH") ? getenv("HM_UBWC_FETCH") : "unset(1)", getenv("HM_UBWC_ZERO") ? getenv("HM_UBWC_ZERO") : "unset(2048)",
			 getenv("HM_UBWC_LOG") ? getenv("HM_UBWC_LOG") : "unset(0)");
	}
	return on && [descriptor textureType] == MTLTextureType2D && [descriptor mipmapLevelCount] == 1 && [descriptor sampleCount] == 1 &&
	       ([descriptor pixelFormat] == MTLPixelFormatRGBA8Unorm || [descriptor pixelFormat] == MTLPixelFormatBGRA8Unorm ||
		[descriptor pixelFormat] == MTLPixelFormatRGBA8Unorm_sRGB || [descriptor pixelFormat] == MTLPixelFormatBGRA8Unorm_sRGB) &&
	       (usage & MTLTextureUsageRenderTarget) != 0 && (usage & MTLTextureUsageShaderWrite) == 0 &&
	       (usage & ~(MTLTextureUsage)(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead)) == 0 &&
	       [descriptor storageMode] == MTLStorageModePrivate &&
	       /* (ws-hm-ubwc2) the core's rule set: HM_UBWC_MIN (default 512x512), HM_UBWC_ALIGN, Mesa's 16-wide floor; a
	        * target it keeps linear is made linear here (the reason in HM_UBWC_LOG's line), never refused */
	       hakios_metal_ubwc_rt_ok((unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)usage);
}

/* (GPU-05) HM_UBWC_MEMLESS=1: a memoryless colour attachment compressed (UBWC). This GPU draws a pass into memory
 * (sysmem), so a texture Metal asks for with memoryless storage -- one CoreAnimation draws into and reads back by
 * framebuffer fetch within one pass (its home-screen pass: 1125x2436 BGRA8, cleared, drawn into, fetched) -- is a full-size
 * buffer the pass writes and reads. Compressed, it moves fewer bytes, as HM_UBWC_RT's targets do; nothing reads it past
 * its pass (memoryless), so no linear reader meets its layout. The same rules as HM_UBWC_RT's otherwise (2D, one level,
 * one sample, RGBA8/BGRA8 or sRGB, drawn into and at most sampled, the core's size rules). 0 (default): linear, as before */
BOOL
hm_ubwc_memless(MTLTextureDescriptor *descriptor, MTLTextureUsage usage)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_UBWC_MEMLESS");
		on = e == NULL || e[0] == '\0' || e[0] != '0';   /* (GPU-36) default 1 */
		hm_print("HM_UBWC_MEMLESS=%s: memoryless colour attachments %s\n", e != NULL ? e : "unset", on ? "compressed (UBWC) where served" : "linear");
	}
	return on && [descriptor storageMode] == MTLStorageModeMemoryless && [descriptor textureType] == MTLTextureType2D &&
	       [descriptor mipmapLevelCount] == 1 && [descriptor sampleCount] == 1 &&
	       ([descriptor pixelFormat] == MTLPixelFormatRGBA8Unorm || [descriptor pixelFormat] == MTLPixelFormatBGRA8Unorm ||
		[descriptor pixelFormat] == MTLPixelFormatRGBA8Unorm_sRGB || [descriptor pixelFormat] == MTLPixelFormatBGRA8Unorm_sRGB) &&
	       (usage & MTLTextureUsageRenderTarget) != 0 && (usage & MTLTextureUsageShaderWrite) == 0 &&
	       (usage & ~(MTLTextureUsage)(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead)) == 0 &&
	       hakios_metal_ubwc_rt_ok((unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)usage);
}

/* (redfin hmv3) HM_GMEM in the environment (bench/m2shim.m passes it from /var/local/hmetal/ca/env): where a render pass
 * is drawn.
 *   0      every pass in sysmem, straight into memory (as metal2vulkan's TU_DEBUG=sysmem); the default unless the
 *          boot-args name metal_gmem=1 or metal_gmem_draws=
 *   1      upstream's rule: GMEM for a pass of at least metal_gmem_draws draws (56 unless the boot-arg says), boot-arg
 *          metal_gmem=1 and metal_gmem_off as before; the default when the boot-args name either
 *   N >= 2 GMEM for a pass of at least N draws
 *   ...,T  (any of the above) and only where the pass's plan has at most T tiles (bins)
 *   auto   (redfin ws-hm-ubwc) per pass, turnip's autotuner as far as it applies here: a pass whose like had 5 draws or
 *          fewer last time stays in sysmem (tu_autotune.cc fallback_use_bypass), a compressed (UBWC) target always does
 *          (gmemPlan: the tiles' loads and stores take linear targets), a plan of more than T tiles (default 8: the full
 *          1125x2436 BGRA8 screen is 24 bins of 576x208 and never qualifies) does; the rest is measured both ways by the
 *          passes' own GPU stamps and the cheaper kept (CommandQueue::preferGmem). Loads skipped for Clear/DontCare,
 *          stores for DontCare, binning as metal_gmem_off says, as for 1.
 * Why 0: hmt4 on the A620 (512 KiB GMEM) drew the 1125x2436 BGRA8 screen in 52 tiles. A GMEM pass of ~91 draws took
 * 15.2 ms (0.29 ms a tile; each pass loading ~11 MB and storing 11-22 MB, ~2.5-3 ms of bandwidth alone, and every
 * draw replayed in each tile it reaches), 62-66 % of the GPU's time; a full-screen sysmem pass of ~18 draws took 1.7 ms,
 * so ~91 draws in sysmem come to ~8-9 ms, and m2v (Turnip, sysmem) draws the same frames in 8.9 ms. */
/* (redfin memless) HM_MEMLESS_LOG */
/* (GPU-12) HM_MEMLESS_LAZY=1 (default): defer GPU BO allocation for MTLStorageModeMemoryless textures until first bind */
/* (GPU-08) HM_NONUNIFORM_TG=1 (default): support dispatchThreads:threadsPerThreadgroup: with arbitrary grid sizes */
int
hm_nonuniform_tg_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_NONUNIFORM_TG");

		on = e == NULL || e[0] == '\0' || atoi(e) != 0;
	}
	return on;
}

int
hm_memless_lazy_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_MEMLESS_LAZY");

		on = e == NULL || e[0] == '\0' || atoi(e) != 0;
	}
	return on;
}

int
hm_memless_log_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_MEMLESS_LOG");

		on = e != NULL && atoi(e) != 0;
	}
	return on;
}

int
hm_gmem_mode(unsigned *tiles)
{
	static int mode = -1;
	static unsigned limit;

	if (mode < 0) {
		const char *e = getenv("HM_GMEM"), *comma;
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const int bootarg = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
				    (strstr(args, "metal_gmem=1") != NULL || strstr(args, "metal_gmem_draws=") != NULL);
		int m;

		if (e == NULL || e[0] == '\0') {
			m = bootarg ? 1 : HM_GMEM_AUTO;   /* (GPU-36) default auto,8 */
			if (m == HM_GMEM_AUTO) limit = 8;
		} else if (strncmp(e, "auto", 4) == 0) {   /* (redfin ws-hm-ubwc) */
			m = HM_GMEM_AUTO;
			limit = 8;
			if ((comma = strchr(e, ',')) != NULL && atoi(comma + 1) > 0) limit = (unsigned)atoi(comma + 1);
		} else {
			m = atoi(e);
			if (m < 0) m = 0;
			if ((comma = strchr(e, ',')) != NULL && atoi(comma + 1) > 0) limit = (unsigned)atoi(comma + 1);
		}
		hm_print("HM_GMEM=%s: %s%s%u%s\n", e != NULL ? e : (bootarg ? "unset (boot-arg metal_gmem*: upstream's rule)" : "unset (default 0)"),
			 m == 0 ? "every pass in sysmem" : m == 1 ? "upstream's rule (metal_gmem_draws, 56 unless the boot-arg says)" :
			 m == HM_GMEM_AUTO ? "per pass (auto: sysmem for 5 draws or fewer and for UBWC targets, else the measured cheaper)" : "GMEM for passes of at least N draws",
			 limit != 0 ? ", at most " : "", limit, limit != 0 ? " tiles" : "");
		mode = m;
	}
	if (tiles != NULL) *tiles = limit;
	return mode;
}

/* (redfin hmv3) whether a render pass into TEXTURE draws the display: an IOSurface target as large as the largest seen */
BOOL
hm_frame_target(id texture)
{
	static unsigned long long largest;
	unsigned long long area;

	if (texture == nil || ![texture respondsToSelector:@selector(iosurface)] || [texture iosurface] == NULL) {
		return NO;
	}
	area = (unsigned long long)[texture width] * [texture height];
	if (area < largest) {
		return NO;
	}
	largest = area;
	return YES;
}

/* ---- (ws-hm-defer) HM_DEFER (bench/plugin.py "ws-hm-defer") ---- */
int
hm_defer_mode(void)
{
	static int mode = -1;

	if (mode < 0) {
		const char *e = getenv("HM_DEFER");
		int m = e != NULL && e[0] != '\0' ? atoi(e) : 0;

		mode = m < 0 || m > 2 ? 0 : m;
	}
	return mode;
}

const char *
hm_defer_name(void)
{
	const char *e = getenv("HM_DEFER_NAME");
	return e != NULL && e[0] != '\0' ? e : "hakios.metal.defer";
}

static int64_t
hmd_cont_ns(void)   /* the core's transport clock (mach_continuous_time), as hm_pf_cont_ns */
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) mach_timebase_info(&tb);
	return (int64_t)(mach_continuous_time() * tb.numer / tb.denom);
}

int64_t hmd_caller_done_ns;                   /* the caller's hm time of buffers completed since the last frame (atomic) */

static const char *const hmt_group_name[HMT_GROUPS] = { "pass", "pso", "bind", "state", "draw", "blit", "compute", "commit", "present", "wait" };

int
hmt_env_int(const char *name, int fallback)
{
	const char *e = getenv(name);
	return e != NULL && e[0] != 0 ? atoi(e) : fallback;
}

int
hmt_level(void)
{
	static int level = -1;

	if (level < 0) level = hmt_env_int("HM_TRACE", 0) < 0 ? 0 : hmt_env_int("HM_TRACE", 0);
	return level;
}



static void
hmt_buf_add(struct hmt_buf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void
hmt_buf_add(struct hmt_buf *b, const char *fmt, ...)
{
	va_list ap;

	for (int tries = 0; tries < 2; tries++) {
		const size_t room = b->cap - b->n;
		int k;

		va_start(ap, fmt);
		k = vsnprintf(b->p != NULL ? b->p + b->n : NULL, b->p != NULL ? room : 0, fmt, ap);
		va_end(ap);
		if (k < 0) return;
		if (b->p != NULL && (size_t)k < room) {
			b->n += (size_t)k;
			return;
		}
		size_t cap = b->cap ? b->cap : 1024;
		while (cap - b->n <= (size_t)k) cap *= 2;
		char *q = realloc(b->p, cap);
		if (q == NULL) return;
		b->p = q, b->cap = cap;
	}
}

/* a command buffer's record (HakiosMetalCommandBuffer's _hmt): written by the thread encoding it, then by the commit
 * and the completion; emitted by whichever of those two comes second (gates), freed with the buffer */
/* the ring: two halves of HM_TRACE_RING_KB / 2 */
static struct {
	pthread_mutex_t lock;
	char *cur, *prev;
	size_t curN, prevN, cap;
	unsigned long long dropped;
	long trigMtime;
	int trigSeen;
	int64_t lastCheck, lastFlush;
	unsigned seq;
	dispatch_queue_t writer;
} hmt_ring = { PTHREAD_MUTEX_INITIALIZER };

/* recent first-use events, for the hitch lines */
#define HMT_EV_N 512
static struct {
	pthread_mutex_t lock;
	unsigned next;
	struct { int64_t start, dur; unsigned long long bytes; char kind[24]; char what[72]; } ev[HMT_EV_N];
} hmt_ev = { PTHREAD_MUTEX_INITIALIZER };

static void
hmt_ring_add(const char *s, size_t n)
{
	if (n == 0) return;
	pthread_mutex_lock(&hmt_ring.lock);
	if (hmt_ring.cap == 0) {
		hmt_ring.cap = (size_t)(hmt_env_int("HM_TRACE_RING_KB", 4096) < 64 ? 64 : hmt_env_int("HM_TRACE_RING_KB", 4096)) * 512;
	}
	if (hmt_ring.cur == NULL) hmt_ring.cur = malloc(hmt_ring.cap), hmt_ring.curN = 0;
	if (hmt_ring.cur != NULL && hmt_ring.curN + n > hmt_ring.cap) {
		if (hmt_ring.prev != NULL) hmt_ring.dropped += hmt_ring.prevN;
		free(hmt_ring.prev);
		hmt_ring.prev = hmt_ring.cur, hmt_ring.prevN = hmt_ring.curN;
		hmt_ring.cur = malloc(hmt_ring.cap), hmt_ring.curN = 0;
	}
	if (hmt_ring.cur != NULL && n <= hmt_ring.cap) {
		memcpy(hmt_ring.cur + hmt_ring.curN, s, n);
		hmt_ring.curN += n;
	}
	pthread_mutex_unlock(&hmt_ring.lock);
}

static void
hmt_dir(char *out, size_t size)
{
	const char *d = getenv("HM_TRACE_DIR");

	snprintf(out, size, "%s", d != NULL && d[0] ? d : "/var/local/hmetal/trace");
	mkdir(out, 0777);
	if (access(out, W_OK) != 0) {
		char tmp[PATH_MAX] = "";

		if (confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof(tmp)) > 0) snprintf(out, size, "%s", tmp);
		else snprintf(out, size, "/tmp");
	}
}

/* everything in the ring to a file (on the writer queue: no completion waits for the disk) */
static void
hmt_flush(int trigger)
{
	char *a, *b;
	size_t an, bn;
	unsigned long long dropped;
	unsigned seq;

	pthread_mutex_lock(&hmt_ring.lock);
	a = hmt_ring.prev, an = hmt_ring.prevN;
	b = hmt_ring.cur, bn = hmt_ring.curN;
	dropped = hmt_ring.dropped;
	hmt_ring.prev = NULL, hmt_ring.prevN = 0;
	hmt_ring.cur = NULL, hmt_ring.curN = 0;
	hmt_ring.dropped = 0;
	seq = trigger ? ++hmt_ring.seq : 0;
	if (hmt_ring.writer == NULL) hmt_ring.writer = dispatch_queue_create("hakios.trace.writer", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
	pthread_mutex_unlock(&hmt_ring.lock);
	const int64_t clockNs = hmt_now();
	struct timeval tv;

	gettimeofday(&tv, NULL);
	dispatch_async(hmt_ring.writer, ^{
		char dir[PATH_MAX], path[PATH_MAX];
		int fd;

		hmt_dir(dir, sizeof(dir));
		if (seq != 0) snprintf(path, sizeof(path), "%s/%s-%d-%u.hmt", dir, getprogname(), getpid(), seq);
		else snprintf(path, sizeof(path), "%s/%s-%d.hmt", dir, getprogname(), getpid());
		fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
		if (fd >= 0) {
			char head[512];
			const int k = snprintf(head, sizeof(head), "# hm-trace 1 proc=%s pid=%d level=%d t0_ns=%lld clock_ns=%lld unix=%ld.%06d "
					       "dropped_bytes=%llu groups=pass,pso,bind,state,draw,blit,compute,commit,present,wait\n",
					       getprogname(), getpid(), hmt_level(), (long long)hmt_t0, (long long)clockNs, (long)tv.tv_sec,
					       (int)tv.tv_usec, dropped);
			write(fd, head, (size_t)k);
			if (a != NULL) write(fd, a, an);
			if (b != NULL) write(fd, b, bn);
			close(fd);
			hm_print("trace: %zu KB written to %s%s\n", (an + bn) / 1024, path, dropped ? " (older lines dropped: the ring was full)" : "");
		} else {
			hm_print("trace: could not write %s: %s\n", path, strerror(errno));
		}
		free(a);
		free(b);
	});
}

/* the trigger file and the period, looked at no more than every 250 ms */
static void
hmt_maybe_flush(void)
{
	const int64_t now = hmt_now();
	struct stat st;
	int go = 0;
	long m = 0;

	if (now - hmt_ring.lastCheck < 250000000ll) return;
	hmt_ring.lastCheck = now;
	{
		const char *tr = getenv("HM_TRACE_TRIGGER");

		if (stat(tr != NULL && tr[0] ? tr : "/var/local/hmetal/ca/trace-go", &st) == 0) {
			m = (long)st.st_mtime * 1000 + (long)(st.st_mtimespec.tv_nsec / 1000000);
		}
	}
	if (!hmt_ring.trigSeen) {
		hmt_ring.trigSeen = 1;
		hmt_ring.trigMtime = m;
	} else if (m != hmt_ring.trigMtime) {
		hmt_ring.trigMtime = m;
		go = 1;
	}
	if (go) {
		hmt_flush(1);
		hmt_ring.lastFlush = now;
		return;
	}
	const int every = hmt_env_int("HM_TRACE_FLUSH_S", 0);
	if (every > 0 && now - hmt_ring.lastFlush >= (int64_t)every * 1000000000ll) {
		hmt_ring.lastFlush = now;
		hmt_flush(0);
	}
}

static double hmt_us(int64_t ns) { return (double)ns / 1e3; }
static double hmt_rel_us(int64_t at) { return at != 0 ? (double)(at - hmt_t0) / 1e3 : -1; }

/* the core's first-use events (any thread), and the plug-in's own */
static void
hmt_sink(const char *kind, const char *what, int64_t start, int64_t dur, unsigned long long bytes, void *ctx)
{
	char line[400];
	(void)ctx;

	pthread_mutex_lock(&hmt_ev.lock);
	{
		typeof(hmt_ev.ev[0]) *e = &hmt_ev.ev[hmt_ev.next++ % HMT_EV_N];

		e->start = start, e->dur = dur, e->bytes = bytes;
		snprintf(e->kind, sizeof(e->kind), "%s", kind);
		snprintf(e->what, sizeof(e->what), "%s", what);
	}
	pthread_mutex_unlock(&hmt_ev.lock);
	const int k = snprintf(line, sizeof(line), "E %.0f %.0f %llu f=%llu %s %s\n", hmt_rel_us(start), hmt_us(dur), bytes,
			       __atomic_load_n(&hmt_frames, __ATOMIC_RELAXED), kind, what);
	if (k > 0) hmt_ring_add(line, (size_t)k < sizeof(line) ? (size_t)k : sizeof(line) - 1);
}

static void
hmt_event(const char *kind, const char *what, int64_t start, int64_t dur, unsigned long long bytes)
{
	if (hmt_level() >= 1) hmt_sink(kind, what, start, dur, bytes, NULL);
}

/* (redfin hm-trace) the stage cache's counts at 60 s and 180 s after the device opened (whatever HM_TRACE says) */
static volatile int hmt_prewarm_ran;
static unsigned hmt_prewarm_n[5];

static void
hmt_cache_line(const char *when)
{
	unsigned long long t[12];

	hakios_metal_cache_totals(t);
	hm_print("hm-cache: at %s: stages %llu compiled (%.0f ms), %llu from the disk cache (%.0f ms), %llu from a seed (%.0f ms), "
		 "%llu from the memo; %llu written; read masks %llu translated (%.0f ms), %llu from disk, %llu written; prewarm %s "
		 "(%u manifests, %u present, %u made)\n", when, t[0], t[1] / 1e6, t[2], t[3] / 1e6, t[4], t[5] / 1e6, t[6], t[11],
		 t[7], t[8] / 1e6, t[9], t[10], hmt_prewarm_ran ? "done" : "not run (yet)", hmt_prewarm_n[0], hmt_prewarm_n[1],
		 hmt_prewarm_n[2]);
}

void
hmt_prewarm_note(const unsigned n[5])
{
	memcpy(hmt_prewarm_n, n, sizeof(hmt_prewarm_n));
	hmt_prewarm_ran = 1;
}

/* once, when the device opens: the sink when HM_TRACE >= 1, and the cache lines */
void
hmt_start(void)
{
	static int started;

	if (__sync_lock_test_and_set(&started, 1)) return;
	hmt_t0 = hmt_now();
	if (hmt_level() >= 1) {
		hakios_metal_trace_set_sink(hmt_sink, NULL);
		hm_print("trace: HM_TRACE=%d (hm-trace): per-buffer records%s, first-use events, hitches past %d ms encode / %d ms GPU; "
			 "ring %d KB, files in HM_TRACE_DIR on a touch of %s%s\n", hmt_level(),
			 hmt_level() >= 2 ? (hmt_env_int("HM_TRACE_DRAW_TS", 0) ? " and draws (GPU-stamped: HM_TRACE_DRAW_TS=1)" : " and draws (no GPU stamps)") : "",
			 hmt_env_int("HM_TRACE_HITCH_ENC_MS", 11), hmt_env_int("HM_TRACE_HITCH_GPU_MS", 22), hmt_env_int("HM_TRACE_RING_KB", 4096),
			 getenv("HM_TRACE_TRIGGER") != NULL ? getenv("HM_TRACE_TRIGGER") : "/var/local/hmetal/ca/trace-go",
			 hmt_env_int("HM_TRACE_FLUSH_S", 0) > 0 ? " and every HM_TRACE_FLUSH_S" : "");
	}
	if (hmt_env_int("HM_CACHE_LINE", 1)) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60ll * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ hmt_cache_line("60 s"); });
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 180ll * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ hmt_cache_line("180 s"); });
	}
}

struct hmt_cb *
hmt_new(hakios_metal_cb *cb, double beganSecs, double madeSecs)
{
	struct hmt_cb *r;

	if (hmt_level() < 1 || cb == NULL || (r = calloc(1, sizeof(*r))) == NULL) return NULL;
	r->cb = cb;
	r->id = __atomic_add_fetch(&hmt_ids, 1, __ATOMIC_RELAXED);
	r->made = hmt_now();
	r->began = r->made - (int64_t)((madeSecs - beganSecs) * 1e9);
	r->blockedMs = (madeSecs - beganSecs) * 1e3;   /* the slot wait */
	return r;
}

void
hmt_free(void *p)
{
	struct hmt_cb *r = p;

	if (r == NULL) return;
	free(r->tail.p);
	free(r);
}

static void
hmt_emit(struct hmt_cb *r)
{
	struct hmt_buf b = { NULL, 0, 0 };
	const int64_t enc = r->commitAt > r->made ? r->commitAt - r->made : 0, c2d = r->doneAt > r->commitAt ? r->doneAt - r->commitAt : 0;
	int64_t cpu = 0;

	for (int g = 0; g < HMT_GROUPS; g++) cpu += g == HMT_WAIT ? 0 : r->ns[g];
	hmt_buf_add(&b, "C %llu fr=%d f=%llu made=%.0f slot=%.0f enc=%.0f first=%.0f commit=%.0f c2d=%.0f gpu=%.0f st=%d passes=%u draws=%u "
		    "disp=%u copies=%u clears=%u cpu=%.0f blk=%.0f cw=%.0f cc=%.0f dq=%.0f dj=%u qd=%u dl=%.0f ks=%.0f", r->id, r->frame, r->frameNo,
		    hmt_rel_us(r->made),
		    hmt_us(r->made - r->began), hmt_us(enc), r->firstEnc ? hmt_us(r->firstEnc - r->made) : -1, hmt_us(r->ns[HMT_COMMIT]),
		    hmt_us(c2d), hmt_us(r->gpuNs), r->status, r->passes, r->draws, r->dispatches, r->copies, r->clears, hmt_us(cpu),
		    r->blockedMs * 1e3, r->compileWaitMs * 1e3, r->compileMs * 1e3, hmt_us(r->dqNs), r->dj, r->qd, hmt_us(r->dlNs), hmt_us(r->ksNs));
	for (int g = 0; g < HMT_GROUPS; g++) {
		if (r->n[g] != 0) hmt_buf_add(&b, " %s=%.0f/%u", hmt_group_name[g], hmt_us(r->ns[g]), r->n[g]);
	}
	hmt_buf_add(&b, "\n");
	if (r->tail.n != 0) hmt_buf_add(&b, "%.*s", (int)r->tail.n, r->tail.p);
	/* a hitch: the first-use events inside the buffer's life */
	if (enc / 1e6 > hmt_env_int("HM_TRACE_HITCH_ENC_MS", 11) || c2d / 1e6 > hmt_env_int("HM_TRACE_HITCH_GPU_MS", 22)) {
		struct hmt_buf h = { NULL, 0, 0 };
		unsigned found = 0;
		static int64_t since;
		static unsigned said;

		hmt_buf_add(&h, "H %llu fr=%d f=%llu enc=%.1f c2d=%.1f gpu=%.1f blk=%.1f cc=%.1f events:", r->id, r->frame, r->frameNo, enc / 1e6,
			    c2d / 1e6, r->gpuNs / 1e6, r->blockedMs, r->compileMs);
		pthread_mutex_lock(&hmt_ev.lock);
		for (unsigned i = 0; i < HMT_EV_N && i < hmt_ev.next; i++) {
			const typeof(hmt_ev.ev[0]) *e = &hmt_ev.ev[(hmt_ev.next - 1 - i) % HMT_EV_N];

			if (e->start + e->dur < r->began || e->start > (r->doneAt ? r->doneAt : hmt_now())) continue;
			if (found++ < 24) hmt_buf_add(&h, " %s:%.1fms:%lluKB:%s", e->kind, e->dur / 1e6, e->bytes / 1024, e->what);
		}
		pthread_mutex_unlock(&hmt_ev.lock);
		if (found == 0) hmt_buf_add(&h, " none (no first-use work: look at the groups, the passes and the GPU time)");
		else if (found > 24) hmt_buf_add(&h, " (+%u more)", found - 24);
		hmt_buf_add(&h, "\n");
		hmt_buf_add(&b, "%.*s", (int)h.n, h.p);
		{
			const int64_t now = hmt_now();

			if (now - since > 10000000000ll) since = now, said = 0;
			if (said++ < 20) hm_print("trace: hitch %.*s", (int)h.n - 2, h.p + 2);
		}
		free(h.p);
	}
	hmt_ring_add(b.p, b.n);
	free(b.p);
	free(r->tail.p);
	r->tail.p = NULL, r->tail.n = r->tail.cap = 0;
	hmt_maybe_flush();
}

static void
hmt_gate(struct hmt_cb *r)
{
	if (r != NULL && __atomic_add_fetch(&r->gates, 1, __ATOMIC_ACQ_REL) == 2) hmt_emit(r);
}

/* the commit call, timed; the record's first gate */
void
hmt_commit_call(void *rp, hakios_metal_cb *cb, void (*done)(hakios_metal_cb *, void *), void *ctx)
{
	struct hmt_cb *r = rp;

	if (r == NULL) {
		hakios_metal_cb_commit(cb, done, ctx);
		return;
	}
	const int64_t t0 = hmt_now();
	hakios_metal_cb_commit(cb, done, ctx);
	r->ns[HMT_COMMIT] += hmt_now() - t0;
	r->n[HMT_COMMIT]++;
	hmt_gate(r);
}

/* -commit: when, and whether it drew the display (a frame) */
void
hmt_committed(void *rp, BOOL frame)
{
	struct hmt_cb *r = rp;

	if (r == NULL) return;
	r->commitAt = hmt_now();
	r->commitCont = hmd_cont_ns();   /* (ws-hm-defer) */
	r->frame = frame ? 1 : 0;
	r->frameNo = frame ? __atomic_add_fetch(&hmt_frames, 1, __ATOMIC_RELAXED) : __atomic_load_n(&hmt_frames, __ATOMIC_RELAXED);
}

/* completed: the GPU's numbers, each pass's and (HM_TRACE=2) each draw's; the record's second gate */
void
hmt_done(void *rp, hakios_metal_cb *cb)
{
	struct hmt_cb *r = rp;

	if (r == NULL) return;
	r->doneAt = hmt_now();
	r->gpuNs = hakios_metal_cb_gpu_nanoseconds(cb);
	{   /* (ws-hm-defer) the deferred thread's share, and commit -> core commit / kernel submit (transport clock) */
		int64_t w = 0, cns = 0, kin = 0, kout = 0;
		unsigned j = 0, qd = 0;

		if (hakios_metal_cb_defer_stats(cb, &w, &j, &qd) == 0) r->dqNs = w, r->dj = j, r->qd = qd;
		if (r->commitCont != 0 && hakios_metal_cb_submit_times(cb, &cns, &kin, &kout) == 0) {
			r->dlNs = cns > r->commitCont ? cns - r->commitCont : 0;
			r->ksNs = kout > r->commitCont ? kout - r->commitCont : 0;
		}
	}
	r->status = (int)hakios_metal_cb_status(cb);
	hakios_metal_cb_counts(cb, &r->passes, &r->draws, &r->dispatches, &r->copies, &r->clears);
	{
		unsigned kind = 0, w = 0, h = 0, draws = 0;
		double us = 0;
		const int n = hakios_metal_cb_pass_time(cb, 0, &kind, &w, &h, &draws, &us);

		for (int i = 0; i < n; i++) {
			if (i > 0 && hakios_metal_cb_pass_time(cb, (unsigned)i, &kind, &w, &h, &draws, &us) < 0) break;
			hmt_buf_add(&r->tail, "P %llu %d %s %ux%u draws=%u gpu=%.1f\n", r->id, i,
				    kind == 0 ? "draw" : kind == 1 ? "dispatch" : kind == 2 ? "copy" : "other", w, h, draws, us);
		}
	}
	if (hmt_level() >= 2) {
		const char *name = NULL;
		unsigned fsw = 0, pass = 0, area[4] = { 0, 0, 0, 0 };
		int gmem = 0;
		double gus = -1, cus = -1;
		const int n = hakios_metal_cb_trace_draw(cb, 0, &name, &fsw, &pass, area, &gmem, &gus, &cus);

		for (int i = 0; i < n; i++) {
			if (i > 0 && hakios_metal_cb_trace_draw(cb, (unsigned)i, &name, &fsw, &pass, area, &gmem, &gus, &cus) < 0) break;
			hmt_buf_add(&r->tail, "D %llu %d pass=%d fsw=%u area=%u,%u,%u,%u gmem=%d cpu=%.1f gpu=%.1f %s\n", r->id, i,
				    pass == 0xffffffffu ? -1 : (int)pass, fsw, area[0], area[1], area[2], area[3], gmem, cus, gus,
				    name != NULL ? name : "?");
		}
	}
	hmt_gate(r);
}

/* (redfin hmv4) HM_TRACE=1: what the window server's hangs are made of, cheap enough to leave on.
 *   - every pipeline made: its ms, of them waiting for the compiler, stages compiled and read from the disk cache, the
 *     frame (command buffers committed so far) and the thread ("trace: pipeline ..."; a pipeline past 50 ms is said
 *     even without HM_TRACE)
 *   - every 10 s: the buffers' encode (made to committed), commit (the call) and GPU (committed to completed) ms,
 *     average and most; the pipelines made and their ms
 *   - a buffer past 100 ms from made to completed: "trace: HANG" and the last 20 events (buffers, pipelines, the
 *     specialiser, write-backs)
 *   - a buffer still open (made, not committed) past 100 ms: the thread that made it sampled every 25 ms, its frames
 *     ("trace: stall N ms: ...", at most 40 a stall): where the render thread is while nothing is committed
 *   - the ca_prof sampler (every thread every HM_CA_PROF_US, default 25000 us: top stacks every 400 looks, 10 s) when
 *     the boot-arg ca_prof= is absent; HM_CA_PROF_US=0 leaves it off */
int
hm_trace_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_TRACE");
		on = e != NULL && atoi(e) != 0;
	}
	return on;
}

#define HM_TR_RING 64
static struct {
	pthread_mutex_t lock;
	unsigned next;
	struct { double t; char what[160]; } ev[HM_TR_RING];
	double since;
	unsigned buffers, hangs, pipelines;
	double encSum, encMax, comSum, comMax, gpuSum, gpuMax, pipeMs, pipeMax;
	unsigned long long committed;
} hm_tr = { PTHREAD_MUTEX_INITIALIZER };
static volatile double hm_tr_open_at;           /* the oldest buffer made and not yet committed (0: none) */
static volatile mach_port_t hm_tr_open_thread;   /* ...the thread that made it */

void
hm_tr_event(const char *fmt, ...)
{
	va_list ap;

	if (!hm_trace_on()) return;
	pthread_mutex_lock(&hm_tr.lock);
	{
		typeof(hm_tr.ev[0]) *e = &hm_tr.ev[hm_tr.next++ % HM_TR_RING];

		e->t = hm_now();
		va_start(ap, fmt);
		vsnprintf(e->what, sizeof(e->what), fmt, ap);
		va_end(ap);
	}
	pthread_mutex_unlock(&hm_tr.lock);
}

static void
hm_tr_dump(const char *what, double ms)
{
	typeof(hm_tr.ev[0]) copy[20];
	unsigned n = 0, next;
	const double now = hm_now();

	pthread_mutex_lock(&hm_tr.lock);
	next = hm_tr.next;
	for (unsigned i = next >= 20 ? next - 20 : 0; i < next; i++) copy[n++] = hm_tr.ev[i % HM_TR_RING];
	hm_tr.hangs++;
	pthread_mutex_unlock(&hm_tr.lock);
	hm_print("trace: HANG %s %.0f ms (frame %llu); the last %u events:\n", what, ms, hm_tr.committed, n);
	for (unsigned i = 0; i < n; i++) hm_print("trace:   %7.1f ms ago: %s\n", (now - copy[i].t) * 1e3, copy[i].what);
}

unsigned long long hm_tr_frame(void) { return hm_tr.committed; }

/* (redfin hmv8) surfaces: textures over an IOSurface alive now; copies of a surface's rows (-hakiosShadow:'s refreshes) and
 * of them the ones made while the seed had not moved (HM_SHADOW_FRESH); the last buffer's numbers (display-off trace) */
volatile long hm_surf_live, hm_surf_live_max, hm_shadow_copies, hm_shadow_forced;
/* (redfin hmv12) HM_SHADOW_WAIT: refreshes that waited for the GPU, the microseconds, waits cut at HM_SHADOW_WAIT_MS,
 * write-backs deferred to a later writer */
volatile long hm_shadow_waits, hm_shadow_wait_us, hm_shadow_wait_cut, hm_shadow_wb_deferred, hm_shadow_fresh_put_off;
int
hm_shadow_wait(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_SHADOW_WAIT");

		on = e == NULL || e[0] != '0';
	}
	return on;
}
double
hm_shadow_wait_secs(void)
{
	static double secs = -1;

	if (secs < 0) {
		const char *e = getenv("HM_SHADOW_WAIT_MS");

		secs = (e != NULL && atoi(e) > 0 ? atoi(e) : 250) / 1e3;
	}
	return secs;
}
/* (redfin hmv10) commits held (sent later from the queue's serial queue: an event waited for, or one held before them)
 * and -waitUntilScheduled calls that waited for such a send (HM_SCHED_WAIT) */
volatile long hm_held_commits, hm_sched_waits;
double hm_tr_last_done, hm_tr_last_enc, hm_tr_last_gpu;
__thread double hm_tr_split_q, hm_tr_split_r;   /* (redfin hm-cache) the buffer being completed: queued, running (s) */
static int
hm_hang_exec_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_HANG_EXEC");
		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}
/* (redfin hmv8) HM_SHADOW_FRESH: 1 (default) a read-only copy of a surface's rows made again once a command buffer whatever
 * its seed; 0 only when the seed moved (as before) */
int
hm_shadow_fresh(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_SHADOW_FRESH");

		on = e == NULL || e[0] != '0';
	}
	return on;
}

/* a buffer's numbers at its completion (seconds) */
void
hm_tr_buffer(double encode, double commit, double gpu, double total)
{
	hm_tr_last_done = hm_now(), hm_tr_last_enc = encode, hm_tr_last_gpu = gpu;   /* (redfin hmv8) */

	if (!hm_trace_on()) return;
	char line[700] = "", line2[2000] = "";   /* (redfin hmv12) 800 -> 1200; (redfin hmyc) -> 1600; (redfin xrreuse) -> 2000 */
	hm_tr_event("buffer done: encode %.1f commit %.1f gpu %.1f ms", encode * 1e3, commit * 1e3, gpu * 1e3);
	pthread_mutex_lock(&hm_tr.lock);
	{
		const double now = hm_now();

		if (hm_tr.since == 0) hm_tr.since = now;
		hm_tr.buffers++;
		hm_tr.encSum += encode, hm_tr.comSum += commit, hm_tr.gpuSum += gpu;
		if (encode > hm_tr.encMax) hm_tr.encMax = encode;
		if (commit > hm_tr.comMax) hm_tr.comMax = commit;
		if (gpu > hm_tr.gpuMax) hm_tr.gpuMax = gpu;
		if (now - hm_tr.since >= 10.0) {
			const double b = hm_tr.buffers ? hm_tr.buffers : 1;
			static unsigned long long was[4];
			unsigned long long sp[4];
			int at;

			hakios_metal_pass_splits(sp);

			snprintf(line, sizeof(line), "trace: %.1f s: %u buffers (%.1f a s); encode %.2f ms avg %.1f most; commit %.2f avg %.1f most; "
				 "GPU %.2f avg %.1f most; %u pipelines made in %.0f ms (%.0f most); %u hangs past 100 ms",
				 now - hm_tr.since, hm_tr.buffers, hm_tr.buffers / (now - hm_tr.since), hm_tr.encSum / b * 1e3, hm_tr.encMax * 1e3,
				 hm_tr.comSum / b * 1e3, hm_tr.comMax * 1e3, hm_tr.gpuSum / b * 1e3, hm_tr.gpuMax * 1e3, hm_tr.pipelines, hm_tr.pipeMs,
				 hm_tr.pipeMax, hm_tr.hangs);
			at = (int)strlen(line);
			snprintf(line + at, sizeof(line) - (size_t)at, "; passes reopened on the same target: %llu by a Clear, %llu by state, %llu by GMEM, "
				 "%llu after a copy/dispatch/clear between", sp[0] - was[0], sp[1] - was[1], sp[2] - was[2], sp[3] - was[3]);
			memcpy(was, sp, sizeof(was));
			{   /* (redfin hmv8) the surfaces' line: live textures over IOSurfaces, copies a second, XR decodes and ring barriers */
				static unsigned long long xwas[10];
				static long cwas, fwas, hwas, wwas;
				unsigned long long xr[10];
				const double secs = now - hm_tr.since > 0 ? now - hm_tr.since : 1;
				const long copies = hm_shadow_copies, forced = hm_shadow_forced;

				hakios_metal_xr_stats(xr);
				snprintf(line2, sizeof(line2), "trace: surfaces: %ld textures over IOSurfaces live (%ld most); row copies %.1f a s (%ld made "
					 "with the seed unmoved: HM_SHADOW_FRESH); XR decodes %.1f a s (%llu of surfaces); ring barriers %llu, %.1f ms avg, "
					 "%llu timed out (HM_XR_SYNC)", hm_surf_live, hm_surf_live_max, (copies - cwas) / secs, forced - fwas,
					 (xr[0] - xwas[0]) / secs, xr[1] - xwas[1], xr[2] - xwas[2],
					 xr[2] - xwas[2] ? (double)(xr[3] - xwas[3]) / 1e3 / (double)(xr[2] - xwas[2]) : 0.0, xr[4] - xwas[4]);
				{   /* (redfin hmv10) */
					const int at2 = (int)strlen(line2);
					const long held = hm_held_commits, waits = hm_sched_waits;

					snprintf(line2 + at2, sizeof(line2) - (size_t)at2, "; XR decodes at commit %llu (HM_XR_LATE), checked %llu, changed after "
						 "decode %llu (HM_XR_CHECK); write-backs at completion %llu, %.1f ms avg (HM_XR_WB_SYNC); held commits %ld, "
						 "scheduled waits %ld (HM_SCHED_WAIT)", xr[5] - xwas[5], xr[6] - xwas[6], xr[7] - xwas[7], xr[8] - xwas[8],
						 xr[8] - xwas[8] ? (double)(xr[9] - xwas[9]) / 1e3 / (double)(xr[8] - xwas[8]) : 0.0, held - hwas, waits - wwas);
					hwas = held, wwas = waits;
				}
				{   /* (redfin hmv11) HM_XR_GPU */
					static unsigned long long gwas[6];
					unsigned long long g[6];
					const int at3 = (int)strlen(line2);

					hakios_metal_xr_gpu_stats(g);
					snprintf(line2 + at3, sizeof(line2) - (size_t)at3, "; XR GPU decodes %llu in %llu buffers, %.2f ms avg to encode, "
						 "%llu fell back to the processor, verified %llu (%llu differ) (HM_XR_GPU)", g[0] - gwas[0], g[1] - gwas[1],
						 g[1] - gwas[1] ? (double)(g[5] - gwas[5]) / 1e3 / (double)(g[1] - gwas[1]) : 0.0, g[2] - gwas[2], g[3] - gwas[3],
						 g[4] - gwas[4]);
					memcpy(gwas, g, sizeof(gwas));
				}
				{   /* (redfin xrreuse) HM_XR_REUSE */
					static unsigned long long rwas[6];
					unsigned long long r[6];
					const int atr = (int)strlen(line2);

					hakios_metal_xr_reuse_stats(r);
					snprintf(line2 + atr, sizeof(line2) - (size_t)atr, "; XR copies decoded %llu, reused %llu (no seed %llu, seed moved %llu, "
						 "rows changed %llu, forgotten %llu) (HM_XR_REUSE=%d)", r[0] - rwas[0], r[1] - rwas[1], r[2] - rwas[2], r[5] - rwas[5],
						 r[3] - rwas[3], r[4] - rwas[4], hakios_metal_xr_reuse_mode());
					memcpy(rwas, r, sizeof(rwas));
				}
				{   /* (redfin hmyc) HM_YCBCR=native */
					static unsigned long long ywas[8];
					unsigned long long y[8];
					const int aty = (int)strlen(line2);

					hakios_metal_ycbcr_stats(y);
					snprintf(line2 + aty, sizeof(line2) - (size_t)aty, "; YCbCr GPU decodes %llu in %llu buffers, %.2f ms avg to encode, "
						 "copies reused %llu, processor %llu, undecoded %llu, verified %llu (%llu differ) (HM_YCBCR)", y[0] - ywas[0],
						 y[1] - ywas[1], y[1] - ywas[1] ? (double)(y[5] - ywas[5]) / 1e3 / (double)(y[1] - ywas[1]) : 0.0, y[6] - ywas[6],
						 y[2] - ywas[2], y[7] - ywas[7], y[3] - ywas[3], y[4] - ywas[4]);
					memcpy(ywas, y, sizeof(ywas));
				}
				{   /* (redfin hmv12) HM_SHADOW_WAIT */
					static long swas, uwas, cutwas, dwas, pwas;
					const long sw = hm_shadow_waits, us = hm_shadow_wait_us, cut = hm_shadow_wait_cut, d = hm_shadow_wb_deferred,
						   po = hm_shadow_fresh_put_off;
					const int at4 = (int)strlen(line2);

					snprintf(line2 + at4, sizeof(line2) - (size_t)at4, "; copy refreshes that waited for the GPU %ld, %.1f ms avg, %ld cut "
						 "at the limit; write-backs deferred to a later writer %ld; unmoved-seed refreshes put off %ld (HM_SHADOW_WAIT)", sw - swas,
						 sw - swas ? (double)(us - uwas) / 1e3 / (double)(sw - swas) : 0.0, cut - cutwas, d - dwas, po - pwas);
					swas = sw, uwas = us, cutwas = cut, dwas = d, pwas = po;
				}
				memcpy(xwas, xr, sizeof(xwas));
				cwas = copies, fwas = forced;
			}
			hm_tr.since = now;
			hm_tr.buffers = hm_tr.pipelines = hm_tr.hangs = 0;
			hm_tr.encSum = hm_tr.encMax = hm_tr.comSum = hm_tr.comMax = hm_tr.gpuSum = hm_tr.gpuMax = hm_tr.pipeMs = hm_tr.pipeMax = 0;
		}
	}
	pthread_mutex_unlock(&hm_tr.lock);
	if (line[0]) hm_print("%s\n", line);
	if (line2[0]) hm_print("%s\n", line2);
	if (total > 0.1 && (!hm_hang_exec_on() || encode + commit + hm_tr_split_r > 0.1)) {   /* (redfin hm-cache) HM_HANG_EXEC */
		char what[200];

		snprintf(what, sizeof(what), "a buffer made to completed (encode %.0f, commit %.0f, GPU %.0f ms = queued %.0f + running %.0f):", encode * 1e3,
			 commit * 1e3, gpu * 1e3, hm_tr_split_q * 1e3, hm_tr_split_r * 1e3);
		hm_tr_dump(what, total * 1e3);
	}
}

/* (redfin hm-cache) helpers of the cache / compile-wait edits (bench/plugin.py):
 *   HM_COMPILE_LOG=1 (default with HM_PROF>=1): a pipeline whose stages were compiled or took 20 ms: "compile: pipeline
 *     LABEL: wall W ms, compiling C ms (CPU P ms; front end F, folding K), waited for the compiler X ms; N compiled, H
 *     cached (M memo, S seed)". Wall much above CPU = the thread waited for a core or a lock, not for the compiler.
 *   HM_SPEC_ASYNC=0 (default): a configuration of a denied/blamed uber shader not specialised before is specialised
 *     on the asking thread and the draw waits (the uber program itself must never draw: it hangs the GPU). 1: it is
 *     specialised on the specialiser's queue and the draw is left out until it is done (a layer missing for ~0.4 s,
 *     possibly kept in a cached offscreen texture: test before making it the default).
 *   HM_SPEC_QOS=1 (default): the specialiser's queue at user-initiated QoS, its compiles on the core's background
 *     compiler (HM_COMPILE_SPLIT), so a render thread that waits for one is not waiting behind a default-QoS queue. */
static int
hm_compile_log_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_COMPILE_LOG");
		on = e != NULL && e[0] ? atoi(e) != 0 : hm_prof_level() >= 1;
	}
	return on;
}

int
hm_spec_async(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_SPEC_ASYNC");
		on = e != NULL && atoi(e) != 0;
	}
	return on;
}

/* (redfin hm-int4) HM_SPEC_MASK: 1 (default) a configuration's key and specialisation without the bytes the fragment
 * never reads; 0 the whole buffer, as before */
int
hm_spec_mask_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_SPEC_MASK");
		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}

int
hm_spec_steal_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_SPEC_STEAL");
		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}

/* (redfin hm-int5) the mark of a configuration queued and not yet started (HM_SPEC_STEAL) */
id
hm_spec_queued(void)
{
	static id mark;
	static dispatch_once_t once;

	dispatch_once(&once, ^{ mark = [[NSObject alloc] init]; });
	return mark;
}

int
hm_spec_qos_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_SPEC_QOS");
		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}

/* the thread's compile figures: [0] wait ms [1] compile ms [2] hits [3] misses, then hakios_metal_compile_stats_more's
 * [4] CPU ms [5] front end ms [6] folding ms [7] memo hits [8] seed hits */
void
hm_compile_snap(double out[9])
{
	unsigned h = 0, m = 0;

	memset(out, 0, 9 * sizeof(double));
	hakios_metal_compile_stats(&out[0], &out[1], &h, &m);
	out[2] = h, out[3] = m;
	hakios_metal_compile_stats_more(out + 4, 5);
}

void
hm_compile_note(const char *what, double wallMs, const double a[9], const double b[9])
{
	if (!hm_compile_log_on() || (b[3] - a[3] == 0 && wallMs < 20)) return;
	hm_print("compile: %s: wall %.0f ms, compiling %.0f ms (CPU %.0f ms; front end %.0f, folding %.0f), waited for the compiler %.0f ms; "
		 "%.0f compiled, %.0f cached (%.0f memo, %.0f seed)\n", what, wallMs, b[1] - a[1], b[4] - a[4], b[5] - a[5], b[6] - a[6],
		 b[0] - a[0], b[3] - a[3], b[2] - a[2], b[7] - a[7], b[8] - a[8]);
}

/* how a specialisation's stage came: compiled, or read from the memo, a seed or the cache */
const char *
hm_compile_source(const double a[9], const double b[9])
{
	return b[3] > a[3] ? "compiled" : b[7] > a[7] ? "from the memo" : b[8] > a[8] ? "from a seed" : b[2] > a[2] ? "from the cache" : "?";
}

/* a pipeline made: its ms and what of them the compiler's (the thread's compile stats before and after) */
void
hm_tr_pipeline(NSString *label, double ms, double waitMs, double compileMs, unsigned compiled, unsigned cached)
{
	if (hmt_level() >= 1) {   /* (redfin hm-trace) */
		char what[200];

		snprintf(what, sizeof(what), "%s (%u compiled, %u cached, compiler wait %.0f ms)", label != nil ? [label UTF8String] : "(no label)",
			 compiled, cached, waitMs);
		hmt_event("pipeline-state", what, hmt_now() - (int64_t)(ms * 1e6), (int64_t)(ms * 1e6), 0);
	}
	char name[64] = "";
	const BOOL isMain = pthread_main_np() != 0;

	pthread_getname_np(pthread_self(), name, sizeof(name));
	if (hm_trace_on()) {
		pthread_mutex_lock(&hm_tr.lock);
		hm_tr.pipelines++;
		hm_tr.pipeMs += ms;
		if (ms > hm_tr.pipeMax) hm_tr.pipeMax = ms;
		pthread_mutex_unlock(&hm_tr.lock);
		hm_tr_event("pipeline %s: %.0f ms (wait %.0f, compile %.0f; %u compiled, %u cached) on %s", label != nil ? [label UTF8String] : "(no label)",
			    ms, waitMs, compileMs, compiled, cached, name[0] ? name : isMain ? "main" : "(unnamed)");
	}
	if (hm_trace_on() || ms > 50) {
		hm_print("trace: pipeline %s: %.0f ms (waited %.0f for the compiler, compiling %.0f; %u stages compiled, %u from the disk cache), "
			 "frame %llu, thread %s\n", label != nil ? [label UTF8String] : "(no label)", ms, waitMs, compileMs, compiled, cached,
			 hm_tr_frame(), name[0] ? name : isMain ? "main" : "(unnamed)");
	}
}

/* the stall sampler: the thread with a buffer open past 100 ms, its frames every 25 ms */
static void *
hm_tr_watch(__unused void *argument)
{
	double stallAt = 0;
	unsigned said = 0;

	pthread_setname_np("hakios.trace.watch");
	for (;;) {
		usleep(25000);
		const double opened = hm_tr_open_at;
		const mach_port_t t = hm_tr_open_thread;

		if (opened == 0 || t == MACH_PORT_NULL || hm_now() - opened < 0.1) {
			continue;
		}
		if (opened != stallAt) {
			stallAt = opened;
			said = 0;
		}
		if (said++ >= 40) continue;
		{
			arm_thread_state64_t st;
			mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
			uint64_t frames[12] = { 0 };
			unsigned depth = 0;
			char line[1400];
			int at;

			if (thread_suspend(t) != KERN_SUCCESS) continue;
			if (thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&st, &count) == KERN_SUCCESS) {
				uint64_t sp = arm_thread_state64_get_sp(st), fp = arm_thread_state64_get_fp(st), top = 0;
				pthread_t pt = pthread_from_mach_thread_np(t);

				if (pt != NULL) top = (uint64_t)(uintptr_t)pthread_get_stackaddr_np(pt);
				frames[depth++] = arm_thread_state64_get_pc(st);
				frames[depth++] = arm_thread_state64_get_lr(st);
				while (depth < 12 && top != 0 && fp >= sp && fp + 16 <= top && (fp & 15) == 0) {
					const uint64_t *record = (const uint64_t *)(uintptr_t)fp;

					frames[depth++] = record[1];
					if (record[0] <= fp) break;
					fp = record[0];
				}
			}
			thread_resume(t);
			at = snprintf(line, sizeof(line), "trace: stall %.0f ms (frame %llu):", (hm_now() - opened) * 1e3, hm_tr_frame());
			for (unsigned d = 0; d < depth && at < (int)sizeof(line) - 100; d++) {
				Dl_info where = { 0 };
				const char *image = "?", *slash;
				uint64_t a = frames[d] & 0x7fffffffffull, offset = a;   /* (the pointer's authentication bits off) */

				if (a == 0) continue;
				if (dladdr((void *)(uintptr_t)a, &where) != 0 && where.dli_fname != NULL) {
					image = (slash = strrchr(where.dli_fname, '/')) != NULL ? slash + 1 : where.dli_fname;
					offset -= (uint64_t)(uintptr_t)where.dli_fbase;
				}
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %s+0x%llx(%s)", image, (unsigned long long)offset,
					       where.dli_sname != NULL ? where.dli_sname : "?");
			}
			hm_print("%s\n", line);
		}
	}
	return NULL;
}

/* a buffer made (the thread that made it is the one the sampler looks at while it stays open) */
void
hm_tr_made(void)
{
	static dispatch_once_t once;

	if (!hm_trace_on()) return;
	dispatch_once(&once, ^{
		pthread_t watcher;
		pthread_create(&watcher, NULL, hm_tr_watch, NULL);
		hm_print("trace: HM_TRACE=1: pipelines, 10 s buffer summaries, hangs past 100 ms with their last 20 events, stalls sampled\n");
	});
	if (hm_tr_open_at == 0) {
		hm_tr_open_thread = pthread_mach_thread_np(pthread_self());
		hm_tr_open_at = hm_now();
	}
}

void
hm_tr_committed(double encode)
{
	if (!hm_trace_on()) return;
	hm_tr_open_at = 0;
	__atomic_add_fetch(&hm_tr.committed, 1, __ATOMIC_RELAXED);
	if (encode > 0.05) hm_tr_event("buffer committed after %.0f ms of encoding", encode * 1e3);
}


/* (redfin hmv5) HM_FAILLOG=1 (default): failed buffers and left-out work said (bench/plugin.py) */
static int
hm_faillog_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_FAILLOG");
		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}

static unsigned hm_failed_total, hm_skipped_total;

void
hm_fail_note(hakios_metal_cb *cb)
{
	const char *last = NULL;
	unsigned skipped;

	if (!hm_faillog_on() || cb == NULL) return;
	if (hakios_metal_cb_status(cb) == HAKIOS_METAL_ERROR) {
		const unsigned n = __atomic_add_fetch(&hm_failed_total, 1, __ATOMIC_RELAXED);

		if (n <= 20 || n % 100 == 0) {
			hm_print("trace: buffer failed (#%u, frame %llu): %s\n", n, hm_tr_frame(), hakios_metal_cb_error(cb));
		}
	}
	skipped = hakios_metal_cb_skipped(cb, &last);
	if (skipped != 0) {
		const unsigned n = __atomic_add_fetch(&hm_skipped_total, 1, __ATOMIC_RELAXED);

		if (n <= 20 || n % 100 == 0) {
			hm_print("trace: buffer left %u things out (#%u, frame %llu); the last: %s\n", skipped, n, hm_tr_frame(),
				 last != NULL ? last : "?");
		}
	}
}
