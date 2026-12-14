#import "HMPluginInternal.h"

/* ============================================================================================================
 * The device
 * ============================================================================================================ */

/* boot-arg metal_dump=refused (a diagnostic, beside metal_dump=FNV): the bitcode of each function in a pipeline the
 * compiler refused, into the log in hex, labelled, for the host's front end to take apart. What it prints is the
 * system's code: it stays in the log. metal_dump=refused:NAME[,NAME...] dumps those functions alone -- a process
 * refusing a dozen pipelines at once overruns the console ring, and a module with lines missing cannot be read back.
 * metal_dump=fn:NAME[,NAME...] dumps those functions when a pipeline is made of them though nothing was refused, with
 * the function constants they were specialised by: a pipeline that compiles and draws the wrong thing (VideoToolbox's
 * converter over the live wallpaper's frames) is read the same way. */
/* What a draw, dispatch or copy this device refuses does to its command buffer. Apple's driver validates nothing and runs
 * a frame whatever is wrong in it, so by default the refused piece of work is left out -- said, as every refusal is --
 * and the rest of the buffer runs: Resident Evil 4 has, every frame, one dispatch this does not serve yet, and failing
 * the buffer for it showed nothing at all. Boot-arg metal_strict ends the buffer in error instead, as the plug-in
 * always did: what to boot with to find the first refusal of a frame; and HAKIOS_METAL_STRICT=1 in a process's
 * environment, read at each command buffer, for the tests whose refusals are checked by the buffer's error. */
BOOL
hm_strict(void)
{
	static int strict = -1;
	const char *env = getenv("HAKIOS_METAL_STRICT");

	if (env != NULL) {
		return strcmp(env, "1") == 0;
	}
	if (strict < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		strict = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_strict") != NULL;
	}
	return strict != 0;
}

/*
 * CoreAnimation's shaders, chosen (hakios): this image is the iPhone X's, whose QuartzCore carries no default.metallib
 * of its functions -- only default.pipelinelib, a library of pipelines precompiled for Apple's GPU. Its "functions"
 * file holds every pipeline's functions all the same, as AIR: 451 single-function metallibs, the four uber shaders
 * (fixed_vert_lph_gen, fixed_vert_lph_spc, fixed_frag_lph_cpf, fixed_frag_lph_cph) each already specialised for one
 * set of CoreAnimation's constants, and pipelines.desc names them: its section 1 the label of each (in the order of the
 * functions file, "com.apple.coreanimation.frag.A2Xghfc"), its section 7 each pipeline's label with the labels of its
 * two functions. The window server is handed a default.metallib of one variant of each uber shader (ca_metallib=,
 * the kernel's inject.c); here, when a pipeline is made of one of them, the variant its label names is the one
 * compiled -- by the function's own label, or by the pipeline's (draw label -> vertex and fragment labels).
 */
#define HM_CA_PIPELINELIB "/System/Library/Frameworks/QuartzCore.framework/default.pipelinelib"
static NSData *hm_ca_functions;                 /* the functions file, mapped */
static NSMutableDictionary *hm_ca_variants;     /* function label -> NSData of its module (the 0x0B17C0DE wrapper) */
static NSMutableDictionary *hm_ca_pipelines;    /* draw label -> @[vertex label, fragment label] */
static NSMutableDictionary *hm_ca_frag_vert;    /* fragment label -> the vertex label every pipeline of it has */

static NSData *
hm_ca_module(const uint8_t *lib, size_t size)
{
	uint64_t funcs, bc;
	uint32_t entry;

	/* the one function's bitcode: the bitcode section at +0x48 plus the function's OFFT, MDSZ long */
	if (size < 0x58 || memcmp(lib, "MTLB", 4) != 0) {
		return nil;
	}
	memcpy(&funcs, lib + 0x18, 8);
	memcpy(&bc, lib + 0x48, 8);
	if (funcs + 8 > size) {
		return nil;
	}
	memcpy(&entry, lib + funcs + 4, 4);
	for (uint64_t q = funcs + 8, end = funcs + 4 + entry, offt = ~0ull, mdsz = 0; q + 6 <= end && q + 6 <= size;) {
		uint16_t len;

		if (memcmp(lib + q, "ENDT", 4) == 0) {
			break;
		}
		memcpy(&len, lib + q + 4, 2);
		if (memcmp(lib + q, "OFFT", 4) == 0 && len == 24 && q + 6 + 24 <= size) {
			memcpy(&offt, lib + q + 6 + 16, 8);
		} else if (memcmp(lib + q, "MDSZ", 4) == 0 && len == 8 && q + 6 + 8 <= size) {
			memcpy(&mdsz, lib + q + 6, 8);
		}
		q += 6 + len;
		if ((offt != ~0ull && mdsz != 0) && bc + offt + mdsz <= size) {
			return [NSData dataWithBytes:lib + bc + offt length:(NSUInteger)mdsz];
		}
	}
	return nil;
}

static void
hm_ca_load(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		NSData *desc = [NSData dataWithContentsOfFile:@HM_CA_PIPELINELIB "/pipelines.desc"];
		const uint8_t *d = [desc bytes], *f;
		size_t dn = [desc length], fn, at = 0;
		uint32_t sections, off[16], n;
		NSMutableArray *labels = [NSMutableArray array];

		hm_ca_functions = [[NSData alloc] initWithContentsOfFile:@HM_CA_PIPELINELIB "/functions"
								 options:NSDataReadingMappedIfSafe error:NULL];
		hm_ca_variants = [[NSMutableDictionary alloc] init];
		hm_ca_pipelines = [[NSMutableDictionary alloc] init];
		hm_ca_frag_vert = [[NSMutableDictionary alloc] init];
		if (desc == nil || hm_ca_functions == nil || dn < 8) {
			hm_print("CoreAnimation's pipeline library is not at " HM_CA_PIPELINELIB ": no variants to choose from\n");
			return;
		}
		memcpy(&sections, d, 4);
		if (sections > 16 || 4 + 4 * sections > dn) {
			return;
		}
		memcpy(off, d + 4, 4 * sections);
		/* section 1: the functions' labels, in the order of the functions file */
		if (sections > 7 && off[1] + 4 <= dn) {
			memcpy(&n, d + off[1], 4);
			for (uint32_t i = 0; i < n && off[1] + 8 + 4 * i <= dn; i++) {
				uint32_t r;

				memcpy(&r, d + off[1] + 4 + 4 * i, 4);
				if (off[1] + r + 16 < dn) {
					const char *label = (const char *)d + off[1] + r + 16;

					[labels addObject:[NSString stringWithUTF8String:strnlen(label, dn - off[1] - r - 16) < 200 ? label : ""]];
				}
			}
		}
		/* the functions file: the metallibs one after the other, in that order */
		f = [hm_ca_functions bytes];
		fn = [hm_ca_functions length];
		for (NSUInteger i = 0; i < [labels count]; i++) {
			const uint8_t *m = at < fn ? memmem(f + at, fn - at, "MTLB", 4) : NULL;
			uint64_t total;
			NSData *module;

			if (m == NULL || (size_t)(m - f) + 0x18 > fn) {
				break;
			}
			memcpy(&total, m + 0x10, 8);
			if ((size_t)(m - f) + total > fn) {
				break;
			}
			if ((module = hm_ca_module(m, (size_t)total)) != nil) {
				hm_ca_variants[labels[i]] = module;
			}
			at = (size_t)(m - f) + (size_t)total;
		}
		/* section 7: each pipeline's label with its functions' (draw, vert, frag), as strings in its entry */
		if (sections > 8 && off[7] + 4 <= dn) {
			memcpy(&n, d + off[7], 4);
			for (uint32_t i = 0; i < n && off[7] + 8 + 4 * i <= dn; i++) {
				uint32_t r, next = i + 1 < n ? 0 : off[8] - off[7];
				NSString *draw = nil, *vert = nil, *frag = nil;

				memcpy(&r, d + off[7] + 4 + 4 * i, 4);
				if (i + 1 < n) {
					memcpy(&next, d + off[7] + 4 + 4 * (i + 1), 4);
				}
				for (uint32_t q = r; q + 24 < next && off[7] + q + 24 < dn; q++) {
					const char *s = (const char *)d + off[7] + q;

					if (strncmp(s, "com.apple.coreanimation.", 24) != 0) {
						continue;
					}
					NSString *label = [NSString stringWithUTF8String:s];
					if ([label hasPrefix:@"com.apple.coreanimation.draw."]) draw = label;
					else if ([label hasPrefix:@"com.apple.coreanimation.vert."]) vert = label;
					else if ([label hasPrefix:@"com.apple.coreanimation.frag."]) frag = label;
					q += (uint32_t)strlen(s);
				}
				if (draw != nil && vert != nil) {
					hm_ca_pipelines[draw] = frag != nil ? @[vert, frag] : @[vert];
					if (frag != nil) hm_ca_frag_vert[frag] = vert;
				}
			}
		}
		hm_print("CoreAnimation's shaders: %lu labelled variants of its uber shaders, %lu pipelines (" HM_CA_PIPELINELIB ")\n",
			 (unsigned long)[hm_ca_variants count], (unsigned long)[hm_ca_pipelines count]);
	});
}

/*
 * The nearest variant to a fragment function the library does not have. CoreAnimation makes pipelines at run time that no
 * precompiled one is: TimgA2S1Xhf_Ixrg (an opaque image, for a compositing filter, the default wallpaper's head) or
 * TimgBdsoA2Xhfn_Isrc (darkenSourceOver, the status bar's legibility gradient). Compiled from the one variant the window server's
 * library holds, those drew something else altogether: the head nothing, the gradient solid white (4 November).
 * A label is T(what is sampled) B(the blend) A(the varyings) S(a second sampler) X(flags)_(the inputs): what is sampled, the blend
 * and the varyings must be the same, or it is another program. Then the fewest inputs changed, and a flag left out (a feature the
 * program did not ask for is not fed) before a flag added. What the letters mean is read from the labels, not from a document.
 */
static NSString *
hm_ca_nearest(NSString *frag)
{
	static NSMutableDictionary *told;
	static NSRegularExpression *form;
	static NSString *const prefix = @"com.apple.coreanimation.frag.";
	NSString *best = nil;
	NSInteger bestCost = NSIntegerMax;

	if (![frag hasPrefix:prefix]) {
		return nil;
	}
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		form = [[NSRegularExpression alloc] initWithPattern:@"^(T[a-z0-9]{3})?(B[a-z]{3})?(D[a-z]{2})?(A[0-9])(S[0-9])?(L[a-z]{2})?X([a-z]*)((?:_[A-Za-z0-9]+)*)$"
							    options:0 error:NULL];
		told = [[NSMutableDictionary alloc] init];
	});
	NSString *(^part)(NSTextCheckingResult *, NSUInteger, NSString *) = ^NSString *(NSTextCheckingResult *m, NSUInteger i, NSString *of) {
		NSRange r = [m rangeAtIndex:i];

		return r.location == NSNotFound ? @"" : [of substringWithRange:r];
	};
	NSString *want = [frag substringFromIndex:[prefix length]];
	NSTextCheckingResult *w = [form firstMatchInString:want options:0 range:NSMakeRange(0, [want length])];

	if (w == nil) {
		return nil;
	}
	for (NSString *candidate in hm_ca_frag_vert) {
		if (![candidate hasPrefix:prefix] || hm_ca_variants[candidate] == nil) {
			continue;
		}
		NSString *have = [candidate substringFromIndex:[prefix length]];
		NSTextCheckingResult *h = [form firstMatchInString:have options:0 range:NSMakeRange(0, [have length])];
		BOOL same = h != nil;
		NSInteger cost = 0;

		for (NSUInteger i = 1; same && i <= 6; i++) {
			same = [part(w, i, want) isEqualToString:part(h, i, have)];
		}
		if (!same) {
			continue;
		}
		NSString *wantFlags = part(w, 7, want), *haveFlags = part(h, 7, have);
		NSArray *wantIn = [part(w, 8, want) componentsSeparatedByString:@"_"], *haveIn = [part(h, 8, have) componentsSeparatedByString:@"_"];

		if ([wantIn count] != [haveIn count]) {
			continue;
		}
		for (NSUInteger i = 0; i < [wantIn count]; i++) {
			/* (an input that does more than was asked for last: IsrcN3Oc3mtc4 is a colour matrix, not a plain sample) */
			cost += [wantIn[i] isEqualToString:haveIn[i]] ? 0 : 100 + labs((long)[haveIn[i] length] - (long)[wantIn[i] length]);
		}
		for (NSUInteger i = 0; i < [wantFlags length]; i++) {
			cost += [haveFlags rangeOfString:[wantFlags substringWithRange:NSMakeRange(i, 1)]].location == NSNotFound ? 3 : 0;
		}
		for (NSUInteger i = 0; i < [haveFlags length]; i++) {
			cost += [wantFlags rangeOfString:[haveFlags substringWithRange:NSMakeRange(i, 1)]].location == NSNotFound ? 10 : 0;
		}
		if (cost < bestCost || (cost == bestCost && [candidate compare:best] == NSOrderedAscending)) {
			best = candidate;
			bestCost = cost;
		}
	}
	@synchronized (told) {
		if (told[frag] == nil) {
			told[frag] = @YES;
			hm_print("CoreAnimation's %s is not in the library: %s stands in for it\n", [want UTF8String],
				 best != nil ? [[best substringFromIndex:[prefix length]] UTF8String] : "nothing of the same kind");
		}
	}
	return best;
}

/* (redfin hmvar) How CoreAnimation's uber shaders are chosen (bench/plugin.py): HAKIOS_METAL_CA_PICK exact (default),
 * own or nearest; HAKIOS_METAL_CA_VARIANTS=1 = nearest, as before. What each pipeline got goes into one line per pipeline
 * (hm_ca_log_pipeline) and, for a draw refused later, beside the refusal (hm_ca_info_of). */
#define HM_QC_METALLIB "/System/Library/Frameworks/QuartzCore.framework/default.metallib"
__thread int hm_ca_force_nearest;          /* the one retry of a pipeline that would not link compiled whole */
__thread char hm_ca_pick_of[2][192];       /* this thread's last choice: [0] the fragment stage, [1] the vertex */
static NSMutableDictionary *hm_ca_program_info;   /* program -> "label: vs pick, fs pick" */

int
hm_ca_pick_mode(void)
{
	static int mode = -1;

	if (mode < 0) {
		const char *v = getenv("HAKIOS_METAL_CA_VARIANTS"), *p = getenv("HAKIOS_METAL_CA_PICK");
		const int qc = access(HM_QC_METALLIB, R_OK) == 0;
		int m = HM_CA_EXACT;

		if (v != NULL && v[0] == '1') {
			m = HM_CA_NEAREST;
		} else if (p != NULL && strcmp(p, "nearest") == 0) {
			m = HM_CA_NEAREST;
		} else if (p != NULL && strcmp(p, "own") == 0) {
			m = HM_CA_OWN;
		} else if (p != NULL && p[0] != '\0' && strcmp(p, "exact") != 0) {
			hm_print("HAKIOS_METAL_CA_PICK=%s is none of exact, own, nearest: exact\n", p);
		}
		if (m != HM_CA_NEAREST && !qc) {
			m = HM_CA_NEAREST;
		}
		hm_print("CoreAnimation's uber shaders: pick %s (HAKIOS_METAL_CA_PICK=%s, HAKIOS_METAL_CA_VARIANTS=%s, " HM_QC_METALLIB " %s)\n",
			 m == HM_CA_OWN ? "own (every one compiled from the function, with the constants QuartzCore specialised it by)" :
			 m == HM_CA_EXACT ? "exact (the library's variant where a label names it, else the function with its constants)" :
			 "nearest (the variant a label names, else the nearest one: upstream's label pick)",
			 p != NULL ? p : "unset", v != NULL ? v : "unset", qc ? "present" : "absent: exact and own need it");
		mode = m;
	}
	return mode;
}

static void
hm_ca_note(BOOL vertex, const char *how, NSString *chosen)
{
	NSString *c = [chosen hasPrefix:@"com.apple.coreanimation."] ? [chosen substringFromIndex:24] : chosen;

	snprintf(hm_ca_pick_of[vertex ? 1 : 0], sizeof(hm_ca_pick_of[0]), "%s%s%s", how, c != nil ? " " : "", c != nil ? [c UTF8String] : "");
}

static NSString *
hm_ca_constants_text(const hakios_metal_constant *c, unsigned n)
{
	NSMutableString *s = [NSMutableString stringWithFormat:@"%u", n];
	unsigned zero = 0;

	for (unsigned i = 0; i < n; i++) {
		if (c[i].bits == 0) zero++;
	}
	if (n != 0) {
		[s appendFormat:@" (%u zero;", zero];
		for (unsigned i = 0; i < n; i++) {
			if (c[i].bits != 0) [s appendFormat:@" %u=%llu", c[i].index, (unsigned long long)c[i].bits];
		}
		[s appendString:@")"];
	}
	return s;
}

const char *
hm_ca_info_of(const void *program)
{
	@synchronized ([NSMutableArray class]) {
		NSString *s = [hm_ca_program_info objectForKey:[NSValue valueWithPointer:program]];
		return s != nil ? [s UTF8String] : "no pipeline line";
	}
}

void
hm_ca_log_pipeline(id descriptor, id vs, id fs, const hakios_metal_constant *vc, unsigned vn, const hakios_metal_constant *fc,
		   unsigned fn, const void *program, const char *why, BOOL retried)
{
	static int quiet = -1;
	NSString *label = [descriptor label];
	const char *vp = hm_ca_pick_of[1][0] ? hm_ca_pick_of[1] : "function", *fp = hm_ca_pick_of[0][0] ? hm_ca_pick_of[0] : "function";

	if (quiet < 0) {
		const char *q = getenv("HAKIOS_METAL_CA_LOG");

		quiet = q != NULL && q[0] == '0';
	}
	if (program != NULL) {
		@synchronized ([NSMutableArray class]) {
			if (hm_ca_program_info == nil) hm_ca_program_info = [[NSMutableDictionary alloc] init];
			[hm_ca_program_info setObject:[NSString stringWithFormat:@"pipeline %@: vs %s, fs %s", label != nil ? label : @"(no label)", vp,
										fs != nil ? fp : "none"]
					       forKey:[NSValue valueWithPointer:program]];
		}
	}
	if (quiet) {
		return;
	}
	hm_print("CA pipeline %s: vs %s [%s] constants %s | fs %s [%s] constants %s | %s%s%s\n", label != nil ? [label UTF8String] : "(no label)",
		 [[vs name] UTF8String], vp, [hm_ca_constants_text(vc, vn) UTF8String], fs != nil ? [[fs name] UTF8String] : "none",
		 fs != nil ? fp : "-", [hm_ca_constants_text(fc, fn) UTF8String], program != NULL ? "ok" : "refused: ",
		 program != NULL ? "" : (why != NULL ? why : "?"), retried ? " (after a retry with the label pick)" : "");
}


/* (redfin hmv2) the core's one-time notices (a short constant binding padded, HM_CB_PAD) into this log */

/* (redfin hm-cache) HM_PREWARM=1 (default): the pre-warm is the stage cache's own. Each stage compiled into the
 * writable cache leaves a manifest beside it (core HM_CACHE_MANIFEST: src/NAME.src + bc/HASH.bc), so after
 * HAKIOS_METAL_CACHE_FORMAT or the Mesa changed -- or a stage was lost -- the stages this process compiled before
 * (CoreAnimation's pipelines and the specialisations of the denied uber shaders among them) are compiled again here, in
 * the background, before they are asked for. A stage already in the cache or a seed under this key is skipped without a
 * compile. The thread runs at utility QoS, on the core's background compiler (HM_COMPILE_SPLIT: the render thread never
 * waits for it), starts HM_PREWARM_DELAY s (default 60) after QuartzCore's library opened, and waits while frames are
 * being drawn (a buffer completed in the last 250 ms). (Before: QuartzCore's library's -pipelineNames, which answer
 * nothing on this device: "prewarm: done: 0 pipelines made" on every boot.) */
static int
hm_prewarm_on(void)
{
	const char *e = getenv("HM_PREWARM");
	return e == NULL || e[0] == 0 || atoi(e) != 0;
}

static int
hm_prewarm_busy(__unused void *ctx)
{
	return hm_now() - hm_tr_last_done < 0.25;
}

static void *
hm_prewarm_main(void *arg)
{
	const double delay = *(double *)arg;
	unsigned n[5] = { 0 };
	double a[9], b[9];

	free(arg);
	pthread_setname_np("hakios.prewarm");
	pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
	hakios_metal_compile_background(1);
	usleep((useconds_t)(delay * 1e6));
	hm_compile_snap(a);
	const double began = hm_now();
	hm_print("prewarm: the cache's manifests, stages missing under key \"%s\" compiled again, while no frame is drawn\n", hakios_metal_cache_key());
	__atomic_store_n(&hm_prewarm_active, 1, __ATOMIC_RELEASE);
	hakios_metal_cache_rewarm(hm_prewarm_busy, NULL, n);
	__atomic_store_n(&hm_prewarm_active, 0, __ATOMIC_RELEASE);
	hmt_prewarm_note(n);   /* (redfin hm-trace) */
	hm_compile_snap(b);
	hm_print("prewarm: done: %u manifests, %u present, %u made, %u failed, %u unreadable; %.0f s compiling (CPU %.0f s), %.0f s in all\n",
		 n[0], n[1], n[2], n[3], n[4], (b[1] - a[1]) / 1e3, (b[4] - a[4]) / 1e3, hm_now() - began);
	return NULL;
}

void
hm_prewarm_start(id library, NSString *path)
{
	static dispatch_once_t once;

	if (library == nil || !hm_prewarm_on() || [path rangeOfString:@"QuartzCore.framework"].location == NSNotFound) {
		return;
	}
	dispatch_once(&once, ^{
		const char *d = getenv("HM_PREWARM_DELAY");
		double *delay = malloc(sizeof(double));
		pthread_t th;
		pthread_attr_t attr;

		*delay = d != NULL && d[0] ? atof(d) : 60.0;
		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		pthread_attr_setstacksize(&attr, 4 << 20);   /* (the compiler's recursion over an uber shader) */
		if (pthread_create(&th, &attr, hm_prewarm_main, delay) != 0) free(delay);
		pthread_attr_destroy(&attr);
	});
}

/* (redfin hmv4) HM_XR10=0 (default): no extended-range 10-bit formats, as SweetMetal2 answers (NativeBridgeMetalFrontend.mm:
 * supportsExtendedXR10Formats 0, and 550/551 made BGRA8Unorm(_sRGB)). Asked nothing, _MTLDevice's answer let CoreAnimation
 * draw its snapshots and wide-colour layers into BGR10_XR targets (refused here until HM_XR_RT) and ask for
 * MTLPixelFormatRGB10A8_2P_XR10 (550) textures, which no table here has: the rotation's and the app switcher's snapshots
 * then showed what their surfaces held before, an old landscape frame or black. HM_XR10=1: the device's own answer. */
static int hm_xr10_layer_active = 0;

static int
hm_xr10_env_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_XR10");
		on = e != NULL && atoi(e) != 0;
	}
	return on;
}

int
hm_xr10_on(void)
{
	if (hm_xr10_env_on()) return 1;
	return __atomic_load_n(&hm_xr10_layer_active, __ATOMIC_ACQUIRE);
}

/* (GPU-41) QuartzCore has exactly two callers of -[MTLDevice supportsExtendedXR10Formats]:
 * CA::OGL::MetalContext::create_surface (compositor deep surfaces, which must stay NO in backboardd/SpringBoard)
 * and layer_private_check_pixel_format (called from -[CAMetalLayer setPixelFormat:], e.g. PencilKit requesting 550).
 * Note: m2shim sets HM_XR10=0 by default in every process to keep CA compositor surfaces on BGRA8, so we check
 * HM_XR10_LAYER=0 (not HM_XR10=0) as the opt-out here. Returning YES for -[CAMetalLayer setPixelFormat:] outside
 * backboardd prevents NSInvalidArgumentException aborts in Notes/Markup/Freeform while keeping backboardd on 90 Hz UBWC. */
BOOL
hm_xr10_allow_cametallayer(void)
{
	static int layerOpt = -1;
	if (layerOpt < 0) {
		const char *e = getenv("HM_XR10_LAYER");
		layerOpt = (e == NULL || e[0] == '\0' || atoi(e) != 0) ? 1 : 0;
	}
	if (!layerOpt) return NO;
	const char *prog = getprogname();
	if (prog != NULL && strcmp(prog, "backboardd") == 0) return NO;

	Class cls = objc_getClass("CAMetalLayer");
	IMP setFmt = cls != Nil ? class_getMethodImplementation(cls, @selector(setPixelFormat:)) : NULL;
	const uintptr_t base = (uintptr_t)setFmt & 0x0000ffffffffffffULL;

	void *frames[6];
	int n = backtrace(frames, 6);
	for (int i = 1; i < n; i++) {
		const uintptr_t pc = (uintptr_t)frames[i] & 0x0000ffffffffffffULL;
		BOOL match = (base != 0 && pc >= base && pc < base + 0x400);
		if (!match) {
			Dl_info info = { 0 };
			if (dladdr(frames[i], &info) != 0 && info.dli_sname != NULL &&
			    (strstr(info.dli_sname, "layer_private_check_pixel_format") != NULL ||
			     strstr(info.dli_sname, "CAMetalLayer setPixelFormat:") != NULL)) {
				match = YES;
			}
		}
		if (match) {
			__atomic_store_n(&hm_xr10_layer_active, 1, __ATOMIC_RELEASE);
			HM_ONCE("HM_XR10: -[CAMetalLayer setPixelFormat:] asked supportsExtendedXR10Formats -> YES (enabling 550/551 for %s)\n",
			        prog != NULL ? prog : "?");
			return YES;
		}
	}
	return NO;
}

MTLPixelFormat
hm_xr10_format(MTLPixelFormat f)
{
	if (hm_xr10_on() || (f != (MTLPixelFormat)550 && f != (MTLPixelFormat)551)) return f;
	{
		static int said;
		if (!said++) hm_print("HM_XR10=0: pixel format %lu (RGB10A8_2P_XR10) served as BGRA8Unorm%s, as SweetMetal2 does\n", (unsigned long)f, f == 551 ? "_sRGB" : "");
	}
	return f == (MTLPixelFormat)550 ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatBGRA8Unorm_sRGB;
}

/* (ws-hm-alib) HM_CA_B3A8: see bench/plugin.py */
uint64_t hmGpu16LastCommitStep = 0;
int
hm_ca_b3a8_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_CA_B3A8");
		on = e == NULL || e[0] == '\0' || atoi(e) != 0;   /* (GPU-36) default 1 */
	}
	return on;
}

BOOL
hm_b3a8_surface(IOSurfaceRef s)
{
	if (s == NULL) return NO;
	const OSType f = IOSurfaceGetPixelFormat(s);
	return f == 0x62336138u || f == 0x26623338u;   /* 'b3a8', '&b38' */
}

/* RA (a method's return address) is in QuartzCore's image */
BOOL
hm_caller_is_quartzcore(const void *ra)
{
	static const void *base;
	Dl_info info;

	if (ra == NULL || dladdr(ra, &info) == 0 || info.dli_fbase == NULL) return NO;
	if (base != NULL) return info.dli_fbase == base;
	if (info.dli_fname != NULL && strstr(info.dli_fname, "/QuartzCore.framework/QuartzCore") != NULL) {
		base = info.dli_fbase;
		return YES;
	}
	return NO;
}

hakios_metal_texture *
hm_new_iosurface_tex(hakios_metal_device *gpu, IOSurfaceRef surface, NSUInteger plane, MTLTextureDescriptor *d, MTLTextureUsage usage)
{
	const MTLPixelFormat f = [d pixelFormat];

	if (hm_ca_b3a8_on() && hm_b3a8_surface(surface) && plane == 0 && (f == (MTLPixelFormat)550 || f == (MTLPixelFormat)551)) {
		const uint8_t *b0 = IOSurfaceGetBaseAddress(surface);
		const uint8_t *p1 = IOSurfaceGetBaseAddressOfPlane(surface, 1);
		const uintptr_t start = b0 != NULL ? ((uintptr_t)b0 & ~(uintptr_t)4095) : 0;
		const uint64_t aoff = (b0 != NULL && p1 != NULL && (uintptr_t)p1 >= start) ? (uint64_t)((uintptr_t)p1 - start) : 0;
		const unsigned arow = (unsigned)IOSurfaceGetBytesPerRowOfPlane(surface, 1);

		return hakios_metal_texture_new_iosurface2(gpu, IOSurfaceGetID(surface), 0, (unsigned)f,
							   (unsigned)[d width], (unsigned)[d height], (unsigned)usage, aoff, arow);
	}
	return hakios_metal_texture_new_iosurface(gpu, IOSurfaceGetID(surface), (unsigned)plane, (unsigned)f,
						  (unsigned)[d width], (unsigned)[d height], (unsigned)usage);
}

MTLTextureDescriptor *
hm_xr10_descriptor(MTLTextureDescriptor *d)
{
	if (d == nil || hm_xr10_format([d pixelFormat]) == [d pixelFormat]) return d;
	d = [[d copy] autorelease];
	[d setPixelFormat:hm_xr10_format([d pixelFormat])];
	return d;
}

/* (redfin hmv4) HM_ROTFIX=1 (default): a turned framebuffer (a landscape texture over the portrait display surface, drawn
 * into a texture of its own and turned into the surface at commit) loads what the SURFACE holds when the surface was
 * written since that texture last turned into it. Before, its own texture kept the last landscape frame it drew: after
 * a turn to portrait (passes straight into the surface) and back, or with another texture over the same surface, a pass
 * that loads (CoreAnimation redraws only what changed) put that old landscape frame back -- the stale landscape UI and
 * the Notes app flashing. Each IOSurface drawn into counts its writes here (hm_surface_gen). */
/* (DSP-15) HM_ROT_DIRECT=1 (default): rasterize rotated framebuffers straight into the upright IOSurface via
 * RenderPass::rotation (no separate landscape texture, commit turn copy, reverse turn, or pre-sampling flush).
 * HM_ROT_DIRECT=0 restores the DSP-14 turn-copy path for A/B and rollback. */
int
hm_rot_direct_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_ROT_DIRECT");
		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}

int
hm_rotfix_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_ROTFIX");
		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}

#define HM_SURF_GENS 512
static struct { uint32_t id, gen; } hm_surf_gens[HM_SURF_GENS];
static pthread_mutex_t hm_surf_gen_lock = PTHREAD_MUTEX_INITIALIZER;

/* the surface's write count, after BUMP more (a pass drew into it) */
uint32_t
hm_surface_gen(uint32_t id, uint32_t bump)
{
	uint32_t gen = 0;

	if (id == 0) return 0;
	pthread_mutex_lock(&hm_surf_gen_lock);
	for (unsigned i = id % HM_SURF_GENS, n = 0; n < HM_SURF_GENS; i = (i + 1) % HM_SURF_GENS, n++) {
		if (hm_surf_gens[i].id == id || hm_surf_gens[i].id == 0) {
			hm_surf_gens[i].id = id;
			gen = hm_surf_gens[i].gen += bump;
			break;
		}
		if (n == HM_SURF_GENS - 1) {   /* full: start again (a refresh too many is the cost) */
			memset(hm_surf_gens, 0, sizeof(hm_surf_gens));
			hm_surf_gens[id % HM_SURF_GENS].id = id;
			gen = hm_surf_gens[id % HM_SURF_GENS].gen = bump + 1;
		}
	}
	pthread_mutex_unlock(&hm_surf_gen_lock);
	return gen;
}

/* (redfin hmv7) Uber shaders that may not run as they are (bench/plugin.py). hmt7 (var6): every one of backboardd's GPU
 * resets (2 s with the CP inside the buffer, SP/HLSQ busy, VFD idle: a fragment shader that never ends) was a buffer
 * drawing fixed_vert_lph_gen+fixed_frag_lph_cpf, the 32064-word uber shader (the pipelinelib's frag.A2Xghfc), which
 * walks its configuration buffer's bytes at run time (62 loops whose trip counts are bytes of that buffer). The
 * specialised program (hakios_metal_program_specialize: the buffer's bytes folded in) has no such loop.
 *   HM_SPEC=2           every uber shader drawn only through the program specialised for the draw's configuration,
 *                       compiled on the spot the first time a configuration is seen (the draw waits, ~1 s), never as it is
 *   HM_DENY=a,b,...     pipelines whose CA line (draw label, picks, variant labels) holds one of the words: made with the
 *                       other pick (exact -> own, own -> nearest, nearest -> own), and an uber shader among them drawn
 *                       as HM_SPEC=2 draws it
 *   HM_HANG_BLAME=1     (default) a program in HM_HANG_BLAME_AFTER (default 2) hung buffers (the core's tally: only
 *                       programs of HM_HANG_BLAME_WORDS fragment words or more, default 1024) is from then on drawn as
 *                       HM_SPEC=2 draws it, or left out if it cannot be specialised; 0 = the tally is only logged
 * A draw that would have to run such a program as it is (no configuration to fold, the specialisation failed) is left
 * out and said (the first 20, then every 100th). */
static int
hm_v7_spec_wait_all(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_SPEC");

		on = e != NULL && atoi(e) == 2;
	}
	return on;
}

int
hm_v7_blame_after(void)   /* 0: HM_HANG_BLAME=0 */
{
	static int after = -1;

	if (after < 0) {
		const char *e = getenv("HM_HANG_BLAME"), *a = getenv("HM_HANG_BLAME_AFTER");

		after = e != NULL && e[0] != '\0' && atoi(e) == 0 ? 0 : (a != NULL && atoi(a) > 0 ? atoi(a) : 2);
		hm_print("HM_HANG_BLAME=%s: %s; HM_SPEC=%s; HM_DENY=%s\n", e != NULL ? e : "unset (1)",
			 after ? "a program in that many hung buffers is drawn only specialised from then on" : "hangs only counted",
			 getenv("HM_SPEC") != NULL ? getenv("HM_SPEC") : "unset", getenv("HM_DENY") != NULL ? getenv("HM_DENY") : "unset");
		if (after) hm_print("HM_HANG_BLAME_AFTER=%d\n", after);
	}
	return after;
}

/* (redfin hm-int4) HM_DENY_WORDS: the fragment size from which a kept uber shader is drawn only specialised (0: off) */
static unsigned
hm_deny_words(void)
{
	static int words = -1;

	if (words < 0) {
		const char *e = getenv("HM_DENY_WORDS");

		words = e != NULL && e[0] != '\0' ? atoi(e) : 24576;
		if (words < 0) words = 0;
	}
	return (unsigned)words;
}

/* YES when TEXT holds one of HM_DENY's comma-separated words */
static BOOL
hm_v7_denied_text(const char *text)
{
	const char *e = getenv("HM_DENY");

	if (e == NULL || e[0] == '\0' || text == NULL) return NO;
	while (*e != '\0') {
		const char *end = strchr(e, ',');
		const size_t n = end != NULL ? (size_t)(end - e) : strlen(e);
		char word[128];

		if (n > 0 && n < sizeof(word)) {
			memcpy(word, e, n);
			word[n] = '\0';
			if (strstr(text, word) != NULL) return YES;
		}
		if (end == NULL) break;
		e = end + 1;
	}
	return NO;
}

/* how PROGRAM (a pipeline's own) may be drawn: 0 as it is, 1 only through its specialisations; said once per program */
int
hm_v7_wait(hakios_metal_program *program)
{
	static NSMutableSet *said;
	const char *why = NULL;
	char text[96];
	const int after = hm_v7_blame_after();
	const unsigned hangs = after ? hakios_metal_program_hangs(program) : 0;

	if (hm_v7_spec_wait_all()) {
		why = "HM_SPEC=2";
	} else if (after && hangs >= (unsigned)after) {
		snprintf(text, sizeof(text), "HM_HANG_BLAME: in %u hung buffers", hangs);
		why = text;
	} else if (getenv("HM_DENY") != NULL && hm_v7_denied_text(hm_ca_info_of(program))) {
		why = "HM_DENY";
	} else if (hm_deny_words() != 0 && hakios_metal_program_stage_words(program, 1) >= hm_deny_words()) {
		snprintf(text, sizeof(text), "HM_DENY_WORDS (%u fragment words, at least %u)", hakios_metal_program_stage_words(program, 1),
			 hm_deny_words());   /* (redfin hm-int4) */
		why = text;
	}
	if (why == NULL) return 0;
	@synchronized ([NSMutableArray class]) {
		NSValue *key = [NSValue valueWithPointer:program];

		if (said == nil) said = [[NSMutableSet alloc] init];
		if (![said containsObject:key]) {
			[said addObject:key];
			hm_print("blame: %s (%p, %s): %s; from now on drawn only through programs specialised for its configuration\n",
				 hakios_metal_program_name(program), (void *)program, hm_ca_info_of(program), why);
		}
	}
	return 1;
}

void
hm_v7_left_out(hakios_metal_program *program, const char *why)
{
	static unsigned n;

	if (n++ < 20 || n % 100 == 0) {
		hm_print("blame: a draw of %s left out (%u so far): %s\n", hakios_metal_program_name(program), n, why);
	}
}

/* The module to compile for FUNCTION (of the pipeline labelled PIPELINE, vertex stage or not): its variant when
 * CoreAnimation's labels name one, else what the function itself has. */
NSData *
hm_bitcode_for(id function, NSString *pipeline, BOOL vertex)
{
	static unsigned said;
	NSString *name = [function respondsToSelector:@selector(name)] ? [function name] : nil, *label = nil, *chosen = nil;
	NSData *own = ((NSData *(*)(id, SEL))objc_msgSend)(function, sel_getUid("bitcodeData")), *variant = nil;

	if (name != nil && [name hasPrefix:@"edr_scale_"]) {
		/* the stand-in at compile time too: the window server gets edr_scale by a road the library hooks do not see,
		 * and the later CoreAnimation's reads buffers iOS 16.5's never binds (see hm_stand_ins) */
		static NSData *copies[2];
		static dispatch_once_t once;
		const int lpf = [name hasSuffix:@"_lpf"];

		dispatch_once(&once, ^{
			id<MTLDevice> device = [function respondsToSelector:@selector(device)] ? [function device] : nil;

			if (device == nil) device = MTLCreateSystemDefaultDevice();   /* (the function's own answered nil) */
			NSError *e = nil;
			id lib = [device newLibraryWithURL:[NSURL fileURLWithPath:@"/redwood/share/ca-share/QuartzCore-default.metallib"]
						     error:&e];
			hm_print("inplace_copy for edr_scale: device %s, library %s%s\n", device ? "yes" : "nil", lib ? "opened" : "not opened: ",
				 lib ? "" : [[e description] UTF8String]);
			for (int i = 0; i < 2 && lib != nil; i++) {
				id f = [lib newFunctionWithName:i ? @"inplace_copy_lpf" : @"inplace_copy_lph"];

				if (f != nil && [f respondsToSelector:sel_getUid("bitcodeData")]) {
					copies[i] = [((NSData *(*)(id, SEL))objc_msgSend)(f, sel_getUid("bitcodeData")) retain];
				}
				[f release];
			}
			[lib release];
		});
		static unsigned told;
		if (told++ < 3 || (told & (told - 1)) == 0) {
			hm_print("CoreAnimation's %s: %s (%u times)\n", [name UTF8String], copies[lpf] != nil ?
				 "compiled as inplace_copy, the source as it is" : "no inplace_copy to stand in, its own module", told);
		}
		if (copies[lpf] != nil) {
			return copies[lpf];
		}
		return own;
	}
	if (name == nil || ![name hasPrefix:@"fixed_"]) {
		return own;
	}
	{   /* (redfin hmvar) HAKIOS_METAL_CA_PICK: exact (default), own, nearest (= HAKIOS_METAL_CA_VARIANTS=1, upstream's pick) */
		int mode = hm_ca_force_nearest ? HM_CA_NEAREST : hm_ca_pick_mode();
		const char *how = NULL;

		/* (redfin hmv7) HM_DENY: a pipeline whose label holds one of its words gets the other pick */
		if (pipeline != nil && hm_v7_denied_text([pipeline UTF8String])) {
			const int was = mode;

			mode = mode == HM_CA_EXACT ? HM_CA_OWN : mode == HM_CA_OWN ? HM_CA_NEAREST : HM_CA_OWN;
			if (mode == HM_CA_OWN && own == nil) mode = HM_CA_NEAREST;
			hm_print("HM_DENY: pipeline %s (%s): pick %s instead of %s\n", [pipeline UTF8String], [name UTF8String],
				 mode == HM_CA_OWN ? "own" : "nearest", was == HM_CA_EXACT ? "exact" : was == HM_CA_OWN ? "own" : "nearest");
		}

		if (mode == HM_CA_OWN && own != nil) {
			hm_ca_note(vertex, "own", nil);
			return own;
		}
		hm_ca_load();
		if ([function respondsToSelector:@selector(label)]) {
			label = [function label];
		}
		if (label != nil && (variant = hm_ca_variants[label]) != nil) {
			chosen = label;
			how = "exact-function";
		} else if (pipeline != nil && hm_ca_pipelines[pipeline] != nil) {
			NSArray *pair = hm_ca_pipelines[pipeline];

			chosen = vertex ? pair[0] : ([pair count] > 1 ? pair[1] : nil);
			variant = chosen != nil ? hm_ca_variants[chosen] : nil;
			how = "exact-pipeline";
		} else if (mode == HM_CA_EXACT && own != nil) {
			how = "own";   /* a pipeline the library does not name: the function itself, with its constants */
		} else if (pipeline != nil && [pipeline hasPrefix:@"com.apple.coreanimation.draw."]) {
			/* a pipeline CoreAnimation makes at run time, which the library does not name: its fragment function is the
			 * spec after the first '_' (so in all 986 the library names) and its vertex one the one every pipeline of that
			 * fragment function has (one each, in all 444) -- picked apart, a pipeline got the wrong vertex variant and
			 * the link refused it ("reads varying slot 33, which the vertex stage does not write"), and CoreAnimation
			 * aborted the window server */
			NSString *spec = [pipeline substringFromIndex:[@"com.apple.coreanimation.draw." length]];
			NSRange under = [spec rangeOfString:@"_"];
			NSString *frag = under.location != NSNotFound ?
				[@"com.apple.coreanimation.frag." stringByAppendingString:[spec substringFromIndex:NSMaxRange(under)]] : nil;
			NSString *asked = frag;

			if (frag != nil && hm_ca_variants[frag] == nil) {
				frag = hm_ca_nearest(frag);
			}
			chosen = frag == nil ? nil : (vertex ? hm_ca_frag_vert[frag] : frag);
			variant = chosen != nil ? hm_ca_variants[chosen] : nil;
			how = frag != nil && ![frag isEqualToString:asked] ? (vertex ? "vert-of-nearest" : "nearest") :
			      (vertex ? "vert-of-frag" : "frag-label");
		}
		if (variant == nil && (how == NULL || strcmp(how, "own") != 0)) {
			how = "own (no variant)";
		}
		hm_ca_note(vertex, how, variant != nil ? chosen : nil);
		if ((variant == nil && strcmp(how, "own") != 0) || (mode == HM_CA_NEAREST && said++ < 40)) {
			hm_print("CoreAnimation's %s (label %s, pipeline %s): %s%s\n", [name UTF8String], label ? [label UTF8String] : "none",
				 pipeline ? [pipeline UTF8String] : "none", variant ? "the variant " : "no variant: its own module",
				 variant ? [chosen UTF8String] : "");
		}
		return variant != nil ? variant : own;
	}
}

/* The same choice for UniXNU's Metal on Vulkan (metal_m2v=1), whose functions are its own objects: by the function's name,
 * its label and the pipeline's (native_bridge_metal_variant_hook, NativeBridgeMetalFrontend.mm: variantFunction()). */
const void *
hm_m2v_variant(const char *name, const char *label, const char *pipeline, int vertex, size_t *length)
{
	static unsigned said;
	NSString *chosen = nil;
	NSData *variant = nil;

	if (name == NULL || strncmp(name, "fixed_", 6) != 0) {
		return NULL;
	}
	hm_ca_load();
	NSString *flabel = label ? @(label) : nil, *plabel = pipeline ? @(pipeline) : nil;
	if (flabel != nil && (variant = hm_ca_variants[flabel]) != nil) {
		chosen = flabel;
	} else if (plabel != nil && hm_ca_pipelines[plabel] != nil) {
		NSArray *pair = hm_ca_pipelines[plabel];

		chosen = vertex ? pair[0] : ([pair count] > 1 ? pair[1] : nil);
		variant = chosen != nil ? hm_ca_variants[chosen] : nil;
	} else if (plabel != nil && [plabel hasPrefix:@"com.apple.coreanimation.draw."]) {
		NSString *spec = [plabel substringFromIndex:[@"com.apple.coreanimation.draw." length]];
		NSRange under = [spec rangeOfString:@"_"];
		NSString *frag = under.location != NSNotFound ?
			[@"com.apple.coreanimation.frag." stringByAppendingString:[spec substringFromIndex:NSMaxRange(under)]] : nil;

		if (frag != nil && hm_ca_variants[frag] == nil) {
			frag = hm_ca_nearest(frag);
		}
		chosen = frag == nil ? nil : (vertex ? hm_ca_frag_vert[frag] : frag);
		variant = chosen != nil ? hm_ca_variants[chosen] : nil;
	}
	if (said++ < 20) {
		hm_print("metal2vulkan: CoreAnimation's %s (label %s, pipeline %s): %s%s\n", name, label ? label : "none",
			 pipeline ? pipeline : "none", variant ? "the variant " : "no variant", variant ? [chosen UTF8String] : "");
	}
	if (variant == nil) {
		return NULL;
	}
	*length = [variant length];
	return [variant bytes];         /* (the dictionary keeps it for good) */
}

void
hm_dump_function(const char *label, id function, const char *key, const hakios_metal_constant *constants, unsigned count)
{
	char args[1024] = {0};
	size_t size = sizeof(args) - 1;
	const char *at;

	if (function == nil || sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (at = strstr(args, key)) == NULL ||
	    ![function respondsToSelector:sel_getUid("bitcodeData")]) {
		return;
	}
	at += strlen(key);
	if (*at == ':') {
		const char *name = [[function name] UTF8String];
		bool listed = false;

		for (const char *p = at + 1; name != NULL && *p != '\0' && *p != ' ' && !listed; p += strcspn(p, ", ") + (p[strcspn(p, ", ")] == ',')) {
			size_t len = strcspn(p, ", ");

			listed = strlen(name) == len && strncmp(p, name, len) == 0;
		}
		if (!listed) {
			return;
		}
	}
	NSData *air = hm_bitcode_for(function, nil, NO);
	const uint8_t *b = (const uint8_t *)[air bytes];

	for (NSUInteger o = 0; o < [air length]; o += 64) {
		char line[160];
		size_t n = 0;

		for (NSUInteger i = o; i < o + 64 && i < [air length]; i++) n += (size_t)snprintf(line + n, sizeof(line) - n, "%02x", b[i]);
		hm_print("dump refused-%s %s %06lx %s\n", label, [[function name] UTF8String], (unsigned long)o, line);
	}
	for (unsigned i = 0; i < count; i++) {
		hm_print("dump constant-%s %s %u %#llx\n", label, [[function name] UTF8String], constants[i].index,
			 (unsigned long long)constants[i].bits);
	}
}

void
hm_dump_refused(const char *label, id function)
{
	hm_dump_function(label, function, "metal_dump=refused", NULL, 0);
}

