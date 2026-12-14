#import "HMPluginInternal.h"

@implementation HakiosMetalDevice

/* Declared at +load because Metal loads this bundle and is therefore already in the process; -initWithAcceleratorPort:
 * declares it again for a process that loaded the bundle by hand before asking Metal anything. */
static void
hm_ensure_spi(Class cls)
{
	hm_adopt(cls, objc_getProtocol("MTLDeviceSPI"), "MTLDeviceSPI");
}

+ (void)load
{
	hm_ensure_spi(self);
}

HM_REFUSES_OUT_LOUD

/* An argument encoder for buffer INDEX of FUNCTION, from what the function's AIR says the set holds; nil, said, when it has
 * no set there or the front end refused it. */
static id
hm_function_argument_encoder(id function, NSUInteger index)
{
	NSData *air = hm_bitcode_for(function, nil, NO);
	NSString *name = [(id<MTLFunction>)function name];
	unsigned *ids, *offsets;
	int n;

	n = air != nil ? hakios_metal_argument_buffer_layout([air bytes], [air length], (unsigned)index, NULL, NULL, 0) : -1;
	if (n <= 0) {
		hm_print("refused: an argument encoder for buffer %lu of %s: %s; it returns nil\n", (unsigned long)index,
			 name != nil ? [name UTF8String] : "a function", air != nil ? hakios_metal_error() : "no bitcodeData");
		return nil;
	}
	ids = calloc((size_t)n, sizeof(unsigned));
	offsets = calloc((size_t)n, sizeof(unsigned));
	{
		const int filled = hakios_metal_argument_buffer_layout([air bytes], [air length], (unsigned)index, ids, offsets, (unsigned)n);

		if (filled != n) {
			hm_print("refused: an argument encoder for buffer %lu of %s: its layout read %d members, then %d: %s; it returns nil\n",
				 (unsigned long)index, name != nil ? [name UTF8String] : "a function", n, filled, filled < 0 ? hakios_metal_error() : "");
			free(ids);
			free(offsets);
			return nil;
		}
	}
	id encoder = [[HakiosMetalArgumentEncoder alloc] initWithDevice:[(id<MTLFunction>)function device] ids:ids offsets:offsets
								     count:(NSUInteger)n];
	char source[96];

	snprintf(source, sizeof(source), "buffer %lu of %s", (unsigned long)index, name != nil ? [name UTF8String] : "a function");
	[encoder hakiosSetSource:source];
	free(ids);
	free(offsets);
	return encoder;
}

/*
 * MTLFunction's -newArgumentEncoderWithBufferIndex: (and its reflection: form), for functions of this device. Metal's
 * own builds the encoder from the reflection Apple's GPU compiler writes beside a function; no function here has any,
 * so for every index it asserts "bufferIndex 0 does not identify an argument buffer" and aborts the process -- which
 * is how Resident Evil 4 ended, before its first frame. The class's two methods are wrapped once: a function whose
 * device is this one gets an encoder laid out by the metadata, any other the original's answer.
 */
static void
hm_functions_encode_from_metadata(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		Class c = objc_getClass("_MTLFunction");
		SEL plain = sel_getUid("newArgumentEncoderWithBufferIndex:");
		SEL reflected = sel_getUid("newArgumentEncoderWithBufferIndex:reflection:");
		Method m;

		if (c == Nil) {
			hm_print("no _MTLFunction class: argument encoders from functions stay Metal's own\n");
			return;
		}
		if ((m = class_getInstanceMethod(c, plain)) != NULL) {
			id (*original)(id, SEL, NSUInteger) = (id (*)(id, SEL, NSUInteger))method_getImplementation(m);
			method_setImplementation(m, imp_implementationWithBlock(^id(id self, NSUInteger index) {
				if (![[(id<MTLFunction>)self device] isKindOfClass:[HakiosMetalDevice class]]) return original(self, plain, index);
				return hm_function_argument_encoder(self, index);
			}));
		}
		if ((m = class_getInstanceMethod(c, reflected)) != NULL) {
			id (*original)(id, SEL, NSUInteger, id *) = (id (*)(id, SEL, NSUInteger, id *))method_getImplementation(m);
			method_setImplementation(m, imp_implementationWithBlock(^id(id self, NSUInteger index, id *reflection) {
				if (![[(id<MTLFunction>)self device] isKindOfClass:[HakiosMetalDevice class]]) {
					return original(self, reflected, index, reflection);
				}
				if (reflection != NULL) *reflection = nil;   /* no reflection here: the encoder is the whole answer */
				return hm_function_argument_encoder(self, index);
			}));
		}
	});
}

/*
 * Functions CoreAnimation of iOS 16.5 asks its library for that the library given it (QuartzCore-default.metallib:
 * this image's uber shaders and a later CoreAnimation's other functions) does not have under that name, each answered
 * with the nearest one it has: luma_boost (a picture's luminance raised) by inplace_copy, the picture as it is -- both
 * read only the source at texture 3 beside std_vert1 (Metal's reflection on a Mac); edr_scale, tried first, reads
 * buffers 5 and 7 that CoreAnimation binds for neither, and its draws were refused. A function asked for that the
 * library has is never touched. (hakios)
 */
static const char *const hm_stand_ins[][3] = {
	/* asked for, given instead, "always" when the library's own is the wrong one (not just missing) */
	{ "luma_boost_lph", "inplace_copy_lph", "" },
	{ "luma_boost_lpf", "inplace_copy_lpf", "" },
	/* the later CoreAnimation's edr_scale reads buffers 5 and 7 and texture 9; iOS 16.5's binds three fragment
	 * buffers and its source at 3, and 3 259 of its draws were refused in one run (logs/163451-run.log) */
	{ "edr_scale_lph", "inplace_copy_lph", "" },
	{ "edr_scale_lpf", "inplace_copy_lpf", "" },
};
static id (*hm_orig_fn_name)(id, SEL, NSString *);
static id (*hm_orig_fn_constants)(id, SEL, NSString *, MTLFunctionConstantValues *, NSError **);

static NSString *
hm_stand_in(NSString *name, BOOL found)
{
	for (size_t i = 0; name != nil && i < sizeof(hm_stand_ins) / sizeof(hm_stand_ins[0]); i++) {
		if (strcmp([name UTF8String], hm_stand_ins[i][0]) == 0 && (!found || hm_stand_ins[i][2][0] != 0)) {
			return [NSString stringWithUTF8String:hm_stand_ins[i][1]];
		}
	}
	return nil;
}

static id
hm_fn_name(id self, SEL sel, NSString *name)
{
	id f = hm_orig_fn_name(self, sel, name);
	NSString *other = hm_stand_in(name, f != nil);

	if (other != nil) {
		[f release];
		f = hm_orig_fn_name(self, sel, other);
	}
	if (other != nil && f != nil) {
		HM_ONCE("the library has no %s: %s stands in for it\n", [name UTF8String], [other UTF8String]);
	}
	return f;
}

static id
hm_fn_constants(id self, SEL sel, NSString *name, MTLFunctionConstantValues *values, NSError **error)
{
	id f = hm_orig_fn_constants(self, sel, name, values, error);
	NSString *other = hm_stand_in(name, f != nil);

	if (other != nil) {
		[f release];
		f = hm_orig_fn_constants(self, sel, other, values, error);
	}
	if (other != nil && f != nil) {
		if (error != NULL) *error = nil;
		HM_ONCE("the library has no %s: %s stands in for it (with constants)\n", [name UTF8String], [other UTF8String]);
	}
	return f;
}

static void
hm_library_stand_ins(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		Class library = NSClassFromString(@"_MTLLibrary");
		Method a = library ? class_getInstanceMethod(library, @selector(newFunctionWithName:)) : NULL;
		Method b = library ? class_getInstanceMethod(library, @selector(newFunctionWithName:constantValues:error:)) : NULL;

		if (a != NULL) hm_orig_fn_name = (id (*)(id, SEL, NSString *))method_setImplementation(a, (IMP)hm_fn_name);
		if (b != NULL) hm_orig_fn_constants = (id (*)(id, SEL, NSString *, MTLFunctionConstantValues *, NSError **))
			method_setImplementation(b, (IMP)hm_fn_constants);
	});
}

/*
 * (hakios) boot-arg ca_prof=US, the window server: every US microseconds every thread of the process is looked at
 * -- running or waiting -- and its stack taken (the program counter, the link register, the frame chain); every
 * CA_PROF_DUMP looks the most frequent stacks of each named thread go to the log as "ca-prof: THREAD N%: ...", with
 * the image and offset of each address. Where CoreAnimation's render loop waits on the Metal road is what this is for.
 */
#define CA_PROF_SLOTS   4096
#define CA_PROF_DUMP    400
#define CA_PROF_DEPTH   10
static unsigned ca_prof_us;
static struct {
	char name[32];
	uint64_t stack[CA_PROF_DEPTH];
	unsigned count;
} ca_prof_table[CA_PROF_SLOTS];

static int
ca_prof_order(const void *a, const void *b)
{
	const typeof(ca_prof_table[0]) *x = a, *y = b;
	int byname = strcmp(x->name, y->name);

	return byname != 0 ? byname : (int)y->count - (int)x->count;
}

static void *
ca_prof_main(__unused void *argument)
{
	unsigned looks = 0;
	thread_t self = mach_thread_self();

	for (;;) {
		thread_act_array_t threads;
		mach_msg_type_number_t n = 0;

		usleep(ca_prof_us);
		if (task_threads(mach_task_self(), &threads, &n) != KERN_SUCCESS) {
			continue;
		}
		looks++;
		for (mach_msg_type_number_t t = 0; t < n; t++) {
			thread_extended_info_data_t ext;
			mach_msg_type_number_t count = THREAD_EXTENDED_INFO_COUNT;
			arm_thread_state64_t state;
			mach_msg_type_number_t state_count = ARM_THREAD_STATE64_COUNT;
			uint64_t stack[CA_PROF_DEPTH] = { 0 }, hash = 0;

			if (threads[t] == self || thread_info(threads[t], THREAD_EXTENDED_INFO, (thread_info_t)&ext, &count) != KERN_SUCCESS ||
			    thread_suspend(threads[t]) != KERN_SUCCESS) {
				mach_port_deallocate(mach_task_self(), threads[t]);
				continue;
			}
			kern_return_t got = thread_get_state(threads[t], ARM_THREAD_STATE64, (thread_state_t)&state, &state_count);
			if (got == KERN_SUCCESS) {
				uint64_t sp = arm_thread_state64_get_sp(state), fp = arm_thread_state64_get_fp(state), top = 0;
				pthread_t pt = pthread_from_mach_thread_np(threads[t]);

				/* the frame chain is followed only within the thread's own stack (another thread's frame pointer
				 * read blindly faulted the window server: SIGSEGV, logs/155201-run.log) */
				if (pt != NULL) top = (uint64_t)(uintptr_t)pthread_get_stackaddr_np(pt);
				stack[0] = arm_thread_state64_get_pc(state);
				stack[1] = arm_thread_state64_get_lr(state);
				for (unsigned d = 2; d < CA_PROF_DEPTH && top != 0 && fp >= sp && fp + 16 <= top && (fp & 15) == 0; d++) {
					const uint64_t *record = (const uint64_t *)(uintptr_t)fp;

					stack[d] = record[1];
					if (record[0] <= fp) break;
					fp = record[0];
				}
			}
			thread_resume(threads[t]);
			mach_port_deallocate(mach_task_self(), threads[t]);
			if (got != KERN_SUCCESS) continue;
			for (unsigned d = 0; d < CA_PROF_DEPTH; d++) hash = (hash ^ stack[d]) * 0x9e3779b97f4a7c15ull;
			for (size_t c = 0; ext.pth_name[c] != 0; c++) hash = (hash ^ (uint8_t)ext.pth_name[c]) * 0x100000001b3ull;
			for (unsigned i = (unsigned)(hash >> 32) % CA_PROF_SLOTS, probes = 0; probes < CA_PROF_SLOTS; i = (i + 1) % CA_PROF_SLOTS, probes++) {
				if (ca_prof_table[i].count == 0 || (memcmp(ca_prof_table[i].stack, stack, sizeof(stack)) == 0 &&
				    strncmp(ca_prof_table[i].name, ext.pth_name, sizeof(ca_prof_table[i].name)) == 0)) {
					memcpy(ca_prof_table[i].stack, stack, sizeof(stack));
					strlcpy(ca_prof_table[i].name, ext.pth_name[0] ? ext.pth_name : "(unnamed)", sizeof(ca_prof_table[i].name));
					ca_prof_table[i].count++;
					break;
				}
			}
		}
		vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof(thread_t));
		if (looks < CA_PROF_DUMP) continue;
		qsort(ca_prof_table, CA_PROF_SLOTS, sizeof(ca_prof_table[0]), ca_prof_order);
		hm_print("ca-prof: %u looks at every thread\n", looks);
		for (unsigned i = 0, shown = 0; i < CA_PROF_SLOTS; i++) {
			char line[1400];
			int at;

			if (ca_prof_table[i].count == 0 || (i > 0 && strcmp(ca_prof_table[i].name, ca_prof_table[i - 1].name) == 0 && ++shown > 4)) continue;
			if (i == 0 || strcmp(ca_prof_table[i].name, ca_prof_table[i - 1].name) != 0) shown = 0;
			if (strstr(ca_prof_table[i].name, "render") == NULL && strstr(ca_prof_table[i].name, "coreanimation") == NULL &&
			    strstr(ca_prof_table[i].name, "hakios") == NULL && strcmp(ca_prof_table[i].name, "(unnamed)") != 0) continue;
			at = snprintf(line, sizeof(line), "ca-prof: %s %.0f%%:", ca_prof_table[i].name, 100.0 * ca_prof_table[i].count / looks);
			for (unsigned d = 0; d < CA_PROF_DEPTH && ca_prof_table[i].stack[d] != 0 && at < (int)sizeof(line) - 80; d++) {
				Dl_info where = { 0 };
				const char *image = "?", *slash;
				uint64_t offset = ca_prof_table[i].stack[d];

				if (dladdr((void *)(uintptr_t)offset, &where) != 0 && where.dli_fname != NULL) {
					image = (slash = strrchr(where.dli_fname, '/')) != NULL ? slash + 1 : where.dli_fname;
					offset -= (uint64_t)(uintptr_t)where.dli_fbase;
				}
				at += snprintf(line + at, sizeof(line) - (size_t)at, " %s+0x%llx(%s)", image, (unsigned long long)offset,
					       where.dli_sname != NULL ? where.dli_sname : "?");
			}
			hm_print("%s\n", line);
		}
		memset(ca_prof_table, 0, sizeof(ca_prof_table));
		looks = 0;
	}
	return NULL;
}

static void
ca_prof_start(void)
{
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;
		pthread_t sampler;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "ca_prof=")) != NULL) {
			ca_prof_us = (unsigned)atoi(at + 8);
		} else if (hm_trace_on()) {   /* (redfin hmv4) */
			const char *us = getenv("HM_CA_PROF_US");
			ca_prof_us = us != NULL && us[0] ? (unsigned)atoi(us) : 0;   /* (redfin hm-cache) was 25000: 79 % of the log, screen off too */
		} else {
			return;
		}
		if (ca_prof_us == 0) return;
		pthread_create(&sampler, NULL, ca_prof_main, NULL);
		hm_print("ca-prof: every thread looked at every %u us\n", ca_prof_us);
	});
}

/* UniXNU's Metal on Vulkan (NativeBridgeMetalFrontend.h), there when the bundle is linked with it (M2V=1) */
extern id native_bridge_metal_open(const char *loader, const char *cache, uint64_t registryID,
				   void (*missing)(const char *, const char *)) __attribute__((weak_import));
extern uint64_t native_bridge_metal_first_problem(char *out, size_t size) __attribute__((weak_import));
extern size_t native_bridge_metal_status(char *out, size_t size) __attribute__((weak_import));
extern size_t native_bridge_metal_formats(char *out, size_t size) __attribute__((weak_import));
extern const void *(*native_bridge_metal_variant_hook)(const char *, const char *, const char *, int, size_t *) __attribute__((weak_import));

static char hm_m2v_last_stderr[400];   /* the last line of Turnip's or the runtime's that said error, refused or warning */

static void
hm_m2v_missing(const char *class, const char *selector)
{
	hm_print("metal2vulkan: no -[%s %s]\n", class, selector);
}

static bool
hm_boot_arg_set(const char *what)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, what) != NULL;
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	/* (hakios) the window server alone is shown the device: every other client of this image's Metal (SpringBoard
	 * through SiriUICore, mediaserverd, ...) finds pipeline libraries made for Apple's GPUs with no default.metallib
	 * beside them and aborts, while without a device it takes the road it takes today. Boot-arg metal_all=1: all. */
	{
		static int all = -1;
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *name = getprogname();

		if (all < 0) {
			all = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_all=1") != NULL;
		}
		if (!all && getenv("HAKIOS_METAL_ALL") == NULL && (name == NULL || strcmp(name, "backboardd") != 0)) {   /* (redfin hmbench) */
			HM_ONCE("%s is not shown the device: the window server alone is (metal_all=1: every process)\n", name ? name : "?");
			return nil;     /* (not released: before -init, _MTLDevice's -dealloc reads what -init never set) */
		}
	}
	/* (hakios) metal_m2v=1: the device is UniXNU's Metal on Vulkan instead (AdrenoMetal's frontend over metal2vulkan
	 * over Turnip, tools/mk-m2v.sh; linked in by userland/build.sh M2V=1): its own objects, from the device down */
	if (native_bridge_metal_open != NULL && hm_boot_arg_set("metal_m2v=1")) {
		/* boot-arg tu_debug=FLAGS[,FLAGS]: Turnip's TU_DEBUG in the window server (sysmem, gmem, forcebin, ...) */
		{
			char args[1024] = "", value[64] = "";
			size_t size = sizeof(args) - 1;
			const char *at;

			if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "tu_debug=")) != NULL) {
				strlcpy(value, at + 9, sizeof(value));
				value[strcspn(value, " ")] = 0;
				setenv("TU_DEBUG", value, 1);
				hm_print("metal2vulkan: TU_DEBUG=%s\n", value);
			}
		}
		/* Turnip's and the runtime's own messages (stderr) into this log: the first 200 lines */
		{
			static int pipe_fds[2];

			hm_print("metal2vulkan: stderr into this log\n");    /* (hm_print_fd decided first: then kept aside from fd 2) */
			if (hm_print_fd == 2) {
				hm_print_fd = dup(2);
			}
			if (pipe(pipe_fds) == 0 && dup2(pipe_fds[1], 2) >= 0) {
				dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
					FILE *in = fdopen(pipe_fds[0], "r");
					char line[400];
					int lines = 0;

					while (in != NULL && fgets(line, sizeof(line), in) != NULL) {
						/* each distinct line once (digits aside), at most 120 of them */
						static uint32_t seen[512];
						static int distinct;
						uint32_t h = 2166136261u;
						for (const char *c = line; *c; c++) {
							if (*c < '0' || *c > '9') h = (h ^ (uint8_t)*c) * 16777619u;
						}
						bool fresh = true;
						for (int i = 0; i < distinct; i++) {
							if (seen[i] == h) { fresh = false; break; }
						}
						if (fresh && distinct < 512) seen[distinct++] = h;
						if (fresh && (lines++ < 40 || ((strstr(line, "metal2vulkan:") != NULL || strstr(line, "TU: ") != NULL) && distinct < 160))) {
							hm_print("stderr: %s", line);
						}
						if (strcasestr(line, "error") || strcasestr(line, "refus") || strcasestr(line, "warn")) {
							strlcpy(hm_m2v_last_stderr, line, sizeof(hm_m2v_last_stderr));
						}
					}
				});
			}
		}
		/* boot-arg m2v_utrace=1: Turnip's GPU trace of every render pass (u_trace) into a file, printed during the run */
		if (hm_boot_arg_set("m2v_utrace=1")) {
			setenv("MESA_GPU_TRACES", "print", 1);
			setenv("MESA_GPU_TRACEFILE", "/private/var/tmp/m2v-utrace.txt", 1);
		}
		if (&native_bridge_metal_variant_hook != NULL) {
			native_bridge_metal_variant_hook = hm_m2v_variant;
		}
		mkdir("/private/var/db/m2v", 0700);
		id device = native_bridge_metal_open("/redwood/lib/libvulkan_freedreno.dylib",
		    access("/private/var/db/m2v", W_OK) == 0 ? "/private/var/db/m2v" : "/private/var/tmp/m2v", 0, hm_m2v_missing);
		if (device != nil) {
			hm_print("device: %s (metal2vulkan over Turnip, class %s)\n", [[device name] UTF8String],
				 object_getClassName(device));
			/* QuartzCore's pipeline library opened as for hakios-metal's device (this class's method, onto the
			 * metal2vulkan device's class: it calls _MTLDevice's own, both devices' base): its pipelines then
			 * carry the labels whose variants hm_m2v_variant() finds. Its cache wants the device's target, which
			 * the frontend leaves to _MTLDevice (NULL): the name without spaces, as Metal names a device's. */
			{
				Class nb = object_getClass(device);
				SEL open = @selector(newPipelineLibraryWithFilePath:error:);
				Method ours = class_getInstanceMethod([self class], open);
				static struct MTLTargetDeviceArch target;
				static char name[64];

				snprintf(name, sizeof(name), "%s", [[[device name] stringByReplacingOccurrencesOfString:@" " withString:@""] UTF8String]);
				target.name = name;
				if (ours != NULL) {
					class_replaceMethod(nb, open, method_getImplementation(ours), method_getTypeEncoding(ours));
				}
				class_replaceMethod(nb, @selector(targetDeviceInfo),
				    imp_implementationWithBlock(^const struct MTLTargetDeviceArch *(id me) { (void)me; return &target; }), "^v16@0:8");
			}
			/* what it did, every 5 s: commits, passes, draws, refusals; the textures and the surfaces imported */
			dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
				for (;;) {
					char status[600] = "", formats[300] = "";
					sleep(5);
					native_bridge_metal_status(status, sizeof(status));
					native_bridge_metal_formats(formats, sizeof(formats));
					hm_print("metal2vulkan: %s | %s\n", status, formats);
					if (hm_m2v_last_stderr[0] != 0) {
						hm_print("metal2vulkan: last stderr: %s", hm_m2v_last_stderr);
					}
					/* the GPU trace (m2v_utrace=1): each kind of event since the last status, counted, at the 16th to the
					 * 34th status (the gestures), the 30 commonest */
					{
						static int tick;
						static long read_to;
						FILE *trace = fopen("/private/var/tmp/m2v-utrace.txt", "r");
						++tick;
						if (trace != NULL) {
							char line[400];
							NSCountedSet *kinds = (tick >= 16 && tick <= 34) ? [NSCountedSet set] : nil;
							fseek(trace, read_to, SEEK_SET);
							while (fgets(line, sizeof(line), trace) != NULL) {
								char *at = strstr(line, ": ");
								if (kinds == nil || at == NULL) continue;
								at += 2;
								at[strcspn(at, "\n")] = 0;
								if (strncmp(at, "end_", 4) == 0) continue;
								[kinds addObject:@(at)];
							}
							read_to = ftell(trace);
							fclose(trace);
							if ([kinds count] > 0) {
								NSArray *sorted = [[kinds allObjects] sortedArrayUsingComparator:^NSComparisonResult(id a, id b) {
									return [@([kinds countForObject:b]) compare:@([kinds countForObject:a])];
								}];
								for (NSUInteger i = 0; i < [sorted count] && i < 30; i++) {
									hm_print("utrace %d: %6lu %s\n", tick, (unsigned long)[kinds countForObject:sorted[i]],
										 [[sorted[i] substringToIndex:MIN([sorted[i] length], 200)] UTF8String]);
								}
							}
						}
					}
					/* the textures the runtime keeps a shadow image of, and why (its shadow.log): the first 40 */
					{
						static long read_to;
						static int told;
						FILE *log = fopen("/private/var/db/m2v/shadow.log", "r");
						char line[600];

						if (log == NULL) log = fopen("/private/var/tmp/m2v/shadow.log", "r");
						if (log != NULL) {
							fseek(log, read_to, SEEK_SET);
							while (told < 40 && fgets(line, sizeof(line), log) != NULL) {
								hm_print("metal2vulkan: shadow: %s", line);
								told++;
							}
							read_to = ftell(log);
							fclose(log);
						}
					}
				}
			});
			return [device retain];  /* (self not released: before -init, _MTLDevice's -dealloc reads what -init never set) */
		}
		char problem[256] = "";
		native_bridge_metal_first_problem(problem, sizeof(problem));
		hm_print("no metal2vulkan device (%s): hakios-metal's instead\n", problem);
	}
	hm_library_stand_ins();
	ca_prof_start();
	/* (hakios) the window server's compiled stages kept on disk (hakios-metal: compileStage's cache), so that a
	 * CoreAnimation shader compiled once is not compiled again by the next window server; and no listings.
	 * In /var/db, not /var/tmp: var_store (var_store=1 ufs_write=1) keeps /private/var across boots but leaves tmp
	 * out by design, so a cache in /var/tmp started empty at every boot and the first minute of every boot paid the
	 * 66 to 103 compiles again. A cache in the image (HM_CACHE_SEED, read-only, put there by
	 * tools/metal-cache-seed.sh from an earlier boot's) is looked in after it and never written. */
	/* (the skeleton makes HM_CACHE_DIR 1777, init.c from var.skel; an image without that line, or a process that may not
	 * write there, falls back on /var/tmp as before: a cache for this boot only is better than none) */
	mkdir(HM_CACHE_DIR, 01777);
	setenv("HAKIOS_METAL_CACHE", access(HM_CACHE_DIR, W_OK | X_OK) == 0 ? HM_CACHE_DIR : (mkdir("/var/tmp/hakios-metal-cache", 0755),
												 "/var/tmp/hakios-metal-cache"), 0);
	{
		struct stat st;

		if (stat(HM_CACHE_SEED, &st) == 0 && S_ISDIR(st.st_mode)) {
			setenv("HAKIOS_METAL_CACHE_SEED", HM_CACHE_SEED, 0);
		}
	}
	setenv("HAKIOS_METAL_LISTING", "0", 0);
	hm_ensure_spi([self class]);
	hm_functions_encode_from_metadata();
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_acceleratorService = port;
	if (port != IO_OBJECT_NULL) {
		IOObjectRetain(port);
	}
	/*
	 * No GPU, no device. hakios-metal opens the kernel's HakiosGPU client, which exists only when the kernel has
	 * started the Adreno (boot-arg gpu=1, firmware in fw/). Returning nil here makes Metal skip the service -- its
	 * MTLRegisterDevices does so silently, which is why the reason is printed first -- and every process then takes
	 * the software road it takes today. The alternative, a device that exists and refuses every buffer, was measured
	 * worse than none: it lets CoreAnimation choose the Metal road and abort on it.
	 */
	_gpu = hakios_metal_open();
	if (_gpu == NULL) {
		hm_print("no device: %s\n", hakios_metal_error());
		[self release];
		return nil;
	}
	/* Without this the device inherits _MTLDevice's own name, "Apple GPU": true of the code, false of the hardware.
	 * The chip id is asked of the kernel (hakios-metal reads it off the GPU's parameters), not written down. */
	_name = [[NSString alloc] initWithFormat:@"Adreno (hakios-metal, chip %#llx)", (unsigned long long)hakios_metal_gpu_id(_gpu)];
	{   /* (GPU-11, ref 46fdc91) immortal memory-pressure source: purge idle Volatile resources + trim BO caches/slabs */
		static dispatch_once_t hmPressureOnce;
		static dispatch_source_t hmPressureSrc;
		hakios_metal_device *gpuForPressure = _gpu;
		dispatch_once(&hmPressureOnce, ^{
			hmPressureSrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
			    DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
			    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
			if (hmPressureSrc != NULL) {
				dispatch_source_set_event_handler(hmPressureSrc, ^{
					unsigned purged = 0;
					uint64_t trimmed = 0;
					uint64_t freed = hakios_metal_device_purge(gpuForPressure, &purged, &trimmed);
					if (freed != 0 || trimmed != 0) {
						hm_print("HM_PURGE: memory pressure: purged %u resources (%.2f MiB), trimmed %.2f MiB\n",
						    purged, (double)freed / (1024.0 * 1024.0), (double)trimmed / (1024.0 * 1024.0));
					}
				});
				dispatch_resume(hmPressureSrc);
			}
			const char *hmProg = getprogname();
			if (hmProg == NULL || strcmp(hmProg, "backboardd") != 0) {
				static dispatch_source_t hmIdleTimer;
				static uint64_t hmLastSeenStep = 0, hmPurgedAtStep = UINT64_MAX;
				hmIdleTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
				if (hmIdleTimer != NULL) {
					dispatch_source_set_timer(hmIdleTimer, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), 5 * NSEC_PER_SEC, 1 * NSEC_PER_SEC);
					dispatch_source_set_event_handler(hmIdleTimer, ^{
						uint64_t cur = __atomic_load_n(&hmGpu16LastCommitStep, __ATOMIC_RELAXED);
						if (cur != hmLastSeenStep) { hmLastSeenStep = cur; return; }
						if (hmPurgedAtStep == cur) return;
						int availMb = 9999;
						size_t sz = sizeof(availMb);
						if (sysctlbyname("kern.sweet_gpu_pool_avail_mb", &availMb, &sz, NULL, 0) == 0 && availMb < 384) {
							hmPurgedAtStep = cur;
							unsigned purged = 0; uint64_t trimmed = 0;
							uint64_t freed = hakios_metal_device_purge(gpuForPressure, &purged, &trimmed);
							if (freed != 0 || trimmed != 0) {
								hm_print("HM_PURGE: idle 5s (pool %d MB free): purged %u resources (%.2f MiB), trimmed %.2f MiB\n",
								    availMb, purged, (double)freed / (1024.0 * 1024.0), (double)trimmed / (1024.0 * 1024.0));
							}
						}
					});
					dispatch_resume(hmIdleTimer);
				}
			}
			[[NSNotificationCenter defaultCenter] addObserverForName:@"UIApplicationDidEnterBackgroundNotification"
			    object:nil queue:nil usingBlock:^(NSNotification *note) {
				(void)note;
				/* (GPU-41) Always purge volatile resources and trim queues/caches/heaps before iOS suspends
				 * the app: once suspended, the 5s idle timer cannot wake to free pool memory for other apps. */
				int availMb = -1;
				size_t sz = sizeof(availMb);
				(void)sysctlbyname("kern.sweet_gpu_pool_avail_mb", &availMb, &sz, NULL, 0);
				unsigned purged = 0;
				uint64_t trimmed = 0;
				uint64_t freed = hakios_metal_device_purge(gpuForPressure, &purged, &trimmed);
				if (freed != 0 || trimmed != 0) {
					hm_print("HM_PURGE: background (pool %d MB free): purged %u resources (%.2f MiB), trimmed %.2f MiB\n",
					    availMb, purged, (double)freed / (1024.0 * 1024.0), (double)trimmed / (1024.0 * 1024.0));
				}
			}];
		});
	}
	hakios_metal_set_notice(hm_notice);   /* (redfin hmv2) */
	{   /* (redfin hmvar) */
		unsigned hbb = 0, swz = 0, mt = 0;
		const int said = hakios_metal_ubwc(_gpu, &hbb, &swz, &mt);
		hm_print("UBWC: highest bank bit %u, swizzle levels %#x, macrotile %u (%s)\n", hbb, swz, mt, said ? "the kernel's" : "the chip table's: the kernel did not say");
	}
	/* The struct -targetDeviceInfo answers by pointer, filled once here where nobody can have asked yet: the name
	 * with its spaces removed is Apple's own rule for a device that does not answer, and the bytes are copied into
	 * the object because the pointer is handed out for as long as the device lives. */
	snprintf(_targetName, sizeof(_targetName), "%s",
		 [[_name stringByReplacingOccurrencesOfString:@" " withString:@""] UTF8String]);
	_target.target = 0;
	_target.version = 0;
	_target.name = _targetName;
	hm_print("device: %s on IOAcceleratorES service %#x; the compiler is %s; feature profile 1 (Apple1, Apple2 and "
		 "Common1); pipelines.%s is the precompiled pipeline library Metal will look for and not find\n",
		 [_name UTF8String], (unsigned)port,
		 hakios_metal_has_compiler() ? "in this build" : "NOT in this build (make ios MESA=1): every pipeline will be refused",
		 _targetName);
	hmt_start();   /* (redfin hm-trace) HM_TRACE's sink; the hm-cache lines at 60 s and 180 s */
	return self;
}

- (void)dealloc
{
	if (_gpu != NULL) {
		hakios_metal_close(_gpu);
	}
	if (_acceleratorService != IO_OBJECT_NULL) {
		IOObjectRelease(_acceleratorService);
	}
	[_name release];
	[super dealloc];
}

- (hakios_metal_device *)hakiosDevice { return _gpu; }

/* The profile is what -[_MTLDevice initLimits] switches on: measured on the phone, 0, 1 and 4 to 9 fill the limits
 * table and 2, 3 and 10 to 12 abort inside Apple on _limits.maxColorAttachments > 0. 0 claims only Apple1 and Common1
 * in -supportsFamily:, and that cost SpringBoard its life: MPSDevice::GetMPSDevice asks for Apple8 down to Apple2
 * (1008 .. 1002) and, with none, MPSKernel's init reports "device is not supported" through MTLReportFailure, which
 * aborts -- from the Siri orb SpringBoard builds at startup (logs/202838-run.log, seven crashes in a row). 1 claims
 * Apple1, Apple2 and Common1 (measured: the line at the first queue), the least that MPS takes; the render test passes
 * as with 0, and SpringBoard then finishes its startup and stays up (logs/203759-run.log). What Apple2 promises beyond
 * Apple1 that is not served -- ASTC, say -- is refused where it is asked for, by name, as everything else is. */
- (NSUInteger)featureProfile { return 1; }

/* Not measured: nothing has asked the kernel what one allocation may be. It only has to be non-zero for initLimits
 * to accept it; a buffer longer than the kernel gives is refused at -newBufferWithLength:options:, with the reason. */
- (uint64_t)maxBufferLength { return 256ULL << 20; }
- (NSUInteger)maxThreadgroupMemoryLength { return 32U * 1024U; }   /* (GPU-13) compute.hpp kMaxSharedBytes */
- (BOOL)supportsSampleCount:(NSUInteger)sampleCount { return sampleCount == 1 || sampleCount == 2 || sampleCount == 4; }   /* (GPU-13) texture.cpp */

/* profile 0's own maxVertexAmplificationCount is 1 */
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count <= 1; }

/* No render target here is rotated: the RB writes rows as they lie, and a turned framebuffer is drawn upright and laid
 * in by the 2D engine (-newTextureWithDescriptor:iosurface:plane:). backboardd does not ask this before it makes one --
 * it set rotation 3 over the display surface with NO answered here as well -- so the answer is the truth for whoever
 * does ask, not what keeps backboardd going. */
- (BOOL)supportsRenderTargetTextureRotation { return NO; }

/* The answer that cannot be nil: see the header. A zeroed struct with an empty name is what Metal's own second cache
 * (the one for `functions`) builds for itself, which is the measurement that says this shape is acceptable; the pipeline
 * cache file then fails to open, Metal fills an NSError "Could not open pipeline cache file" and QuartzCore carries on. */
- (const struct MTLTargetDeviceArch *)targetDeviceInfo
{
	if (_target.name == NULL) {
		_target.name = _targetName;   /* an object built with plain -init: the array is zeroed, so it spells "" */
	}
	HM_ONCE("targetDeviceInfo was asked for (pipelines.%s); answered with a real struct because _MTLDevice's own "
		"answer is a NULL its caller dereferences\n", _target.name);
	return &_target;
}

- (NSString *)name { return _name != nil ? _name : @"Adreno (hakios-metal; no GPU)"; }

/* what, then the images and offsets of the calls that led here: for finding whose object a refusal or a free is */
void
hm_print_callers(const char *what)
{
	void *frames[12];
	int n = backtrace(frames, 12);
	char line[1024];
	size_t at = (size_t)snprintf(line, sizeof(line), "%s", what);

	for (int i = 2; i < n && at < sizeof(line) - 64; i++) {
		Dl_info info;
		if (dladdr(frames[i], &info) != 0 && info.dli_fname != NULL) {
			const char *base = strrchr(info.dli_fname, '/');
			at += (size_t)snprintf(line + at, sizeof(line) - at, " %s+%#lx", base != NULL ? base + 1 : info.dli_fname,
					       (unsigned long)((uintptr_t)frames[i] - (uintptr_t)info.dli_fbase));
		}
	}
	hm_print("%s\n", line);
}

/* A pipeline library (a .pipelinelib directory: pipelines.desc naming each pipeline's functions, formats and state, and
 * one file of compiled pipelines per Apple GPU) is how ActivityRingsUI -- the Fitness widget's rings -- and QuartzCore
 * build their pipelines: -newRenderPipelineStateWithName:... turns pipelines.desc into an ordinary descriptor and hands
 * it to -newRenderPipelineStateWithDescriptor:options:reflection:error:, which this plug-in serves from the functions.
 * Metal's loader will not get that far without a compiled-pipeline file for this GPU, which no library has: it fails
 * with "Could not open pipeline cache file: <path>", the widget gets nil and draws with no pipeline.
 *
 * So the library is opened again from a copy of its directory in this process's temporary directory: pipelines.desc,
 * functions and the .metallib files beside it as symbolic links, and as the missing file an empty cache that Metal's own
 * _MTLPipelineCache writes (readOnly:NO, then -write), so no byte of its format is spelled here. An empty cache answers
 * every lookup with a miss, which is the truth: nothing is precompiled for this GPU. */
- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)error
{
	NSError *first = nil;
	id library = [super newPipelineLibraryWithFilePath:path error:&first];
	NSString *message, *missing, *mirror, *parent;
	NSFileManager *fm = [NSFileManager defaultManager];
	NSRange at;
	Class cacheClass = NSClassFromString(@"_MTLPipelineCache");
	id cache;

	if (library != nil || path == nil) {
		if (error != NULL) *error = first;
		return library;
	}
	message = [first localizedDescription];
	at = message != nil ? [message rangeOfString:@"Could not open pipeline cache file: "] : NSMakeRange(NSNotFound, 0);
	if (at.location == NSNotFound || cacheClass == Nil) {
		/* no pipelines.desc is a directory that is no pipeline library (mediaserverd asks of a .bundle holding a
		 * default.metallib alone): Metal's own answer, as an Apple GPU would get, and nothing this device lacks */
		const BOOL notALibrary = message != nil && [message rangeOfString:@"pipelines.desc"].location != NSNotFound;
		hm_print("%s a pipeline library at %s: %s\n", notALibrary ? "no" : "refused:", [path fileSystemRepresentation],
			 message != nil ? [message UTF8String] : "no reason given");
		if (error != NULL) *error = first;
		return nil;
	}
	missing = [[message substringFromIndex:NSMaxRange(at)] lastPathComponent];
	parent = [path stringByDeletingLastPathComponent];
	mirror = [[NSTemporaryDirectory() stringByAppendingPathComponent:@"hakios-pipelinelib"]
		  stringByAppendingPathComponent:[NSString stringWithFormat:@"%lx", (unsigned long)[path hash]]];
	NSString *frame = [mirror stringByAppendingPathComponent:[parent lastPathComponent]];
	NSString *copy = [frame stringByAppendingPathComponent:[path lastPathComponent]];
	[fm createDirectoryAtPath:copy withIntermediateDirectories:YES attributes:nil error:NULL];
	/* the library's own files, and the libraries its descriptions name, which are found beside it */
	for (NSString *entry in [fm contentsOfDirectoryAtPath:path error:NULL]) {
		if ([entry isEqualToString:@"pipelines.desc"] || [entry isEqualToString:@"functions"]) {
			[fm createSymbolicLinkAtPath:[copy stringByAppendingPathComponent:entry]
				 withDestinationPath:[path stringByAppendingPathComponent:entry] error:NULL];
		}
	}
	for (NSString *entry in [fm contentsOfDirectoryAtPath:parent error:NULL]) {
		if ([[entry pathExtension] isEqualToString:@"metallib"]) {
			[fm createSymbolicLinkAtPath:[frame stringByAppendingPathComponent:entry]
				 withDestinationPath:[parent stringByAppendingPathComponent:entry] error:NULL];
		}
	}
	/* QuartzCore's of this image (the iPhone X's) has no default.metallib beside it; the one made of its own functions
	 * file (hakios: merge_metallib.py, the four uber shaders, one variant each -- hm_bitcode_for() picks the variant a
	 * pipeline needs) stands in for it, from where the image puts it */
	NSString *ours = @"/redwood/share/ca-share/QuartzCore-default.metallib";
	NSString *beside = [frame stringByAppendingPathComponent:@"default.metallib"];
	if ([path rangeOfString:@"QuartzCore.framework"].location != NSNotFound && ![fm fileExistsAtPath:beside] &&
	    [fm fileExistsAtPath:ours]) {
		[fm createSymbolicLinkAtPath:beside withDestinationPath:ours error:NULL];
		hm_print("QuartzCore's pipeline library is given %s as its default.metallib\n", [ours fileSystemRepresentation]);
	}
	NSString *cachePath = [copy stringByAppendingPathComponent:missing];
	if (![fm fileExistsAtPath:cachePath]) {
		cache = ((id (*)(id, SEL, NSString *, BOOL, const struct MTLTargetDeviceArch *))objc_msgSend)(
			[cacheClass alloc], sel_registerName("initWithFilePath:readOnly:deviceInfo:"), cachePath, NO, [self targetDeviceInfo]);
		if (cache != nil && [cache respondsToSelector:sel_registerName("write")]) {
			((void (*)(id, SEL))objc_msgSend)(cache, sel_registerName("write"));
		}
		[cache release];
	}
	NSError *second = nil;
	library = [super newPipelineLibraryWithFilePath:copy error:&second];
	hm_print("a pipeline library at %s had no %s; opened through %s with an empty cache Metal wrote: %s\n",
		 [path fileSystemRepresentation], [missing UTF8String], [copy fileSystemRepresentation],
		 library != nil ? "it opened" : (second != nil ? [[second localizedDescription] UTF8String] : "nil, no reason given"));
	if (error != NULL) *error = library != nil ? nil : (second != nil ? second : first);
	hm_prewarm_start(library, path);   /* (redfin hmv4) */
	return library;
}

/* (ws-hm-alib) HM_CA_B3A8: QuartzCore's Apple3 question (its 'b3a8' surfaces), see bench/plugin.py */
- (BOOL)supportsFamily:(MTLGPUFamily)family
{
	if (family == (MTLGPUFamily)1003 && hm_ca_b3a8_on() && hm_caller_is_quartzcore(__builtin_return_address(0))) {
		HM_ONCE("HM_CA_B3A8=1: QuartzCore asked for MTLGPUFamilyApple3: YES (its Metal context then takes 'b3a8' surfaces; RGB10A8_2P_XR10 is served as BGR10_XR over the colour plane)\n");
		return YES;
	}
	struct objc_super sup = { self, class_getSuperclass([HakiosMetalDevice class]) };
	return ((BOOL (*)(struct objc_super *, SEL, MTLGPUFamily))objc_msgSendSuper)(&sup, _cmd, family);
}

/* (GPU-08) Non-uniform threadgroups */
- (BOOL)supportsNonUniformThreadgroupSize { return hm_nonuniform_tg_on() ? YES : NO; }

/* (redfin hmv4, GPU-41) HM_XR10 (see hm_xr10_on / hm_xr10_allow_cametallayer) */
- (BOOL)supportsExtendedXR10Formats
{
	return (hm_xr10_on() || hm_xr10_allow_cametallayer()) ? YES : NO;
}

- (uint64_t)registryID
{
	uint64_t entry = 0;

	if (_acceleratorService != IO_OBJECT_NULL && IORegistryEntryGetRegistryEntryID(_acceleratorService, &entry) == KERN_SUCCESS) {
		return entry;
	}
	return 0;
}

/* true of this SoC: the GPU reads the same DRAM the processor does, and every buffer here is mapped on both sides */
- (BOOL)hasUnifiedMemory { return YES; }

/* (upstream de30abf66) all system memory is shared with the GPU, none dedicated (CoreImage cache sizing) */
- (NSUInteger)dedicatedMemorySize { return 0; }
- (NSUInteger)sharedMemorySize
{
	uint64_t bytes = 0;
	size_t size = sizeof(bytes);

	return sysctlbyname("hw.memsize", &bytes, &size, NULL, 0) == 0 ? (NSUInteger)bytes : 0;
}

/* (upstream 4de967cd) linear texture over buffer alignment (64 bytes, Texture::overBuffer) */
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }

/* the GPU memory this device has allocated and not given back (hakios-metal counts every buffer it asks the kernel
 * for); Resident Evil 4 sizes what it keeps resident by it */
- (NSUInteger)currentAllocatedSize
{
	return _gpu != NULL ? (NSUInteger)hakios_metal_device_allocated_bytes(_gpu) : 0;
}

/* 1024 is the A6xx threadgroup limit and the NDRANGE fields' width (hakios-metal's compute::kMaxLocalThreads); each
 * dimension alone may be that large, the product may not, and the dispatch refuses one that is, by name */
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }

/* --- command queues --- */

/* Apple's own -newCommandQueue and -newCommandQueueWithMaxCommandBufferCount: build a descriptor and end here. The
 * base class validates the descriptor and refuses nil, so a direct call with nil gets one made for it. The descriptor
 * class is private in iOS 16.5 (the SDK only forward-declares it), so it is taken from the runtime by name. */
- (id)newCommandQueueWithDescriptor:(id)descriptor
{
	{
		/* what the profile makes the base class claim, once: the families an MPS or a CoreAnimation decides by (asked at the
		 * first queue, not in init: the base class answers from limits MTLAddDevice has not filled yet there -- a NULL read) */
		static const NSInteger families[] = { 1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009, 2001, 2002, 3001, 3002, 3003, 5001 };
		char yes[160] = "";

		for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
			if ([(id<MTLDevice>)self supportsFamily:(MTLGPUFamily)families[i]]) {
				char one[8];

				snprintf(one, sizeof(one), " %ld", (long)families[i]);
				strlcat(yes, one, sizeof(yes));
			}
		}
		HM_ONCE("feature profile %lu: supportsFamily answers YES for%s; maxColorAttachments-limited features follow it\n",
			(unsigned long)[self featureProfile], yes[0] ? yes : " none");
	}
	id use = descriptor;

	if (use == nil) {
		Class cls = objc_getClass("MTLCommandQueueDescriptor");

		use = cls != Nil ? [[[cls alloc] init] autorelease] : nil;
		if (use == nil) {
			hm_print("refused: a command queue: no MTLCommandQueueDescriptor class in this Metal to build one from\n");
			return nil;
		}
	}
	return [[HakiosMetalCommandQueue alloc] initWithHakiosDevice:self descriptor:use];
}

- (id)newCommandQueue { return [self newCommandQueueWithDescriptor:nil]; }

- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count
{
	Class cls = objc_getClass("MTLCommandQueueDescriptor");
	id descriptor = cls != Nil ? [[[cls alloc] init] autorelease] : nil;

	if (descriptor != nil && [descriptor respondsToSelector:@selector(setMaxCommandBufferCount:)]) {
		((void (*)(id, SEL, NSUInteger))objc_msgSend)(descriptor, @selector(setMaxCommandBufferCount:), count);
	}
	return [self newCommandQueueWithDescriptor:descriptor];
}

/* --- buffers --- */

/* every allocation here is one kind of memory -- shared, write-combined -- and the buffer says so; the options are
 * read for what cannot be given, so that a request for private storage is not silently given something else */
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	if ((options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate) {
		HM_ONCE("a buffer was asked for with private storage; every buffer here is shared memory, and that is what "
			"is given (the GPU reads the same pages the processor maps)\n");
	}
	return [[HakiosMetalBuffer alloc] initWithHakiosDevice:self length:length];
}

- (id)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options
{
	HakiosMetalBuffer *buffer = [self newBufferWithLength:length options:options];

	if (buffer != nil && bytes != NULL && [buffer contents] != NULL) {
		memcpy([buffer contents], bytes, length);
	}
	return buffer;
}

/* The GPU's memory is the kernel's allocation and nothing else: an application's own pages cannot be handed to it as
 * they are. So the bytes are copied into GPU memory as the buffer is made, and the deallocator is kept and called when
 * the buffer goes, as Metal promises. What the copy loses is the sharing: a write by the GPU is not seen in the caller's
 * pages, nor a later write by the caller in the GPU's. QuartzCore's one caller (CA::OGL::MetalContext::
 * copy_image_to_texture) wraps a decoded image to blit it into a texture at once, which loses neither; refusing it had
 * left those textures as whatever memory they were given. */
static int hm_nocopy_map_enabled(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("HM_NOCOPY_MAP");
		v = (e == NULL || atoi(e) != 0) ? 1 : 0;
	}
	return v;
}
struct hm_nocopy_dealloc { void (^block)(void *, NSUInteger); void *bytes; NSUInteger length; };
static void hm_nocopy_on_free(void *ctx)
{
	struct hm_nocopy_dealloc *d = (struct hm_nocopy_dealloc *)ctx;
	if (d != NULL) {
		if (d->block != nil) { d->block(d->bytes, d->length); [d->block release]; }
		free(d);
	}
}
BOOL hm_probe_writable(void *bytes, NSUInteger length)
{
	if (bytes == NULL || length == 0) return NO;
	vm_address_t addr = (vm_address_t)bytes;
	vm_size_t sz = 0;
	vm_region_basic_info_data_64_t info;
	mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
	mach_port_t obj = MACH_PORT_NULL;
	if (vm_region_64(mach_task_self(), &addr, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) == KERN_SUCCESS) {
		if (obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
		if (addr <= (vm_address_t)bytes && (info.protection & VM_PROT_WRITE) != 0) return YES;
	}
	return NO;
}
- (id)newBufferWithBytesNoCopy:(void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	if (hm_nocopy_map_enabled() && bytes != NULL && length != 0 && (((uintptr_t)bytes & 4095u) == 0) && ((length & 4095u) == 0)) {
		BOOL writable = hm_probe_writable(bytes, length);
		struct hm_nocopy_dealloc *ctx = NULL;
		if (deallocator != nil) {
			ctx = (struct hm_nocopy_dealloc *)malloc(sizeof(*ctx));
			if (ctx != NULL) { ctx->block = [deallocator copy]; ctx->bytes = bytes; ctx->length = length; }
		}
		hakios_metal_buffer *ub = hakios_metal_buffer_new_user_memory([self hakiosDevice], bytes, length, writable ? 0u : 1u, ctx ? hm_nocopy_on_free : NULL, ctx);
		if (ub != NULL) {
			HakiosMetalBuffer *zb = [[HakiosMetalBuffer alloc] initWithHakiosDevice:self existingBuffer:ub callerBytes:bytes length:length writable:writable];
			if (zb != nil) {
				HM_ONCE("GPU-25: zero-copy SMMU-mapped no-copy buffer active (HM_NOCOPY_MAP=1)\n");
				return zb;
			}
			hakios_metal_buffer_free(ub);
			return nil;
		}
		if (ctx != NULL) { [ctx->block release]; free(ctx); }
	}
	HakiosMetalBuffer *buffer = [self newBufferWithLength:length options:options];

	if (buffer != nil && bytes != NULL && length != 0) {
		void *gpu = hakios_metal_buffer_contents([buffer hakiosBuffer]);
		if (gpu != NULL) memcpy(gpu, bytes, length);
		[buffer hakiosSetDeallocator:deallocator bytes:bytes length:length];
	} else if (buffer != nil && deallocator != nil) {
		[buffer hakiosSetDeallocator:deallocator bytes:bytes length:length];
	}
	HM_ONCE("GPU-24: no-copy buffer backed by GPU buffer with CPU<->GPU sync for writable caller pages\n");
	return buffer;
}

/* the layout of a texture's bytes as -newTextureWithBytesNoCopy: here reads them (HakiosMetalTextureLayout says what) */
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)backed
{
	unsigned bw, bh, bytes;

	(void)backed;
	if (descriptor == nil || !hakios_metal_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytes) ||
	    ([descriptor textureType] != MTLTextureType2D && [descriptor textureType] != MTLTextureType1D) || [descriptor arrayLength] != 1 ||
	    [descriptor depth] != 1) {
		hm_print("refused: a texture layout for pixel format %lu, type %lu: a 1D or 2D texture of a format this device serves\n",
			 (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor textureType]);
		return nil;
	}
	return [[HakiosMetalTextureLayout alloc] initWithDescriptor:descriptor blockW:bw blockH:bh bytes:bytes];
}

/* A texture over the caller's bytes (QuartzCore's, for an image it already holds in memory): copied into a texture of
 * the GPU's own, as a no-copy buffer is, with the rows LENGTH / height bytes apart -- the one layout the call can mean
 * without a bytesPerRow of its own. The caller's bytes are handed back to its deallocator when the texture goes. */
- (id)newTextureWithBytesNoCopy:(void *)bytes length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)descriptor
		   deallocator:(void (^)(void *, NSUInteger))deallocator
{
	HakiosMetalTexture *texture = [self newTextureWithDescriptor:descriptor];
	NSUInteger height = [descriptor height], width = [descriptor width];
	NSUInteger pitch = height != 0 ? length / height : 0;
	unsigned bw = 1, bh = 1, bytesPer = 0;

	if (texture == nil) {
		return nil;   /* refused by name in -newTextureWithDescriptor: */
	}
	/* a compressed format, or levels: the bytes are in the layout -newTextureLayoutWithDescriptor: described (each level
	 * in turn, rows of blocks packed tight), as ImageIO staged them through it */
	if (hakios_metal_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytesPer) && (bw > 1 || bh > 1 || [descriptor mipmapLevelCount] > 1)) {
		const NSUInteger levels = MAX([descriptor mipmapLevelCount], (NSUInteger)1);
		NSUInteger offset, row, rows;

		hm_tight_level(width, height, levels, bw, bh, bytesPer, levels, &offset, &row, &rows);
		if (bytes == NULL || length < offset) {
			hm_print("refused: a no-copy %s texture of %lux%lu, %lu levels over %lu bytes: its layout takes %lu\n", bw > 1 ? "compressed" : "mipmapped",
				 (unsigned long)width, (unsigned long)height, (unsigned long)levels, (unsigned long)length, (unsigned long)offset);
			[texture release];
			return nil;
		}
		for (NSUInteger l = 0; l < levels; l++) {
			hm_tight_level(width, height, levels, bw, bh, bytesPer, l, &offset, &row, &rows);
			[(id<MTLTexture>)texture replaceRegion:MTLRegionMake2D(0, 0, MAX(width >> l, (NSUInteger)1), MAX(height >> l, (NSUInteger)1))
						   mipmapLevel:l withBytes:(const uint8_t *)bytes + offset bytesPerRow:row];
		}
		if (deallocator != nil) {
			[texture hakiosSetDeallocator:deallocator bytes:bytes length:length];
		}
		return texture;
	}
	if (bytes == NULL || pitch < width * hakios_metal_texture_bytes_per_pixel([texture hakiosTexture])) {
		hm_print("refused: a no-copy texture of %lux%lu over %lu bytes: rows of %lu bytes do not hold the width\n",
			 (unsigned long)width, (unsigned long)height, (unsigned long)length, (unsigned long)pitch);
		[texture release];
		return nil;
	}
	HM_ONCE("a no-copy texture was asked for; its bytes are copied into GPU memory, so neither side sees the other's later writes\n");
	[(id<MTLTexture>)texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:bytes bytesPerRow:pitch];
	if (deallocator != nil) {
		[texture hakiosSetDeallocator:deallocator bytes:bytes length:length];
	}
	return texture;
}

/* --- pipeline states: where hakios-metal's compiler is asked to work --- */

/* The nil this device returns, with the sentence that goes with it: an NSError for the caller and a printed line for the
 * log, because a caller that swallows the NSError (QuartzCore does) would otherwise swallow the reason with it. */
/* The values a pipeline's function was specialised with (-[MTLLibrary newFunctionWithName:constantValues:error:]), as
 * hakios-metal's compiler takes them: each constant the function declares (functionConstantsDictionary: name to
 * MTLFunctionConstant, its index and type) with the value -[_MTLFunctionInternal baseFunctionConstantValues] holds
 * for it (-constantValueWithFunctionConstant:, a pointer to the value's bytes, or NULL when none was given). The bytes
 * go into the 64-bit word as they lie, which is the component-at-i-times-width packing the C interface asks for; a
 * constant the function declares and nobody set is left out, which tells the front end it is not defined. *COUNT
 * the number written, at most MAX. Read off this Metal's own classes by selector (Metal.framework's class dump):
 * nothing of their layout is assumed. */
static unsigned
hm_data_type_bytes(MTLDataType t)
{
	switch (t) {
	case MTLDataTypeBool: case MTLDataTypeChar: case MTLDataTypeUChar: return 1;
	case MTLDataTypeBool2: case MTLDataTypeChar2: case MTLDataTypeUChar2: case MTLDataTypeShort: case MTLDataTypeUShort: case MTLDataTypeHalf: return 2;
	case MTLDataTypeBool3: case MTLDataTypeChar3: case MTLDataTypeUChar3: return 3;
	case MTLDataTypeBool4: case MTLDataTypeChar4: case MTLDataTypeUChar4: case MTLDataTypeShort2: case MTLDataTypeUShort2: case MTLDataTypeHalf2:
	case MTLDataTypeInt: case MTLDataTypeUInt: case MTLDataTypeFloat: return 4;
	case MTLDataTypeShort3: case MTLDataTypeUShort3: case MTLDataTypeHalf3: return 6;
	case MTLDataTypeShort4: case MTLDataTypeUShort4: case MTLDataTypeHalf4: case MTLDataTypeInt2: case MTLDataTypeUInt2: case MTLDataTypeFloat2:
	case MTLDataTypeLong: case MTLDataTypeULong: return 8;
	default: return 0;   /* wider than the word the front end takes: left out, and the module refuses what it cannot fold */
	}
}

/* A specialised function's values as Metal hands them to its compiler: -[_MTLFunctionInternal specializationAirScript],
 * a FlatBuffers buffer with the file identifier "AIRC" (MTLFunctionConstantValuesInternal's newConstantScriptForFunction:
 * makes it). Read off the bytes of CoreAnimation's own functions on the phone, not a published schema: the root's
 * third field a table whose first field is the function's name and whose third a vector of tables, one per constant,
 * each with the constant's index (u16, field 0, absent for 0), its MTLDataType (a byte, field 1) and, at the forward
 * offset in field 2, the value's bytes. fixed_frag_lph_cph's 58 entries read as plausible values throughout -- every
 * bool 0 or 1, fc_attachment_count 2 where the pass has two targets, fc_framebuffer_fetch 1 where it reads one -- and
 * that is the whole of the evidence. Every offset is checked against the size; a buffer that does not hold together
 * gives no constants, and says so. */
static unsigned hm_function_constants_declared(id function, hakios_metal_constant *out, unsigned max);

static unsigned
hm_script_constants(const uint8_t *b, size_t size, hakios_metal_constant *out, unsigned max)
{
#define HM_FITS(o, n) ((uint64_t)(o) + (n) <= size)
	uint32_t root, sub, vec, n, count = 0;

	if (size < 8 || memcmp(b + 4, "AIRC", 4) != 0) {
		return 0;
	}
	/* field K of the table at T: its absolute position, or 0 when absent */
	uint64_t (^field)(uint64_t, unsigned) = ^uint64_t(uint64_t t, unsigned k) {
		int32_t so;
		uint64_t vt;
		uint16_t vlen, off;

		if (!HM_FITS(t, 4)) return 0;
		memcpy(&so, b + t, 4);
		vt = t - (int64_t)so;
		if (!HM_FITS(vt, 4)) return 0;
		memcpy(&vlen, b + vt, 2);
		if (4 + 2 * k + 2 > vlen || !HM_FITS(vt + 4 + 2 * k, 2)) return 0;
		memcpy(&off, b + vt + 4 + 2 * k, 2);
		return off != 0 ? t + off : 0;
	};
	/* the forward offset stored at position P, followed */
	uint64_t (^follow)(uint64_t) = ^uint64_t(uint64_t p) {
		uint32_t o;

		if (p == 0 || !HM_FITS(p, 4)) return 0;
		memcpy(&o, b + p, 4);
		return HM_FITS(p + o, 1) ? p + o : 0;
	};
	memcpy(&root, b, 4);
	sub = (uint32_t)follow(field(root, 2));
	vec = sub != 0 ? (uint32_t)follow(field(sub, 2)) : 0;
	if (vec == 0 || !HM_FITS(vec, 4)) {
		HM_ONCE("a specialization script that does not hold together (%zu bytes): its function is compiled with no constants\n", size);
		return 0;
	}
	memcpy(&n, b + vec, 4);
	for (uint32_t e = 0; e < n && count < max && HM_FITS(vec + 4 + 4 * e, 4); e++) {
		uint64_t et = follow(vec + 4 + 4 * e), fi, ft, fv;
		uint16_t index = 0;
		unsigned bytes;

		if (et == 0) break;
		fi = field(et, 0);
		ft = field(et, 1);
		fv = follow(field(et, 2));
		if (ft == 0 || fv == 0) continue;
		if (fi != 0 && HM_FITS(fi, 2)) memcpy(&index, b + fi, 2);
		bytes = hm_data_type_bytes((MTLDataType)b[ft]);
		if (bytes == 0 || !HM_FITS(fv, bytes)) continue;
		out[count].index = index;
		out[count].bits = 0;
		memcpy(&out[count].bits, b + fv, bytes);
		count++;
	}
	return count;
#undef HM_FITS
}

static unsigned
hm_function_constants(id function, hakios_metal_constant *out, unsigned max)
{
	SEL scriptSel = sel_getUid("specializationAirScript");

	if (function != nil && [function respondsToSelector:scriptSel]) {
		dispatch_data_t script = ((dispatch_data_t(*)(id, SEL))objc_msgSend)(function, scriptSel);

		if (script != nil) {
			const void *bytes = NULL;
			size_t size = 0;
			dispatch_data_t map = dispatch_data_create_map(script, &bytes, &size);
			unsigned n = hm_script_constants(bytes, size, out, max);

			dispatch_release(map);
			HM_ONCE("function constants: %s was specialised by a script of %zu bytes giving %u values (the first such function)\n",
				[[function name] UTF8String], size, n);
			return n;
		}
	}
	return hm_function_constants_declared(function, out, max);
}

static unsigned
hm_function_constants_declared(id function, hakios_metal_constant *out, unsigned max)
{
	SEL baseSel = sel_getUid("baseFunctionConstantValues"), valueSel = sel_getUid("constantValueWithFunctionConstant:");
	NSDictionary *declared;
	id values;
	unsigned n = 0;

	if (function == nil || ![function respondsToSelector:@selector(functionConstantsDictionary)] || ![function respondsToSelector:baseSel]) {
		return 0;
	}
	declared = [function functionConstantsDictionary];
	values = ((id(*)(id, SEL))objc_msgSend)(function, baseSel);
	if ([declared count] == 0 || values == nil || ![values respondsToSelector:valueSel]) {
		return 0;
	}
	for (NSString *name in declared) {
		MTLFunctionConstant *c = [declared objectForKey:name];
		const void *v = ((const void *(*)(id, SEL, id))objc_msgSend)(values, valueSel, c);
		unsigned bytes = hm_data_type_bytes([c type]);

		if (v == NULL || bytes == 0 || n >= max) {
			continue;
		}
		out[n].index = (unsigned)[c index];
		out[n].bits = 0;
		memcpy(&out[n].bits, v, bytes);
		n++;
	}
	HM_ONCE("function constants: %s declares %lu and was given %u of them (the first function seen with constants)\n",
		[[function name] UTF8String], (unsigned long)[declared count], n);
	return n;
}

- (id)hakiosRefuse:(NSError **)error what:(const char *)what why:(NSString *)why
{
	hm_print("refused: %s: %s\n", what, [why UTF8String]);
	if (error != NULL) {
		*error = [NSError errorWithDomain:@"HakiosMetal" code:1 userInfo:@{ NSLocalizedDescriptionKey: why }];
	}
	return nil;
}

- (id)hakiosPipelineForFunction:(id)function descriptor:(id)descriptor error:(NSError **)error
{
	SEL bitcode = sel_getUid("bitcodeData");
	NSData *air;
	hakios_metal_kernel *kernel;

	if (function == nil) {
		return [self hakiosRefuse:error what:"a compute pipeline" why:@"the descriptor names no compute function"];
	}
	if (!hakios_metal_has_compiler()) {
		return [self hakiosRefuse:error what:"a compute pipeline"
				      why:@"libhakios-metal was built without the compiler (make ios MESA=1)"];
	}
	if (![function respondsToSelector:bitcode]) {
		return [self hakiosRefuse:error what:"a compute pipeline"
				      why:@"the function does not answer bitcodeData, so its AIR cannot be read"];
	}
	air = hm_bitcode_for(function, nil, NO);
	if (air == nil || [air length] == 0) {
		return [self hakiosRefuse:error what:"a compute pipeline" why:@"the function has no bitcode"];
	}
	{
		hakios_metal_constant constants[64];
		unsigned count = hm_function_constants(function, constants, 64);

		kernel = hakios_metal_kernel_compile_bitcode_constants([air bytes], [air length], constants, count);
		if (kernel != NULL) {
			hm_dump_function("cs", function, "metal_dump=fn", constants, count);
		}
	}
	if (kernel == NULL) {
		/* the compiler's own sentence, passed through: it names the construct it refused */
		hm_dump_refused("cs", function);
		return [self hakiosRefuse:error what:"a compute pipeline"
				      why:[NSString stringWithFormat:@"%@: %s", [function name], hakios_metal_error()]];
	}
	hm_print("compiled %s: %u resources, %u threads a threadgroup at most, execution width %u, %u bytes of threadgroup memory\n",
		 hakios_metal_kernel_name(kernel), hakios_metal_kernel_resource_count(kernel), hakios_metal_kernel_max_threads(kernel),
		 hakios_metal_kernel_execution_width(kernel), hakios_metal_kernel_threadgroup_memory(kernel));
	return [[HakiosMetalComputePipelineState alloc] initWithHakiosDevice:self kernel:kernel descriptor:descriptor];
}

/* The base class demands a descriptor; Apple's own -newComputePipelineStateWithFunction: builds a
 * MTLComputePipelineDescriptorInternal, so that class is used when it is there and the public one otherwise. */
- (id)newComputePipelineStateWithFunction:(id)function error:(NSError **)error
{
	Class internal = objc_getClass("MTLComputePipelineDescriptorInternal");
	id descriptor = internal != Nil ? [[internal alloc] init] : (id)[[MTLComputePipelineDescriptor alloc] init];
	id state;

	if (descriptor == nil) {
		return [self hakiosRefuse:error what:"a compute pipeline" why:@"no pipeline descriptor class to build one from"];
	}
	[descriptor setComputeFunction:function];
	state = [self hakiosPipelineForFunction:function descriptor:descriptor error:error];
	[descriptor release];
	return state;
}

- (id)newComputePipelineStateWithFunction:(id)function options:(MTLPipelineOption)options
			       reflection:(MTLComputePipelineReflection **)reflection error:(NSError **)error
{
	(void)options;
	if (reflection != NULL) {
		*reflection = nil;   /* reflection comes out of Metal's compiler, which this device has not got */
	}
	return [self newComputePipelineStateWithFunction:function error:error];
}

- (void)newComputePipelineStateWithFunction:(id)function completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newComputePipelineStateWithFunction:function error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newComputePipelineStateWithFunction:(id)function options:(MTLPipelineOption)options
			  completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	MTLComputePipelineReflection *reflection = nil;
	id state = [self newComputePipelineStateWithFunction:function options:options reflection:&reflection error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				 reflection:(MTLComputePipelineReflection **)reflection error:(NSError **)error
{
	(void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self hakiosPipelineForFunction:[descriptor computeFunction] descriptor:descriptor error:error];
}

- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self hakiosPipelineForFunction:[descriptor computeFunction] descriptor:descriptor error:error];
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			    completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	MTLComputePipelineReflection *reflection = nil;
	id state = [self newComputePipelineStateWithDescriptor:descriptor options:options reflection:&reflection error:&error];

	if (handler != NULL) {
		handler(state, reflection, error);
	}
	[state release];
}

/* --- render pipeline states: a vertex and a fragment function linked for one colour attachment --- */

/* Metal's buffer tables have 31 entries (profile 0's maxVertexBuffers) and a vertex descriptor as many attribute and
 * layout slots; the SDK's MTLVertexDescriptor arrays are indexed up to that. */
#define HM_MAX_VERTEX_ATTRIBUTES 31

/* A vertex descriptor that fetches nothing: nil, or one whose attributes are all MTLVertexFormatInvalid and whose layouts
 * all have stride 0 (what -[MTLVertexDescriptor init] gives). Metal hands the pipeline a copy of whatever the application
 * set, so "no vertex descriptor" arrives in either shape. Anything else names a vertex fetch ([[stage_in]] attributes
 * through VFD_DECODE/VFD_FETCH); the first such attribute is named, for the log line that says a pipeline fetches. */
static NSString *
hm_vertex_descriptor_fetch(MTLVertexDescriptor *vd)
{
	if (vd == nil) {
		return nil;
	}
	for (NSUInteger i = 0; i < HM_MAX_VERTEX_ATTRIBUTES; i++) {
		MTLVertexAttributeDescriptor *a = [[vd attributes] objectAtIndexedSubscript:i];
		MTLVertexBufferLayoutDescriptor *l = [[vd layouts] objectAtIndexedSubscript:i];

		if (a != nil && [a format] != MTLVertexFormatInvalid) {
			return [NSString stringWithFormat:@"a vertex descriptor with attribute %lu (format %lu, offset %lu, buffer %lu)",
							  (unsigned long)i, (unsigned long)[a format], (unsigned long)[a offset], (unsigned long)[a bufferIndex]];
		}
		if (l != nil && [l stride] != 0) {
			return [NSString stringWithFormat:@"a vertex descriptor with layout %lu (stride %lu)", (unsigned long)i, (unsigned long)[l stride]];
		}
	}
	return nil;
}

/* The descriptor's attributes and layouts, Metal's numbers straight through (hakios_metal.h): every slot, described or
 * not, so that a pipeline state made from a reused descriptor carries no stale attribute. NO with the core's sentence. */
static BOOL
hm_set_vertex_descriptor(hakios_metal_program *program, MTLVertexDescriptor *vd)
{
	for (unsigned i = 0; i < HM_MAX_VERTEX_ATTRIBUTES; i++) {
		MTLVertexAttributeDescriptor *a = vd != nil ? [[vd attributes] objectAtIndexedSubscript:i] : nil;
		MTLVertexBufferLayoutDescriptor *l = vd != nil ? [[vd layouts] objectAtIndexedSubscript:i] : nil;

		if (hakios_metal_program_set_vertex_attribute(program, i, a != nil ? (unsigned)[a format] : 0, a != nil ? (unsigned)[a offset] : 0,
							      a != nil ? (unsigned)[a bufferIndex] : 0) != 0 ||
		    hakios_metal_program_set_vertex_layout(program, i, l != nil ? (unsigned)[l stride] : 0,
							   l != nil ? (unsigned)[l stepFunction] : 1, l != nil ? (unsigned)[l stepRate] : 1) != 0) {
			return NO;
		}
	}
	return YES;
}

/*
 * Why a render pipeline descriptor cannot be served, or nil. Everything the base initialiser does not read is read here,
 * by name, BEFORE any compilation and before super is given the descriptor: the step-one contract (hakios_metal.h) is one
 * colour attachment of a served format, no depth, no stencil, one sample, no dual-source blend, and a vertex
 * plus a fragment function; a descriptor asking for more gets nil with the sentence that names the first thing it asked
 * for, rather than a pipeline that silently draws without it. Each check is one a client can trip on purpose (the test
 * program's blendingEnabled line is one of them).
 */
- (NSString *)hakiosRenderPipelineWhy:(MTLRenderPipelineDescriptor *)d
{

	if (d == nil || ![d isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
		return [NSString stringWithFormat:@"the descriptor is %s, not an MTLRenderPipelineDescriptor (Metal's own init would abort on it)",
						  d != nil ? class_getName(object_getClass(d)) : "nil"];
	}
	if ([d vertexFunction] == nil) {
		return @"the descriptor names no vertex function";
	}
	if ([[d vertexFunction] functionType] != MTLFunctionTypeVertex) {
		return [NSString stringWithFormat:@"the vertex function %@ is of type %lu, not a vertex function (1)", [[d vertexFunction] name],
						  (unsigned long)[[d vertexFunction] functionType]];
	}
	/* no fragment function is a depth-only pipeline: hakios-metal draws a built-in one that writes nothing */
	if ([d fragmentFunction] != nil && [[d fragmentFunction] functionType] != MTLFunctionTypeFragment) {
		return [NSString stringWithFormat:@"the fragment function %@ is of type %lu, not a fragment function (2)", [[d fragmentFunction] name],
						  (unsigned long)[[d fragmentFunction] functionType]];
	}
	/* colour attachment 0 may be Invalid: a pipeline drawing depth alone (a shadow map's), or one whose first target is a
	 * later index -- its [[color(0)]], if the function writes one, goes nowhere, as Metal discards it */
	/* Attachments past 0 are hakios-metal's to judge at the draw: one the fragment function writes ([[color(n)]]) is
	 * drawn into, its output's class against the attachment's format; one it does not write -- QuartzCore's
	 * downsample_4_frag_lph pass names a second target and writes colour 0 alone -- is left unwritten, as Metal leaves
	 * an output the function does not write. Their blends are handed over after the compile. */
	/* blending and the write mask are hakios-metal's (hakios_metal_program_set_blend after the compile), dual-source
	 * factors included: the draw takes a stage's [[color(0), index(1)]] as the second source */
	if ([d depthAttachmentPixelFormat] != MTLPixelFormatInvalid && [d depthAttachmentPixelFormat] != MTLPixelFormatDepth32Float &&
	    [d depthAttachmentPixelFormat] != MTLPixelFormatDepth32Float_Stencil8 &&
	    !([d depthAttachmentPixelFormat] == MTLPixelFormatDepth16Unorm && hakios_metal_depth16_on())) {   /* (redfin hm-int5) HM_DEPTH16 */
		return [NSString stringWithFormat:@"a depth attachment pixel format of %lu; Depth32Float (252) and Depth32Float_Stencil8 "
						  "(260) are the depth formats served (Depth16Unorm, 250, too unless HM_DEPTH16=0)", (unsigned long)[d depthAttachmentPixelFormat]];
	}
	/* the stencil is the S8 plane of a Depth32Float_Stencil8 texture, so a stencil format is that one, alone or with the
	 * same depth format beside it */
	if ([d stencilAttachmentPixelFormat] != MTLPixelFormatInvalid && [d stencilAttachmentPixelFormat] != MTLPixelFormatDepth32Float_Stencil8) {
		return [NSString stringWithFormat:@"a stencil attachment pixel format of %lu; Depth32Float_Stencil8 (260) is the stencil "
						  "format served", (unsigned long)[d stencilAttachmentPixelFormat]];
	}
	if ([d rasterSampleCount] != 1 && [d rasterSampleCount] != 2 && [d rasterSampleCount] != 4) {
		return [NSString stringWithFormat:@"rasterSampleCount %lu; 1, 2 and 4 samples are served", (unsigned long)[d rasterSampleCount]];
	}
	/* the vertex descriptor is not judged here: it is handed to hakios-metal after the compile (hm_set_vertex_descriptor),
	 * which knows which attributes the vertex function reads and refuses an unserved one at the draw, by name */
	if ([d isAlphaToCoverageEnabled] || [d isAlphaToOneEnabled]) {
		return @"alphaToCoverage or alphaToOne is enabled; neither is served (no MSAA, no blend state)";
	}
	if (![d isRasterizationEnabled]) {
		return @"rasterizationEnabled is NO; a pipeline that rasterizes nothing has nothing to draw here (no stream-out)";
	}
	if ([d inputPrimitiveTopology] != MTLPrimitiveTopologyClassUnspecified && [d inputPrimitiveTopology] != MTLPrimitiveTopologyClassTriangle) {
		return [NSString stringWithFormat:@"input primitive topology class %lu; triangles (3, or unspecified 0) are what step one draws",
						  (unsigned long)[d inputPrimitiveTopology]];
	}
	if ([d maxVertexAmplificationCount] > 1) {
		return [NSString stringWithFormat:@"maxVertexAmplificationCount %lu; profile 0 amplifies nothing (1)", (unsigned long)[d maxVertexAmplificationCount]];
	}
	if ([[[d vertexLinkedFunctions] functions] count] != 0 || [[[d vertexLinkedFunctions] binaryFunctions] count] != 0 ||
	    [[[d fragmentLinkedFunctions] functions] count] != 0 || [[[d fragmentLinkedFunctions] binaryFunctions] count] != 0) {
		return @"linked functions (dynamic linking, visible functions) are not served; each stage is one module compiled whole";
	}
	if ([[d vertexPreloadedLibraries] count] != 0 || [[d fragmentPreloadedLibraries] count] != 0) {
		return @"preloaded dynamic libraries are not served";
	}
	if ([d supportIndirectCommandBuffers]) {
		HM_ONCE("a render pipeline was asked to support indirect command buffers; the flag is kept by Metal's base class, and the "
			"encoder refuses -executeCommandsInBuffer: by name\n");
	}
	if ([[d binaryArchives] count] != 0) {
		HM_ONCE("a render pipeline descriptor carries %lu binary archives; none is consulted, the AIR is compiled here\n",
			(unsigned long)[[d binaryArchives] count]);
	}
	return nil;
}

/* What a function a pipeline is handed is made of, once per class: its class chain with each class's ivars, and the
 * public functionConstantsDictionary. Which of them carries the values a pipeline specialised the function with
 * (-[MTLLibrary newFunctionWithName:constantValues:error:]) is not known from the SDK, and the compiler here takes
 * every constant as unsupplied until it is: this is the reading that says where they are. */
static void
hm_describe_function(id f)
{
	static Class said[8];
	Class c = f != nil ? object_getClass(f) : Nil;

	if (c == Nil) {
		return;
	}
	for (int i = 0; i < 8; i++) {
		if (said[i] == c) {
			return;
		}
		if (said[i] == Nil) {
			said[i] = c;
			break;
		}
	}
	for (Class k = c; k != Nil && k != [NSObject class]; k = class_getSuperclass(k)) {
		unsigned n = 0;
		Ivar *ivars = class_copyIvarList(k, &n);
		char names[768] = "";

		for (unsigned i = 0; i < n; i++) {
			strlcat(names, i ? ", " : "", sizeof(names));
			strlcat(names, ivar_getName(ivars[i]), sizeof(names));
		}
		free(ivars);
		hm_print("a pipeline's function %s: class %s, ivars: %s\n", [[f name] UTF8String], class_getName(k), names);
	}
	if ([f respondsToSelector:@selector(functionConstantsDictionary)]) {
		NSDictionary *fc = [f functionConstantsDictionary];

		hm_print("  ... functionConstantsDictionary: %lu entries%s%s\n", (unsigned long)[fc count], [fc count] ? ", e.g. " : "",
			 [fc count] ? [[[[fc allKeys] firstObject] description] UTF8String] : "");
	}
}

/*
 * The one entry point every form below ends in. The order is: the descriptor's own rules (above), then the compiler
 * (hakios_metal_program_new_bitcode: AIR to NIR to ir3 for both stages, the link, the format against the fragment
 * output's class -- its refusals name the construct), then Metal's base initialiser with a descriptor already known to
 * pass its asserts. Nothing is asked of Metal's -compiler, which this device has not got.
 */
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	SEL bitcode = sel_getUid("bitcodeData");
	NSString *why = [self hakiosRenderPipelineWhy:descriptor];
	id vs, fs;
	NSData *vsAir, *fsAir;
	hakios_metal_program *program;
	unsigned format;

	hm_describe_function([descriptor fragmentFunction]);
	if (why != nil) {
		return [self hakiosRefuse:error what:"a render pipeline" why:why];
	}
	if (!hakios_metal_has_compiler()) {
		return [self hakiosRefuse:error what:"a render pipeline" why:@"libhakios-metal was built without the compiler (make ios MESA=1)"];
	}
	vs = [descriptor vertexFunction];
	fs = [descriptor fragmentFunction];
	if (![vs respondsToSelector:bitcode] || (fs != nil && ![fs respondsToSelector:bitcode])) {
		return [self hakiosRefuse:error what:"a render pipeline"
				      why:@"a function does not answer bitcodeData, so its AIR cannot be read (not an _MTLFunction of this Metal?)"];
	}
	const double hmTrBegan = hm_now();   /* (redfin hmv4) HM_TRACE: the pipeline's time, and the compiler's in it */
	double hmTrW0 = 0, hmTrC0 = 0;
	unsigned hmTrH0 = 0, hmTrM0 = 0;

	hakios_metal_compile_stats(&hmTrW0, &hmTrC0, &hmTrH0, &hmTrM0);
	double hmCa[9];

	hm_compile_snap(hmCa);   /* (redfin hm-cache) */
	hm_ca_pick_of[0][0] = hm_ca_pick_of[1][0] = '\0';   /* (redfin hmvar) */
	vsAir = hm_bitcode_for(vs, [descriptor label], YES);
	fsAir = fs != nil ? hm_bitcode_for(fs, [descriptor label], NO) : nil;   /* nil: the built-in fragment function */
	if (vsAir == nil || [vsAir length] == 0 || (fs != nil && (fsAir == nil || [fsAir length] == 0))) {
		return [self hakiosRefuse:error what:"a render pipeline"
				      why:[NSString stringWithFormat:@"%@ or %@ has no bitcode", [vs name], [fs name]]];
	}
	format = hm_ca_b3a8_on() ? (unsigned)[[[descriptor colorAttachments] objectAtIndexedSubscript:0] pixelFormat] :
		 (unsigned)hm_xr10_format([[[descriptor colorAttachments] objectAtIndexedSubscript:0] pixelFormat]);   /* (redfin hmv4, DSP-14) */
	{
		hakios_metal_constant vsConstants[64], fsConstants[64];
		unsigned vsCount = hm_function_constants(vs, vsConstants, 64), fsCount = hm_function_constants(fs, fsConstants, 64);

		program = hakios_metal_program_new_bitcode_constants([vsAir bytes], [vsAir length], vsConstants, vsCount, fsAir != nil ? [fsAir bytes] : NULL,
								     fsAir != nil ? [fsAir length] : 0,
								     fsConstants, fsCount, format);
		{   /* (redfin hmvar) a function compiled whole that does not link: once more with the label pick; then the pipeline's line */
			BOOL retried = NO;

			if (program == NULL && !hm_ca_force_nearest && hm_ca_pick_mode() != HM_CA_NEAREST &&
			    (strncmp(hm_ca_pick_of[0], "own", 3) == 0 || strncmp(hm_ca_pick_of[1], "own", 3) == 0)) {
				char first[512];
				NSData *v2, *f2;

				strlcpy(first, hakios_metal_error() != NULL ? hakios_metal_error() : "?", sizeof(first));
				hm_ca_log_pipeline(descriptor, vs, fs, vsConstants, vsCount, fsConstants, fsCount, NULL, first, NO);
				hm_ca_force_nearest = 1;
				v2 = hm_bitcode_for(vs, [descriptor label], YES);
				f2 = fs != nil ? hm_bitcode_for(fs, [descriptor label], NO) : nil;
				hm_ca_force_nearest = 0;
				if ([v2 length] != 0 && (fs == nil || [f2 length] != 0)) {
					program = hakios_metal_program_new_bitcode_constants([v2 bytes], [v2 length], vsConstants, vsCount, f2 != nil ? [f2 bytes] : NULL,
											     f2 != nil ? [f2 length] : 0, fsConstants, fsCount, format);
					if (program != NULL) {
						vsAir = v2;
						fsAir = f2;
					}
				}
				retried = YES;
			}
			hm_ca_log_pipeline(descriptor, vs, fs, vsConstants, vsCount, fsConstants, fsCount, program,
					   program == NULL ? hakios_metal_error() : NULL, retried);
			{   /* (redfin hmv4) */
				double w = 0, c = 0;
				unsigned h = 0, m = 0;

				hakios_metal_compile_stats(&w, &c, &h, &m);
				{   /* (redfin hm-cache) HM_COMPILE_LOG */
					double hmCb[9];
					char what[300];

					hm_compile_snap(hmCb);
					snprintf(what, sizeof(what), "pipeline %s", [descriptor label] != nil ? [[descriptor label] UTF8String] : "(no label)");
					hm_compile_note(what, (hm_now() - hmTrBegan) * 1e3, hmCa, hmCb);
				}
				hm_tr_pipeline([descriptor label], (hm_now() - hmTrBegan) * 1e3, w - hmTrW0, c - hmTrC0, m - hmTrM0, h - hmTrH0);
			}
		}
		if (program != NULL) {
			hm_dump_function("vs", vs, "metal_dump=fn", vsConstants, vsCount);
			if (fs != nil) hm_dump_function("fs", fs, "metal_dump=fn", fsConstants, fsCount);
		}
		if (program == NULL) {
			/* the core's sentence, passed through: the stage and the construct it refused, or the format by name -- and the
			 * fragment function's constants, which decide what it is */
			NSMutableString *fc = [NSMutableString string];

			for (unsigned i = 0; i < fsCount; i++) {
				if (fsConstants[i].bits != 0) [fc appendFormat:@" %u=%llu", fsConstants[i].index, (unsigned long long)fsConstants[i].bits];
			}
			hm_dump_refused("vs", vs);
			hm_dump_refused("fs", fs);
			return [self hakiosRefuse:error what:"a render pipeline"
					      why:[NSString stringWithFormat:@"%@ + %@ for pixel format %u (fragment constants not 0:%@): %s", [vs name], [fs name],
							       format, fc, hakios_metal_error()]];
		}
	}
	hakios_metal_program_set_samples(program, (unsigned)[descriptor rasterSampleCount]);   /* 1, 2 or 4: judged above */
	if (!hm_set_vertex_descriptor(program, [descriptor vertexDescriptor])) {
		NSString *why2 = [NSString stringWithFormat:@"the vertex descriptor: %s", hakios_metal_error()];
		hakios_metal_program_free(program);
		return [self hakiosRefuse:error what:"a render pipeline" why:why2];
	}
	{
		MTLRenderPipelineColorAttachmentDescriptor *c0 = [[descriptor colorAttachments] objectAtIndexedSubscript:0];

		hakios_metal_program_set_blend(program, [c0 isBlendingEnabled] ? 1 : 0, (unsigned)[c0 rgbBlendOperation], (unsigned)[c0 alphaBlendOperation],
					       (unsigned)[c0 sourceRGBBlendFactor], (unsigned)[c0 destinationRGBBlendFactor],
					       (unsigned)[c0 sourceAlphaBlendFactor], (unsigned)[c0 destinationAlphaBlendFactor], (unsigned)[c0 writeMask]);
		for (unsigned i = 1; i < 8; i++) {
			MTLRenderPipelineColorAttachmentDescriptor *c = [[descriptor colorAttachments] objectAtIndexedSubscript:i];

			if (c == nil || [c pixelFormat] == MTLPixelFormatInvalid) {
				continue;
			}
			hakios_metal_program_set_blend_at(program, i, [c isBlendingEnabled] ? 1 : 0, (unsigned)[c rgbBlendOperation],
							  (unsigned)[c alphaBlendOperation], (unsigned)[c sourceRGBBlendFactor],
							  (unsigned)[c destinationRGBBlendFactor], (unsigned)[c sourceAlphaBlendFactor],
							  (unsigned)[c destinationAlphaBlendFactor], (unsigned)[c writeMask]);
		}
	}
	{
		NSString *fetches = hm_vertex_descriptor_fetch([descriptor vertexDescriptor]);

		if (fetches != nil) {
			hm_print("%s fetches through %s\n", hakios_metal_program_name(program), [fetches UTF8String]);
		}
	}
	{
		/* the fragment function's constants beside the line: one function (fixed_frag_lph_cph) is most of what
		 * CoreAnimation draws, and its constants are what tell one of its pipelines from another in a log */
		hakios_metal_constant fc[64];
		unsigned count = hm_function_constants([descriptor fragmentFunction], fc, 64);
		NSMutableString *set = [NSMutableString string];
		NSMutableString *zero = [NSMutableString string];

		for (unsigned i = 0; i < count; i++) {
			if (fc[i].bits != 0) [set appendFormat:@" %u=%llu", fc[i].index, (unsigned long long)fc[i].bits];
			else [zero appendFormat:@",%u", fc[i].index];
		}
		hm_note_constants(program, set);
		if (hm_tracing()) {
			/* the module this Metal hands over is the function already specialised (a few KB, not the library's
			 * 100), so its size and hash, not the library's, say which code a pipeline runs */
			NSData *air = hm_bitcode_for([descriptor fragmentFunction], [descriptor label], NO);
			uint32_t h = 2166136261u;
			const uint8_t *b = (const uint8_t *)[air bytes];

			for (NSUInteger i = 0; i < [air length]; i++) h = (h ^ b[i]) * 16777619u;
			hm_print("trace: %s (%p) defines %u constants; the zero ones%s; fragment bitcode %lu bytes, fnv %08x\n", hakios_metal_program_name(program),
				 (void *)program, count, [zero UTF8String], (unsigned long)[air length], h);
			/* boot-arg metal_dump=FNV (a diagnostic): that module's bytes into the log in hex, for the host's own
			 * front end and compiler to take apart. What it prints is the system's code: it stays in the log. */
			{
				char args[1024] = {0}, *at;
				size_t size = sizeof(args) - 1;

				if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_dump=")) != NULL &&
				    (uint32_t)strtoul(at + 11, NULL, 16) == h) {
					for (NSUInteger o = 0; o < [air length]; o += 64) {
						char line[160];
						size_t n = 0;

						for (NSUInteger i = o; i < o + 64 && i < [air length]; i++) n += (size_t)snprintf(line + n, sizeof(line) - n, "%02x", b[i]);
						hm_print("dump %08x %06lx %s\n", h, (unsigned long)o, line);
					}
				}
			}
		}
		hm_print("linked %s (%p) for pixel format %u: the vertex stage binds %u resources, the fragment stage %u; fragment constants not 0:%s\n",
			 hakios_metal_program_name(program), (void *)program, format, hakios_metal_program_resource_count(program, 0),
			 hakios_metal_program_resource_count(program, 1), [set UTF8String]);
	}
	{
		HakiosMetalRenderPipelineState *state = [[HakiosMetalRenderPipelineState alloc] initWithHakiosDevice:self program:program descriptor:descriptor];
		hakios_metal_constant fc[64];
		unsigned count = fs != nil ? hm_function_constants(fs, fc, 64) : 0;

		if (state != nil && fsAir != nil) [state hakiosKeepFragment:fsAir constants:fc count:count];
		return state;
	}
}

/* reflection comes out of Metal's compiler, which this device has not got; nil, as for compute */
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
	(void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self newRenderPipelineStateWithDescriptor:descriptor error:error];
}

/* The handler forms are answered synchronously, inside the call: Metal promises only that the handler runs, not when,
 * and the earlier plug-in measured the alternative -- a form left to the base class sends to a nil compiler, returns,
 * and the handler never runs; a client building its pipelines asynchronously then waits for ever, the one failure no
 * log shows. The state is released after the handler, which has retained it if it wants it. */
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor
			   completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
	[state release];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			   completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithDescriptor:descriptor options:options reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, nil, error);
	}
	[state release];
}

/* The mesh and tile forms are _MTLDevice's own, and the mesh ones RE-ENTER the plain forms above on self with a render
 * descriptor derived from the mesh descriptor (the earlier plug-in read those four entry points): inherited, they would
 * hand a mesh pipeline to the vertex-plus-fragment builder and get something compiled rather than a refusal. Overridden
 * to refuse by name, every form, handlers called at once with the error. */
- (id)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				    reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self hakiosRefuse:error what:"a mesh render pipeline" why:@"mesh and object stages are not served; vertex + fragment pipelines are"];
}

- (id)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self newRenderPipelineStateWithMeshDescriptor:descriptor options:0 reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			       completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithMeshDescriptor:descriptor options:options reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, nil, error);
	}
}

- (void)newRenderPipelineStateWithMeshDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor
			       completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithMeshDescriptor:descriptor options:0 reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
}

- (id)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
				    reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
	(void)descriptor; (void)options;
	if (reflection != NULL) {
		*reflection = nil;
	}
	return [self hakiosRefuse:error what:"a tile render pipeline"
			      why:@"tile shaders and imageblocks are Apple-GPU tile memory; this GPU draws straight to memory (sysmem) and has none"];
}

- (id)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
	return [self newRenderPipelineStateWithTileDescriptor:descriptor options:0 reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options
			       completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, nil, error);
	}
}

- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor
			       completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
	NSError *error = nil;
	id state = [self newRenderPipelineStateWithTileDescriptor:descriptor options:0 reflection:NULL error:&error];

	if (handler != NULL) {
		handler(state, error);
	}
}

/* Metal source needs Metal's own compiler service, which this device has not got; what it compiles is AIR out of a
 * .metallib, and that road (newLibraryWithData:, newLibraryWithFile:) is the base class's and works */
/* Metal Shading Language source is Metal's own to compile into AIR: _MTLDevice sends it to MTLCompilerService, which
 * runs under launchd, and the library that comes back holds AIR like any .metallib, which this plug-in's compiler then
 * takes function by function (bitcodeData). Without the service -- a program run before launchd -- there is no library,
 * and the base's NSError says so. */
- (id)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error
{
	NSError *mine = nil;
	id library = [super newLibraryWithSource:source options:options error:&mine];

	if (library == nil) {
		hm_print("refused: a library from source: Metal's compiler service gave none: %s\n",
			 mine != nil ? [[mine localizedDescription] UTF8String] : "no error said");
	}
	if (error != NULL) {
		*error = mine;
	}
	return library;
}

- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options
	   completionHandler:(MTLNewLibraryCompletionHandler)handler
{
	NSError *error = nil;
	id library = [self newLibraryWithSource:source options:options error:&error];

	if (handler != NULL) {
		handler(library, error);
	}
}

/* --- textures --- */

/* The number a texture (gpuResourceID, uniqueIdentifier, gpuHandle) is told apart by for as long as it lives. A counter,
 * never the object's address: the allocator reuses addresses, and UIKit's image caches key on this number, so a texture
 * at a dead one's address would be served the dead one's picture. From 1, so that 0 stays "never set". */
uint64_t
hm_next_resource_id(void)
{
	static uint64_t next;

	return __atomic_add_fetch(&next, 1, __ATOMIC_RELAXED);
}

/* the nil this device returns for a texture it cannot make, with the sentence that says why: Metal validates nothing before
 * this call (the base class has no -newTextureWithDescriptor: at all), so this line is the only account of the refusal */
static id
hm_refuse_texture(NSString *why)
{
	hm_print("refused: a texture: %s\n", [why UTF8String]);
	return nil;
}

/*
 * Whether a texture is made compressed (UBWC, hakios_metal_texture_new_compressed): one the GPU only samples, which the
 * CPU fills through -replaceRegion: and reads through -getBytes: -- a 2D, one-level, single-sampled RGBA8 or BGRA8
 * texture of shared storage, used for ShaderRead alone, of 256x256 pixels or more. CoreAnimation's large
 * read-only textures are most of what its heavy frames read, and compressed they read in half the time (probe "UBWC").
 * Boot-arg metal_noubwc makes every texture linear as before.
 */
static BOOL
hm_compress_ok(void)
{
	static int off = -1;

	if (off < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		off = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_noubwc") != NULL;
	}
	return !off;
}

static BOOL
hm_compress(MTLTextureDescriptor *descriptor, MTLTextureUsage usage)
{
	return hm_compress_ok() && [descriptor textureType] == MTLTextureType2D && [descriptor mipmapLevelCount] == 1 && [descriptor sampleCount] == 1 &&
	       ([descriptor pixelFormat] == MTLPixelFormatRGBA8Unorm || [descriptor pixelFormat] == MTLPixelFormatBGRA8Unorm) &&
	       usage == MTLTextureUsageShaderRead &&
	       [descriptor storageMode] == MTLStorageModeShared &&
	       [descriptor width] * [descriptor height] >= 65536;
}

/*
 * The one gate a texture descriptor passes here, by hand. Metal's own validator (-[MTLTextureDescriptorInternal
 * validateWithDevice:]) is an assert that ends in abort(), like every validation context of this Metal, so it is never
 * called; and _MTLDevice has no -newTextureWithDescriptor: of its own to fall back on. What is served is what hakios-metal's
 * texture.hpp serves: one 2D level, one slice, one sample, shared memory, read and/or written by a kernel. The type, the
 * pixel format and the usage bits go to hakios_metal_texture_new as Metal's own numbers, so a format outside its table is
 * refused by the core with the format's name, and nothing here translates them a second time.
 */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	hakios_metal_texture *texture;
	NSUInteger hmMsDown = 0;   /* (ws-hm-camfix) HM_MSAA_FALLBACK: made single-sample, this many asked for */
	MTLTextureUsage usage;
	MTLTextureSwizzleChannels swizzle;

	descriptor = hm_xr10_descriptor(descriptor);   /* (redfin hmv4) */
	if (hm_timeline_on() && descriptor != nil && [descriptor width] * [descriptor height] >= 500000) {
		hm_print("timeline: a texture of %lux%lu, format %lu, storage %lu, usage %#lx (not a surface)\n", (unsigned long)[descriptor width],
			 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor storageMode],
			 (unsigned long)[descriptor usage]);
	}
	if (descriptor == nil || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
		return hm_refuse_texture([NSString stringWithFormat:@"the descriptor is %s, not an MTLTextureDescriptor",
							    descriptor != nil ? class_getName(object_getClass(descriptor)) : "nil"]);
	}
	if ([descriptor textureType] > MTLTextureType3D) {
		return hm_refuse_texture([NSString stringWithFormat:@"texture type %lu is past 3D (7): a multisample array or a texture buffer, "
							    "not served", (unsigned long)[descriptor textureType]]);
	}
	if ([descriptor arrayLength] != 1 && [descriptor textureType] != MTLTextureType2DArray && [descriptor textureType] != MTLTextureType1DArray &&
	    [descriptor textureType] != MTLTextureTypeCubeArray) {
		return hm_refuse_texture([NSString stringWithFormat:@"an array of %lu slices; one slice is served",
							    (unsigned long)[descriptor arrayLength]]);
	}
	/* a multisample texture is a render target of 2 or 4 samples a pixel, resolved at the end of its pass (the core's
	 * hakios_metal_texture_new_multisample refuses another count or use by name) */
	if (([descriptor sampleCount] != 1) != ([descriptor textureType] == MTLTextureType2DMultisample)) {
		return hm_refuse_texture([NSString stringWithFormat:@"%lu samples for texture type %lu; a count past 1 is a 2D multisample "
							    "texture's (4) alone", (unsigned long)[descriptor sampleCount], (unsigned long)[descriptor textureType]]);
	}
	if ([descriptor depth] != 1 && [descriptor textureType] != MTLTextureType3D) {
		return hm_refuse_texture([NSString stringWithFormat:@"depth %lu for a 2D texture (it has depth 1)", (unsigned long)[descriptor depth]]);
	}
	if ([descriptor textureType] == MTLTextureType1D && [descriptor height] != 1) {
		return hm_refuse_texture([NSString stringWithFormat:@"a 1D texture %lu high (it has height 1)", (unsigned long)[descriptor height]]);
	}
	if ([descriptor width] > 0xffffffffUL || [descriptor height] > 0xffffffffUL) {
		return hm_refuse_texture([NSString stringWithFormat:@"%lux%lu does not fit the core's 32-bit sizes",
							    (unsigned long)[descriptor width], (unsigned long)[descriptor height]]);
	}
	usage = [descriptor usage];
	/* the right to make views of it later: the view that changes nothing is made, one that reinterprets the format is
	 * refused by name where it is asked for (-newTextureViewWithPixelFormat:...), so the bit is nothing to refuse here */
	usage &= ~(MTLTextureUsage)MTLTextureUsagePixelFormatView;
	/* ShaderRead, ShaderWrite and RenderTarget (4) all go to hakios_metal_texture_new as Metal's bits: the layout is the
	 * same linear one for all three, and the usage decides what a dispatch (write) or a draw (render target) may do to
	 * the texture, each refused by name without its bit */
	if (usage & ~(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) {
		return hm_refuse_texture([NSString stringWithFormat:@"usage %#lx has bits this plug-in does not know", (unsigned long)usage]);
	}
	if (usage == MTLTextureUsageUnknown) {
		/* Metal's pre-iOS 9 default, which lets a texture be used every way; here that is read and written by a
		 * kernel and drawn into by a render pass */
		HM_ONCE("a texture was asked for with usage Unknown (0); it is given shader read, shader write and render target, the "
			"three uses one has here\n");
		usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
		if ([descriptor pixelFormat] == MTLPixelFormatDepth32Float || [descriptor pixelFormat] == MTLPixelFormatDepth32Float_Stencil8 ||
		    [descriptor pixelFormat] == MTLPixelFormatDepth16Unorm) {   /* (redfin hm-int5) */
			usage = MTLTextureUsageRenderTarget;   /* a depth texture is tiled and is an attachment alone (hakios-metal's texture.hpp) */
		}
		{
			unsigned bw = 1, bh = 1, bytes = 0;

			if (hakios_metal_format_block((unsigned)[descriptor pixelFormat], &bw, &bh, &bytes) && (bw > 1 || bh > 1)) {
				usage = MTLTextureUsageShaderRead;   /* a compressed format is sampled alone */
			} else if ([descriptor textureType] == MTLTextureTypeCube || [descriptor textureType] == MTLTextureTypeCubeArray ||
				   [descriptor textureType] == MTLTextureType1DArray) {
				/* their faces and layers are drawn into and sampled; a kernel does not store into them here */
				usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
			}
		}
	}
	/* Memoryless is a render target an Apple GPU keeps in tile memory alone, its contents undefined past the pass. This GPU
	 * draws into memory (sysmem), so the texture is given memory like any other: what Metal leaves undefined is kept, which
	 * is one of the things undefined allows. CoreAnimation asks for these for its blur and backdrop passes, and a refusal
	 * here was a pass with no texture and a layer drawn from nothing. */
	if ([descriptor storageMode] == MTLStorageModeMemoryless) {
		HM_ONCE("a texture was asked for with memoryless storage; this GPU has no tile memory to keep it in, so it is given "
			"memory as any other texture is\n");
	}
	if ([descriptor storageMode] == MTLStorageModePrivate) {
		HM_ONCE("a texture was asked for with private storage; every texture here is shared memory, and that is what is "
			"given (the GPU reads the same pages the processor maps)\n");
	}
	if ([descriptor compressionType] != MTLTextureCompressionTypeLossless) {
		return hm_refuse_texture([NSString stringWithFormat:@"compression type %ld; this GPU's linear layout is not compressed "
							    "(lossless, 0, is what every texture here is)", (long)[descriptor compressionType]]);
	}
	swizzle = [descriptor swizzle];
	if (swizzle.red != MTLTextureSwizzleRed || swizzle.green != MTLTextureSwizzleGreen || swizzle.blue != MTLTextureSwizzleBlue ||
	    swizzle.alpha != MTLTextureSwizzleAlpha) {
		return hm_refuse_texture([NSString stringWithFormat:@"a swizzle of (%u %u %u %u); only the identity (red 2, green 3, blue 4, "
							    "alpha 5) is served: the descriptor's own swizzle field carries the format's channel "
							    "order", swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha]);
	}
	/* the mip levels are the core's (texture.hpp: fdl6_layout's rule, which the TP follows): it refuses a count past the
	 * bottom of the chain with the numbers */
	if ([descriptor storageMode] == MTLStorageModeMemoryless && hm_memless_lazy_on() &&
	    ([descriptor textureType] == MTLTextureType2D ||
	     ([descriptor textureType] == MTLTextureType2DMultisample && hm_msaa_fallback() < 2))) {
		const MTLTextureUsage mu = [descriptor textureType] == MTLTextureType2DMultisample
		    ? (usage & ~(MTLTextureUsage)MTLTextureUsageShaderWrite) : usage;
		const int comp = [descriptor textureType] == MTLTextureType2D &&
		    (hm_compress(descriptor, usage) || hm_ubwc_rt(descriptor, usage) || hm_ubwc_memless(descriptor, usage));
		texture = hakios_metal_texture_new_memoryless(_gpu, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
		    (unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)[descriptor mipmapLevelCount],
		    (unsigned)[descriptor sampleCount], (unsigned)mu, comp);
		if (texture == NULL && [descriptor textureType] == MTLTextureType2DMultisample && hm_msaa_fallback() >= 1) {   /* (GPU-13) HM_MSAA_FALLBACK for memoryless MSAA (e.g. Maps Depth32Float_Stencil8) */
			static int toldMl;
			char was[200];
			snprintf(was, sizeof(was), "%s", hakios_metal_error());
			texture = hakios_metal_texture_new_memoryless(_gpu, (unsigned)MTLTextureType2D, (unsigned)[descriptor pixelFormat],
			    (unsigned)[descriptor width], (unsigned)[descriptor height], 1, 1, (unsigned)mu, 0);
			if (texture == NULL && mu != MTLTextureUsageRenderTarget) {
				texture = hakios_metal_texture_new_memoryless(_gpu, (unsigned)MTLTextureType2D, (unsigned)[descriptor pixelFormat],
				    (unsigned)[descriptor width], (unsigned)[descriptor height], 1, 1, (unsigned)MTLTextureUsageRenderTarget, 0);
			}
			if (texture != NULL) {
				hmMsDown = [descriptor sampleCount];
				if (toldMl++ < 8) {
					hm_print("msaa fallback: a %lu-sample memoryless texture %lux%lu, pixel format %lu, usage %#lx made with one sample "
						 "(HM_MSAA_FALLBACK=%d; multisample: %s)\n", (unsigned long)hmMsDown, (unsigned long)[descriptor width],
						 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)usage,
						 hm_msaa_fallback(), was);
				}
			}
		}
	} else if ([descriptor textureType] == MTLTextureType2DMultisample) {
		/* drawn into and resolved, never read or written by a shader here: the shader bits Metal's Unknown default
		 * gives are dropped rather than refused */
		texture = hm_msaa_fallback() >= 2 ? NULL :
			  hakios_metal_texture_new_multisample(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
						       (unsigned)[descriptor height], (unsigned)[descriptor sampleCount],
						       (unsigned)(usage & ~(MTLTextureUsage)MTLTextureUsageShaderWrite));
		if (texture == NULL && hm_msaa_fallback() >= 1) {   /* (ws-hm-camfix) HM_MSAA_FALLBACK: one sample instead */
			static int told;
			char was[200];
			const MTLTextureUsage u = usage & ~(MTLTextureUsage)MTLTextureUsageShaderWrite;

			snprintf(was, sizeof(was), "%s", hm_msaa_fallback() >= 2 ? "HM_MSAA_FALLBACK=2" : hakios_metal_error());
			texture = hakios_metal_texture_new_levels(_gpu, (unsigned)MTLTextureType2D, (unsigned)[descriptor pixelFormat],
							  (unsigned)[descriptor width], (unsigned)[descriptor height], 1, (unsigned)u);
			if (texture == NULL && u != MTLTextureUsageRenderTarget) {
				texture = hakios_metal_texture_new_levels(_gpu, (unsigned)MTLTextureType2D, (unsigned)[descriptor pixelFormat],
								  (unsigned)[descriptor width], (unsigned)[descriptor height], 1,
								  (unsigned)MTLTextureUsageRenderTarget);
			}
			if (texture != NULL) {
				hmMsDown = [descriptor sampleCount];
				if (told++ < 8) {
					hm_print("msaa fallback: a %lu-sample texture %lux%lu, pixel format %lu, usage %#lx made with one sample "
						 "(HM_MSAA_FALLBACK=%d; multisample: %s)\n", (unsigned long)hmMsDown, (unsigned long)[descriptor width],
						 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)usage,
						 hm_msaa_fallback(), was);
				}
			}
		}
	} else if ([descriptor textureType] == MTLTextureType1DArray || [descriptor textureType] == MTLTextureTypeCubeArray ||
		   [descriptor textureType] == MTLTextureTypeCube || [descriptor textureType] == MTLTextureType2DArray) {
		/* the layered types, with their mip levels (each layer the chain of them). A cube's and a cube array's slices
		 * are its faces, six a cube, as Metal's slice numbering has them; a 1D array is one row high */
		const MTLTextureType type = [descriptor textureType];
		const BOOL faces = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
		const NSUInteger layers = type == MTLTextureTypeCube ? 6 : [descriptor arrayLength] * (faces ? 6 : 1);
		texture = hakios_metal_texture_new_layered(_gpu, (unsigned)type, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							   faces ? (unsigned)[descriptor width] : type == MTLTextureType1DArray ? 1 : (unsigned)[descriptor height],
							   (unsigned)layers, (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);
	} else if ([descriptor textureType] == MTLTextureType3D) {
		texture = hakios_metal_texture_new_3d(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width], (unsigned)[descriptor height],
						      (unsigned)[descriptor depth], (unsigned)usage);
	} else if (hm_compress(descriptor, usage) || hm_ubwc_rt(descriptor, usage) || hm_ubwc_memless(descriptor, usage)) {   /* (redfin hmv2) HM_UBWC_RT; (GPU-05) HM_UBWC_MEMLESS */
		texture = hakios_metal_texture_new_compressed(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							      (unsigned)[descriptor height], (unsigned)usage);
		if (hm_timeline_on()) {
			hm_print("timeline: a compressed texture of %lux%lu, format %lu: %s\n", (unsigned long)[descriptor width], (unsigned long)[descriptor height],
				 (unsigned long)[descriptor pixelFormat], texture != NULL ? "made" : hakios_metal_error());
		}
	} else {
		texture = hakios_metal_texture_new_levels(_gpu, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
							  (unsigned)[descriptor width], (unsigned)[descriptor height],
							  (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);
	}
	if (texture == NULL) {
		/* the core's own sentence: the format by name, a size outside 1..32767, or no memory */
		return hm_refuse_texture([NSString stringWithFormat:@"%lux%lu, pixel format %lu, usage %#lx: %s", (unsigned long)[descriptor width],
							    (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
							    (unsigned long)usage, hakios_metal_error()]);
	}
	{
		HakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:texture descriptor:descriptor usage:usage];
		if (made != nil && [descriptor storageMode] == MTLStorageModeMemoryless) {   /* (redfin memless) */
			hakios_metal_texture_set_memoryless(texture, 1);
			static int said;

			if (hm_memless_log_on() && said++ < 24) {
				hm_print("memless: a memoryless texture %lux%lu, format %lu, usage %#lx, type %lu, samples %lu, levels %lu, %llu bytes of memory\n",
					 (unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
					 (unsigned long)usage, (unsigned long)[descriptor textureType], (unsigned long)[descriptor sampleCount],
					 (unsigned long)[descriptor mipmapLevelCount], (unsigned long long)hakios_metal_texture_allocated_bytes(texture));
			}
		}

		if (made != nil && hmMsDown > 1) [made hmSetMsWanted:hmMsDown];   /* (ws-hm-camfix) */
		return made;
	}
}

/* An IOSurface is the window server's memory, and what CAMetalLayer makes its drawables of: the texture is the
 * surface's own pixels (hakios-metal asks the kernel for the surface's memory as a GPU buffer), so drawing into it is
 * drawing into what the compositor reads. A refusal here is LOUD and named, never a quiet nil: the earlier plug-in's
 * nil became a drawable with a nil texture that CoreAnimation asserted on somewhere else. */
/* (ws-hm-photos) HM_PLANE_SHADOW=1 (default): a texture over one plane of a multi-plane surface is a copy of the plane */
/* (ws-hm-planes) HM_PLANE_NATIVE=1 (default): a texture over one plane of a multi-plane surface is that plane, in place */
static int
hm_plane_native_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_PLANE_NATIVE");

		on = e == NULL || e[0] == 0 || atoi(e) != 0;
		if (!on) hm_print("HM_PLANE_NATIVE=0: textures over one plane of a multi-plane surface are copies (HM_PLANE_SHADOW) or refused\n");
	}
	return on;
}

/* (ws-hm-planes) HM_PLANE_SEED=1 (default): a buffer that wrote a plane in place moves the surface's seed when it completes */
int
hm_plane_seed_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_PLANE_SEED");

		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}

/* (ws-hm-planes) which path a surface's plane took, once a surface (and plane): every one under HM_TRACE, 32 otherwise */
static void
hm_plane_said(IOSurfaceRef surface, NSUInteger plane, MTLTextureDescriptor *d, const char *path, uint64_t at, size_t row,
	     const char *why)
{
	static uint32_t seen[128];
	static unsigned next, lines;
	const uint32_t key = (IOSurfaceGetID(surface) << 2) | (uint32_t)(plane & 3) | 0x80000000u;

	for (unsigned i = 0; i < 128; i++) {
		if (seen[i] == key) return;
	}
	seen[next++ % 128] = key;
	if (!hm_trace_on() && lines >= 32) return;
	lines++;
	hm_print("HM_PLANE: surface %u plane %lu of %zu ('%c%c%c%c' %zux%zu) as format %lu %lux%lu usage %#lx: %s (offset %llu, rows of %zu)%s%s\n",
		 IOSurfaceGetID(surface), (unsigned long)plane, IOSurfaceGetPlaneCount(surface), (char)(IOSurfaceGetPixelFormat(surface) >> 24),
		 (char)(IOSurfaceGetPixelFormat(surface) >> 16), (char)(IOSurfaceGetPixelFormat(surface) >> 8), (char)IOSurfaceGetPixelFormat(surface),
		 IOSurfaceGetWidthOfPlane(surface, plane), IOSurfaceGetHeightOfPlane(surface, plane), (unsigned long)[d pixelFormat],
		 (unsigned long)[d width], (unsigned long)[d height], (unsigned long)[d usage], path, (unsigned long long)at, row,
		 why != NULL ? ": " : "", why != NULL ? why : "");
}

static int
hm_540_swizzle_mode(void)
{
	static int m = -1;

	if (m < 0) {
		const char *e = getenv("HM_540_SWIZZLE");

		m = e == NULL || e[0] == 0 ? 2 : atoi(e);
	}
	return m;
}

static int
hm_plane_shadow_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_PLANE_SHADOW");

		on = e == NULL || e[0] == 0 || atoi(e) != 0;
		if (!on) hm_print("HM_PLANE_SHADOW=0: textures over one plane of a multi-plane surface are refused\n");
	}
	return on;
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	if (hm_timeline_on() && descriptor != nil && [descriptor width] * [descriptor height] >= 500000) {
		hm_print("timeline: a texture of %lux%lu, format %lu, usage %#lx, over surface %u\n", (unsigned long)[descriptor width],
			 (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor usage],
			 surface != NULL ? IOSurfaceGetID(surface) : 0);
	}
	if (surface != NULL && descriptor != nil && IOSurfaceGetPixelFormat(surface) == 0x42475241u) {   /* (GPU-16) sweetsurf10 BGRA remap guard */
		const MTLPixelFormat f = [descriptor pixelFormat];
		if (f == (MTLPixelFormat)550 || f == (MTLPixelFormat)551 || f == (MTLPixelFormat)554 || f == (MTLPixelFormat)555) {
			descriptor = [[descriptor copy] autorelease];
			[descriptor setPixelFormat:(f == (MTLPixelFormat)551 || f == (MTLPixelFormat)555) ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm];
		}
	}
	BOOL hm_b3a8_keep = NO;
	if (hm_ca_b3a8_on() && hm_b3a8_surface(surface) && descriptor != nil) {   /* (ws-hm-alib) HM_CA_B3A8 */
		const MTLPixelFormat f = [descriptor pixelFormat];
		if (plane == 0 && (f == (MTLPixelFormat)550 || f == (MTLPixelFormat)551)) {
			HM_ONCE("HM_CA_B3A8=1: format %lu (RGB10A8_2P_XR10%s) over the 'b3a8' surface %u (%zux%zu), plane 1 alpha %zu bytes/row\n",
				(unsigned long)f, f == 551 ? "_sRGB" : "", IOSurfaceGetID(surface), IOSurfaceGetWidth(surface),
				IOSurfaceGetHeight(surface), IOSurfaceGetBytesPerRowOfPlane(surface, 1));
			hm_b3a8_keep = YES;
		} else if (plane == 1) {
			HM_ONCE("HM_CA_B3A8=1: plane 1 (alpha) of the 'b3a8' surface %u as a texture of its own, format %lu (not read back)\n",
				IOSurfaceGetID(surface), (unsigned long)f);
			return [self newTextureWithDescriptor:descriptor];
		}
	}
	if (!hm_b3a8_keep) descriptor = hm_xr10_descriptor(descriptor);   /* (redfin hmv4) HM_XR10=0: 550/551 as BGRA8 unless 2-plane b3a8 */
	if (hm_trace_on() && surface != NULL && descriptor != nil) {   /* (redfin hmv4) */
		const uint32_t fcc = IOSurfaceGetPixelFormat(surface);
		const NSUInteger rot = [descriptor respondsToSelector:sel_getUid("rotation")] ?
			((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_getUid("rotation")) : 0;
		hm_print("trace: surface %u %zux%zu rows %zu '%c%c%c%c' planes %zu seed %u alloc %zu -> texture %lux%lu format %lu usage %#lx plane %lu rotation %lu (frame %llu)\n",
			 IOSurfaceGetID(surface), IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), IOSurfaceGetBytesPerRow(surface),
			 (char)(fcc >> 24), (char)(fcc >> 16), (char)(fcc >> 8), (char)fcc, IOSurfaceGetPlaneCount(surface), IOSurfaceGetSeed(surface),
			 IOSurfaceGetAllocSize(surface), (unsigned long)[descriptor width], (unsigned long)[descriptor height],
			 (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor usage], (unsigned long)plane, (unsigned long)rot, hm_tr_frame());
	}
	MTLTextureUsage usage;
	hakios_metal_texture *texture;
	HakiosMetalTexture *t;

	/* The kernel hands the surface's memory to the GPU by its ID (hakios-metal: Texture::wrapSurface), so the texture's
	 * rows are the surface's: what the display or another process reads is what is drawn. Only the descriptor's shape is
	 * checked here; the rows, the FourCC against the format and the size are hakios-metal's to judge, by name. */
	if (descriptor == nil || ![descriptor isKindOfClass:[MTLTextureDescriptor class]] || surface == NULL) {
		return hm_refuse_texture(@"an IOSurface texture needs an MTLTextureDescriptor and a surface");
	}
	if ([descriptor textureType] != MTLTextureType2D || [descriptor mipmapLevelCount] != 1 || [descriptor sampleCount] != 1 ||
	    [descriptor arrayLength] != 1) {
		return hm_refuse_texture([NSString stringWithFormat:@"an IOSurface texture of type %lu, %lu levels, %lu samples, %lu slices: a "
							    "single-level 2D texture is what a surface takes", (unsigned long)[descriptor textureType],
							    (unsigned long)[descriptor mipmapLevelCount], (unsigned long)[descriptor sampleCount],
							    (unsigned long)[descriptor arrayLength]]);
	}
	usage = [descriptor usage];
	if (usage == MTLTextureUsageUnknown) {
		usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
	}
	usage &= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	/*
	 * A framebuffer with a rotation (MTLTextureDescriptor's private -rotation, 1 to 3 quarter turns): backboardd makes
	 * one when an application turns the screen, a 2436 x 1125 texture over the 1125 x 2436 display surface, and draws
	 * it landscape whatever the device answers for render target rotation. The RB writes rows as they lie, so it draws
	 * into a texture of its own of the descriptor's size, kept with the surface's texture so that a pass loading the
	 * last frame finds it there, and the 2D engine lays it into the surface turned (-hakiosTurnInto:, at the command
	 * buffer's commit).
	 */
	{
		const NSUInteger rotation = [descriptor respondsToSelector:sel_getUid("rotation")] ?
						    ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_getUid("rotation")) : 0;

		if (rotation >= 1 && rotation <= 3 && (IOSurfaceGetPlaneCount(surface) <= 1 || (hm_ca_b3a8_on() && hm_b3a8_surface(surface))) && plane == 0) {
			const BOOL quarter = rotation != 2;
			const size_t sw = IOSurfaceGetWidth(surface), sh = IOSurfaceGetHeight(surface);

			if (quarter ? ([descriptor width] == sh && [descriptor height] == sw) : ([descriptor width] == sw && [descriptor height] == sh)) {
				MTLTextureDescriptor *upDesc = [[descriptor copy] autorelease];
				[upDesc setWidth:sw];
				[upDesc setHeight:sh];
				const MTLPixelFormat pf = [descriptor pixelFormat];
				const BOOL isXr = (pf == (MTLPixelFormat)550 || pf == (MTLPixelFormat)551 || pf == (MTLPixelFormat)552 ||
						   pf == (MTLPixelFormat)553 || pf == (MTLPixelFormat)554 || pf == (MTLPixelFormat)555);
				const unsigned drawnFmt = isXr ? (unsigned)MTLPixelFormatRGBA16Float : (unsigned)pf;
				hakios_metal_texture *upright = hm_new_iosurface_tex(_gpu, surface, 0, upDesc,
									     MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
				if (hm_rot_direct_on() && upright != NULL) {   /* (DSP-15) direct rotated rasterization */
					HM_ONCE("DSP-15: rotated framebuffer over surface %u (%zux%zu -> %lux%lu, rot %lu) drawn directly (HM_ROT_DIRECT=0 restores turn copies)\n",
						IOSurfaceGetID(surface), sw, sh, (unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)rotation);
					HakiosMetalTexture *dt = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:upright descriptor:descriptor
										usage:(MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget)];
					[dt hakiosSetIOSurface:surface plane:0];
					[dt hakiosSetDirectRotation:(unsigned)rotation];
					return dt;
				}
				hakios_metal_texture *drawn = upright == NULL ? NULL :
							      hakios_metal_texture_new_levels(_gpu, 2, drawnFmt, (unsigned)[descriptor width],
									      (unsigned)[descriptor height], 1,
									      (unsigned)(MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget));

				if (drawn != NULL) {
					HM_ONCE("a framebuffer turned by rotation %lu over IOSurface %u (%zux%zu) is drawn %lux%lu and turned into the "
						"surface by the 2D engine at each commit\n", (unsigned long)rotation, IOSurfaceGetID(surface), sw, sh,
						(unsigned long)[descriptor width], (unsigned long)[descriptor height]);
					t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:drawn descriptor:descriptor
										       usage:MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget];
					[t hakiosSetIOSurface:surface plane:0];
					/* Metal's rotation n is the 2D engine's a6xx_rotation n (a guess the display settles: see the
					 * screenshots of a turned screen) */
					[t hakiosSetTurned:upright rotation:(unsigned)rotation];
					return t;
				}
				if (upright != NULL) {
					hakios_metal_texture_free(upright);
				}
			}
		}
	}
	if (([descriptor pixelFormat] == 543 || [descriptor pixelFormat] == 505) && IOSurfaceGetPlaneCount(surface) == 2 && plane == 0) {
		/* (DSP-12/DSP-13/GPU-26) P010 ('x420'/'xf20') as 543 (raw) or 505 (YCbCr10 RGB) */
		if (hakios_metal_ycbcr_mode() != 0) {
			int matrix = 2, full = 0;
			hm_ycbcr_kind(surface, &matrix, &full);
			const uint8_t *b0 = IOSurfaceGetBaseAddress(surface), *p0 = IOSurfaceGetBaseAddressOfPlane(surface, 0),
				      *p1 = IOSurfaceGetBaseAddressOfPlane(surface, 1);
			hakios_metal_texture *yt = NULL;
			if (b0 != NULL && p0 != NULL && p1 != NULL && p0 >= b0 && p1 >= b0) {
				yt = hakios_metal_texture_new_ycbcr(_gpu, IOSurfaceGetID(surface), (unsigned)[descriptor width], (unsigned)[descriptor height],
								     (uint64_t)(p0 - b0), (unsigned)IOSurfaceGetBytesPerRowOfPlane(surface, 0),
								     (uint64_t)(p1 - b0), (unsigned)IOSurfaceGetBytesPerRowOfPlane(surface, 1),
								     (unsigned)matrix, full, [descriptor pixelFormat] == 543 ? 2 : 3);
			}
			if (yt != NULL) {
				const MTLTextureSwizzleChannels sw = [descriptor swizzle];
				unsigned r = sw.red, g = sw.green, b = sw.blue, a = sw.alpha;
				if (r != MTLTextureSwizzleRed || g != MTLTextureSwizzleGreen || b != MTLTextureSwizzleBlue || a != MTLTextureSwizzleAlpha) {
					hakios_metal_texture *z = hakios_metal_texture_new_swizzled(yt, r, g, b, a);
					if (z != NULL) {
						hakios_metal_texture_free(yt);
						yt = z;
					}
				}
				HM_ONCE("DSP-13: 10-bit P010 surface ('%c%c%c%c') sampled as format 543 via GPU p010_decode (HM_YCBCR=native)\n",
					(char)(IOSurfaceGetPixelFormat(surface) >> 24), (char)(IOSurfaceGetPixelFormat(surface) >> 16),
					(char)(IOSurfaceGetPixelFormat(surface) >> 8), (char)IOSurfaceGetPixelFormat(surface));
				t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:yt descriptor:descriptor usage:MTLTextureUsageShaderRead];
				[t hakiosYCbCrNative:surface format:[descriptor pixelFormat]];
				return t;
			}
		}
		hakios_metal_texture *copy = hakios_metal_texture_new_levels(_gpu, 2, 110, (unsigned)[descriptor width],
									     (unsigned)[descriptor height], 1,
									     (unsigned)MTLTextureUsageShaderRead);
		if (copy == NULL) {
			return hm_refuse_texture([NSString stringWithFormat:@"a %lux%lu RGBA16Unorm copy of a 10-bit two-plane surface: %s",
							    (unsigned long)[descriptor width], (unsigned long)[descriptor height],
							    hakios_metal_error()]);
		}
		const MTLTextureSwizzleChannels sw = [descriptor swizzle];
		unsigned r = sw.red, g = sw.green, b = sw.blue, a = sw.alpha;
		HM_ONCE("DSP-12: 10-bit two-plane surface ('%c%c%c%c') sampled as format 543 (swizzle %u %u %u %u) via RGBA16Unorm shadow\n",
			(char)(IOSurfaceGetPixelFormat(surface) >> 24), (char)(IOSurfaceGetPixelFormat(surface) >> 16),
			(char)(IOSurfaceGetPixelFormat(surface) >> 8), (char)IOSurfaceGetPixelFormat(surface),
			r, g, b, a);
		if (r != MTLTextureSwizzleRed || g != MTLTextureSwizzleGreen || b != MTLTextureSwizzleBlue || a != MTLTextureSwizzleAlpha) {
			hakios_metal_texture *z = hakios_metal_texture_new_swizzled(copy, r, g, b, a);
			if (z != NULL) {
				hakios_metal_texture_free(copy);
				copy = z;
			}
		}
		t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:copy descriptor:descriptor usage:MTLTextureUsageShaderRead];
		[t hakiosShadowYCbCr:surface format:[descriptor pixelFormat]];
		return t;
	}
	if (([descriptor pixelFormat] == 500 || [descriptor pixelFormat] == 540) && IOSurfaceGetPlaneCount(surface) == 2 && plane == 0) {
		/* the private two-plane formats a decoded picture is sampled through, read and never drawn into: 500,
		 * CoreAnimation's for a photo, sampled as RGB; and 540 (MTLPixelFormatRGB8_420_2P by the descriptor's own
		 * description), VideoToolbox's for the live wallpaper's 512x512 '420f' frames, sampled as the planes'
		 * own values (-hakiosConvertYCbCr) */
		/* as an RGBA8 copy converted from the planes (-hakiosShadowYCbCr:): the texture unit here does not convert
		 * as Apple's does */
		/* (compressed where it is large enough, as hm_compress decides for a texture of its own: the copy is sampled
		 * and only ever written through replace, and SpringBoard's heavy frames read a 1105x1160 one most after the
		 * wallpaper) */
		/* (redfin hmyc) HM_YCBCR=native (default): no copy on the processor -- the core's texture over both planes, which
		 * draws sample through an RGBA8 copy the GPU converts from them (ycbcr_decode), again only when the seed moves.
		 * HM_YCBCR=cpu, or planes the kernel cannot read: the RGBA8 copy below. */
		if (hakios_metal_ycbcr_mode() != 0) {
			int matrix = 1, full = 1;
			const uint8_t *b0 = IOSurfaceGetBaseAddress(surface), *p0 = IOSurfaceGetBaseAddressOfPlane(surface, 0),
				      *p1 = IOSurfaceGetBaseAddressOfPlane(surface, 1);
			hakios_metal_texture *yt = NULL;

			hm_ycbcr_kind(surface, &matrix, &full);
			if (b0 != NULL && p0 != NULL && p1 != NULL && p0 >= b0 && p1 >= b0) {
				yt = hakios_metal_texture_new_ycbcr(_gpu, IOSurfaceGetID(surface), (unsigned)[descriptor width], (unsigned)[descriptor height],
								     (uint64_t)(p0 - b0), (unsigned)IOSurfaceGetBytesPerRowOfPlane(surface, 0),
								     (uint64_t)(p1 - b0), (unsigned)IOSurfaceGetBytesPerRowOfPlane(surface, 1),
								     (unsigned)matrix, full, [descriptor pixelFormat] == 540);
			}
			if (yt != NULL) {   /* (ws-hm-planes) HM_540_SWIZZLE: the descriptor's swizzle */
				const MTLTextureSwizzleChannels sw = [descriptor swizzle];
				unsigned r = sw.red, g = sw.green, b = sw.blue, a = sw.alpha;
				static uint32_t said[8];
				const uint32_t key = ((uint32_t)[descriptor pixelFormat] << 12) | (r << 9) | (g << 6) | (b << 3) | a;
				int known = 0;

				for (int i = 0; i < 8; i++) {
					if (said[i] == key) known = 1;
				}
				if (!known) {
					for (int i = 0; i < 8; i++) {
						if (said[i] == 0) {
							said[i] = key;
							break;
						}
					}
					hm_print("HM_540_SWIZZLE=%d: a two-plane YCbCr texture, format %lu, usage %#lx, descriptor swizzle (%u %u %u %u)\n",
						 hm_540_swizzle_mode(), (unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor usage], r, g, b, a);
				}
				if (hm_540_swizzle_mode() == 2 && [descriptor pixelFormat] == (MTLPixelFormat)540) {
					/* the format's own channel order first, the descriptor's swizzle over it (below) */
					hakios_metal_texture *o = hakios_metal_texture_new_swizzled(yt, MTLTextureSwizzleBlue, MTLTextureSwizzleRed,
											   MTLTextureSwizzleGreen, MTLTextureSwizzleAlpha);

					if (o != NULL) {
						hakios_metal_texture_free(yt);
						yt = o;
					}
				}
				if (hm_540_swizzle_mode() != 0 && (r != MTLTextureSwizzleRed || g != MTLTextureSwizzleGreen || b != MTLTextureSwizzleBlue ||
								       a != MTLTextureSwizzleAlpha)) {
					hakios_metal_texture *z = hakios_metal_texture_new_swizzled(yt, r, g, b, a);

					if (z != NULL) {
						hakios_metal_texture_free(yt);
						yt = z;
					}
				}
				HM_ONCE("a two-plane YCbCr surface sampled as format %lu is converted on the GPU from its planes, again when the "
					"surface changes (HM_YCBCR=native)\n", (unsigned long)[descriptor pixelFormat]);
				t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:yt descriptor:descriptor usage:MTLTextureUsageShaderRead];
				[t hakiosYCbCrNative:surface format:[descriptor pixelFormat]];
				return t;
			}
			{
				static int said;

				if (said++ < 8) hm_print("HM_YCBCR: surface %u (%lux%lu, planes of %zu and %zu bytes a row) not converted on the GPU: %s; "
							 "an RGBA8 copy on the processor\n", IOSurfaceGetID(surface), (unsigned long)[descriptor width],
							 (unsigned long)[descriptor height], IOSurfaceGetBytesPerRowOfPlane(surface, 0),
							 IOSurfaceGetBytesPerRowOfPlane(surface, 1), hakios_metal_error());
			}
		}
		hakios_metal_texture *copy = NULL;
		if (hm_compress_ok() && [descriptor width] * [descriptor height] >= 65536) {
			copy = hakios_metal_texture_new_compressed(_gpu, 70, (unsigned)[descriptor width], (unsigned)[descriptor height],
								   (unsigned)MTLTextureUsageShaderRead);
		}
		if (copy == NULL) {
			copy = hakios_metal_texture_new_levels(_gpu, 2, 70, (unsigned)[descriptor width], (unsigned)[descriptor height], 1,
								(unsigned)MTLTextureUsageShaderRead);
		}
		if (copy == NULL) {
			return hm_refuse_texture([NSString stringWithFormat:@"a %lux%lu RGBA8 copy of a two-plane surface: %s",
							    (unsigned long)[descriptor width], (unsigned long)[descriptor height], hakios_metal_error()]);
		}
		HM_ONCE("a two-plane YCbCr surface sampled as format %lu is read through an RGBA8 copy converted from it, made again "
			"when the surface changes\n", (unsigned long)[descriptor pixelFormat]);
		t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:copy descriptor:descriptor usage:MTLTextureUsageShaderRead];
		[t hakiosShadowYCbCr:surface format:[descriptor pixelFormat]];
		return t;
	} else {
		/* A surface is drawn into whatever usage its texture was asked with: CoreAnimation renders a material's
		 * snapshot (the App Library's blurred wallpaper) into a texture it made with ShaderRead alone, and Apple's
		 * driver does not hold it to the usage. A surface's rows are linear, so a render target costs nothing here;
		 * one is added wherever the core takes it for the format, and the usage asked for is the fallback. */
		texture = NULL;
		if (hm_plane_native_on() && IOSurfaceGetPlaneCount(surface) > 1 && plane < IOSurfaceGetPlaneCount(surface) &&
		    !hm_b3a8_surface(surface)) {
			/* (ws-hm-planes) HM_PLANE_NATIVE: one plane of a multi-plane surface, in place (a render target added where the
			 * core takes one, as below) */
			const uint8_t *b0 = IOSurfaceGetBaseAddress(surface), *pp = IOSurfaceGetBaseAddressOfPlane(surface, plane);
			const size_t prow = IOSurfaceGetBytesPerRowOfPlane(surface, plane);
			const uint64_t at = b0 != NULL && pp != NULL && pp >= b0 ? (uint64_t)(pp - b0) : 0;

			if (b0 == NULL || pp == NULL || pp < b0) {
				hm_plane_said(surface, plane, descriptor, "copied", 0, prow, "the plane's base address is not inside the surface's");
			} else {
				const unsigned pw = (unsigned)IOSurfaceGetWidthOfPlane(surface, plane), ph = (unsigned)IOSurfaceGetHeightOfPlane(surface, plane),
					       pe = (unsigned)IOSurfaceGetBytesPerElementOfPlane(surface, plane);

				if ((usage & MTLTextureUsageRenderTarget) == 0) {
					texture = hakios_metal_texture_new_iosurface_plane(_gpu, IOSurfaceGetID(surface), (unsigned)plane,
										   (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
										   (unsigned)[descriptor height], (unsigned)(usage | MTLTextureUsageRenderTarget),
										   at, (unsigned)prow, pw, ph, pe);
					if (texture != NULL) usage |= MTLTextureUsageRenderTarget;
				}
				if (texture == NULL) {
					texture = hakios_metal_texture_new_iosurface_plane(_gpu, IOSurfaceGetID(surface), (unsigned)plane,
										   (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
										   (unsigned)[descriptor height], (unsigned)usage, at, (unsigned)prow, pw, ph, pe);
				}
				hm_plane_said(surface, plane, descriptor, texture != NULL ? "native" : "copied", at, prow,
					      texture != NULL ? NULL : hakios_metal_error());
			}
			if (texture != NULL) {
				HM_ONCE("HM_PLANE_NATIVE: a texture over plane %lu of a %zu-plane surface (format %lu, usage %#lx) is the plane's rows in "
					"place\n", (unsigned long)plane, IOSurfaceGetPlaneCount(surface), (unsigned long)[descriptor pixelFormat],
					(unsigned long)[descriptor usage]);
				t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:texture descriptor:descriptor usage:usage];
				[t hakiosSetIOSurface:surface plane:plane];
				[t hmSetPlaneNative];
				return t;
			}
		}
		if ((usage & MTLTextureUsageRenderTarget) == 0) {
			texture = hm_new_iosurface_tex(_gpu, surface, plane, descriptor, usage | MTLTextureUsageRenderTarget);
			if (texture != NULL) {
				usage |= MTLTextureUsageRenderTarget;
			}
		}
		if (texture == NULL) {
			texture = hm_new_iosurface_tex(_gpu, surface, plane, descriptor, usage);
		}
	}
	if (texture == NULL && hm_plane_shadow_on() && IOSurfaceGetPlaneCount(surface) > 1 && plane < IOSurfaceGetPlaneCount(surface) &&
	    !hm_b3a8_surface(surface) &&
	    ([descriptor usage] & ~MTLTextureUsagePixelFormatView & ~MTLTextureUsageShaderRead & ~MTLTextureUsageRenderTarget &
	     ~MTLTextureUsageShaderWrite) == 0) {
		/* (ws-hm-photos) HM_PLANE_SHADOW: one plane of a two-plane surface (VideoToolbox writes a '420f' picture's Y plane
		 * as R32Uint or R8Uint): a copy of the plane's rows, written back into the plane when a buffer that wrote it completes */
		const size_t prow = IOSurfaceGetBytesPerRowOfPlane(surface, plane), ph = IOSurfaceGetHeightOfPlane(surface, plane);
		const MTLTextureUsage writes = [descriptor usage] & MTLTextureUsageShaderWrite;
		MTLTextureUsage copyUsage = MTLTextureUsageShaderRead | writes | MTLTextureUsageRenderTarget;
		hakios_metal_texture *copy = hakios_metal_texture_new_levels(_gpu, 2, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
								     (unsigned)[descriptor height], 1, (unsigned)copyUsage);

		if (copy == NULL) {
			copyUsage = MTLTextureUsageShaderRead | writes;
			copy = hakios_metal_texture_new_levels(_gpu, 2, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							       (unsigned)[descriptor height], 1, (unsigned)copyUsage);
		}
		if (copy != NULL) {
			const unsigned bpp = hakios_metal_texture_bytes_per_pixel(copy);

			if (bpp == 0 || (size_t)[descriptor width] * bpp > prow || [descriptor height] > ph) {
				static int said;

				if (said++ < 8) hm_print("HM_PLANE_SHADOW: a %lux%lu texture (format %lu, %u bytes a pixel) does not fit plane %lu of surface %u "
							 "(rows of %zu bytes, %zu rows)\n", (unsigned long)[descriptor width], (unsigned long)[descriptor height],
							 (unsigned long)[descriptor pixelFormat], bpp, (unsigned long)plane, IOSurfaceGetID(surface), prow, ph);
				hakios_metal_texture_free(copy);
				copy = NULL;
			}
		}
		if (copy != NULL) {
			HM_ONCE("HM_PLANE_SHADOW: a texture over plane %lu of a %zu-plane surface (format %lu, usage %#lx) is a copy of the plane's rows, "
				"written back when a buffer that wrote it completes\n", (unsigned long)plane, IOSurfaceGetPlaneCount(surface),
				(unsigned long)[descriptor pixelFormat], (unsigned long)[descriptor usage]);
			t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:copy descriptor:descriptor usage:copyUsage];
			[t hmShadowPlane:surface plane:plane];
			return t;
		}
	}
	if (texture == NULL && IOSurfaceGetPlaneCount(surface) <= 1 && IOSurfaceGetBytesPerRow(surface) % 64 != 0 &&
	    ([descriptor usage] == MTLTextureUsageUnknown ||
	     ([descriptor usage] & ~MTLTextureUsagePixelFormatView & ~MTLTextureUsageShaderRead & ~MTLTextureUsageRenderTarget &
	      ~MTLTextureUsageShaderWrite) == 0) &&
	    plane == 0) {
		/* rows the GPU cannot take where they lie: a copy of them (-hakiosShadow:), made again when the surface
		 * changes. Whatever writes the copy -- a kernel, or a pass drawing into it, which backboardd does with the
		 * App Library's snapshot (4512-byte rows) whatever usage it asked for -- goes back into the surface when its
		 * command buffer completes (-hakiosWriteBackShadow); a render target is given wherever the format takes one,
		 * as over an aligned surface above */
		const MTLTextureUsage writes = [descriptor usage] & MTLTextureUsageShaderWrite;
		MTLTextureUsage copyUsage = MTLTextureUsageShaderRead | writes | MTLTextureUsageRenderTarget;
		hakios_metal_texture *copy = hakios_metal_texture_new_levels(_gpu, 2, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
									     (unsigned)[descriptor height], 1, (unsigned)copyUsage);

		if (copy == NULL) {
			copyUsage = MTLTextureUsageShaderRead | writes;
			copy = hakios_metal_texture_new_levels(_gpu, 2, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
							       (unsigned)[descriptor height], 1, (unsigned)copyUsage);
		}
		if (copy != NULL) {
			HM_ONCE("a texture over an IOSurface of rows the GPU cannot take (%zu bytes) is a copy of them, made again when the "
				"surface changes\n", IOSurfaceGetBytesPerRow(surface));
			t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:copy descriptor:descriptor usage:copyUsage];
			[t hakiosShadow:surface];
			return t;
		}
	}
	if (texture == NULL) {
		/* what the surface is, beside the core's sentence: a format the core does not take is most often a layout of
		 * the surface's (a FourCC and its planes) that it has not been taught, and these are what teach it */
		OSType fourcc = IOSurfaceGetPixelFormat(surface);
		size_t planes = IOSurfaceGetPlaneCount(surface);
		char shape[160];

		snprintf(shape, sizeof(shape), "'%c%c%c%c', %zux%zu, %zu rows of %zu bytes, %zu plane(s)", (char)(fourcc >> 24), (char)(fourcc >> 16),
			 (char)(fourcc >> 8), (char)fourcc, IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), IOSurfaceGetHeight(surface),
			 IOSurfaceGetBytesPerRow(surface), planes);
		if (planes > 1) {
			size_t l = strlen(shape);

			snprintf(shape + l, sizeof(shape) - l, "; plane 1 %zux%zu, rows of %zu bytes", IOSurfaceGetWidthOfPlane(surface, 1),
				 IOSurfaceGetHeightOfPlane(surface, 1), IOSurfaceGetBytesPerRowOfPlane(surface, 1));
		}
		/* and the pixel format by Metal's own name for it: the private ones (500 and up) are numbered nowhere public,
		 * and the descriptor's description is the one place the system names them */
		NSString *named = @"";
		for (NSString *line in [[descriptor description] componentsSeparatedByString:@"\n"]) {
			if ([line rangeOfString:@"pixelFormat"].location != NSNotFound) {
				named = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
				break;
			}
		}
		const unsigned long rotation = [descriptor respondsToSelector:sel_getUid("rotation")] ?
						   ((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, sel_getUid("rotation")) : 0;
		return hm_refuse_texture([NSString stringWithFormat:@"over IOSurface %u (%s), plane %lu, usage %#lx, %@, rotation %lu: %s",
								    IOSurfaceGetID(surface), shape, (unsigned long)plane, (unsigned long)[descriptor usage], named,
								    rotation, hakios_metal_error()]);
	}
	t = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:texture descriptor:descriptor usage:usage];
	[t hakiosSetIOSurface:surface plane:plane];
	return t;
}

/* The other resource kinds, each refused by name: the base class answers these with nil-stubs that say nothing. */

/* --- samplers --- */

static id
hm_refuse_sampler(NSString *why)
{
	hm_print("refused: a sampler state: %s\n", [why UTF8String]);
	return nil;
}

/*
 * The descriptor's fields, checked against the ranges -[_MTLSamplerState initWithDevice:samplerDescriptor:] asserts on
 * (see its declaration above), BEFORE the sampler is made and before super is called: an invalid value handed to super
 * kills the process, and this method is the only gate in front of it (_MTLDevice has no -newSamplerStateWithDescriptor:
 * of its own). Then the fields go to hakios_metal_sampler_new in Metal's own numbering (MTLSampler.h, MTLDepthStencil.h),
 * and what the core does not serve -- a value outside Metal's enums, or ClampToZero beside a coloured border on one
 * sampler (its one BCOLOR) -- comes back as NULL with the core's sentence, which is printed and turned into nil. Only a
 * descriptor that passed both is given to super.
 */
- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor
{
	struct hakios_metal_sampler_desc desc;
	hakios_metal_sampler *sampler;

	if (descriptor == nil || ![descriptor isKindOfClass:[MTLSamplerDescriptor class]]) {
		return hm_refuse_sampler([NSString stringWithFormat:@"the descriptor is %s, not an MTLSamplerDescriptor (Metal's own init would abort on it)",
							    descriptor != nil ? class_getName(object_getClass(descriptor)) : "nil"]);
	}
	memset(&desc, 0, sizeof(desc));
	desc.min_filter = (unsigned)[descriptor minFilter];
	desc.mag_filter = (unsigned)[descriptor magFilter];
	desc.mip_filter = (unsigned)[descriptor mipFilter];
	desc.s_address = (unsigned)[descriptor sAddressMode];
	desc.t_address = (unsigned)[descriptor tAddressMode];
	desc.r_address = (unsigned)[descriptor rAddressMode];
	desc.normalized_coordinates = [descriptor normalizedCoordinates] ? 1 : 0;
	desc.lod_min_clamp = [descriptor lodMinClamp];
	desc.lod_max_clamp = [descriptor lodMaxClamp];
	desc.max_anisotropy = (unsigned)[descriptor maxAnisotropy];
	desc.compare_function = (unsigned)[descriptor compareFunction];
	desc.border_color = (unsigned)[descriptor borderColor];
	if (desc.min_filter >= 3 || desc.mag_filter >= 3) {
		return hm_refuse_sampler([NSString stringWithFormat:@"min filter %u, mag filter %u: MTLSamplerMinMagFilter is Nearest 0 or "
							    "Linear 1 (Metal's own init asserts on anything from 3 up)", desc.min_filter, desc.mag_filter]);
	}
	if (desc.mip_filter >= 3) {
		return hm_refuse_sampler([NSString stringWithFormat:@"mip filter %u: MTLSamplerMipFilter is 0, 1 or 2", desc.mip_filter]);
	}
	if (desc.s_address >= 7 || desc.t_address >= 7 || desc.r_address >= 7) {
		return hm_refuse_sampler([NSString stringWithFormat:@"address modes %u %u %u: MTLSamplerAddressMode is 0 to 5 (Metal's own init "
							    "asserts from 7 up)", desc.s_address, desc.t_address, desc.r_address]);
	}
	if (desc.border_color >= 4) {
		return hm_refuse_sampler([NSString stringWithFormat:@"border colour %u: MTLSamplerBorderColor is 0, 1 or 2", desc.border_color]);
	}
	if (desc.compare_function > 7) {
		return hm_refuse_sampler([NSString stringWithFormat:@"compare function %u: MTLCompareFunction is Never 0 to Always 7", desc.compare_function]);
	}
	if ([descriptor supportArgumentBuffers]) {
		HM_ONCE("a sampler was asked for with supportArgumentBuffers; this plug-in has no argument buffers, and the sampler is "
			"made for the encoder's -setSamplerState: alone\n");
	}
	sampler = hakios_metal_sampler_new(_gpu, &desc);
	if (sampler == NULL) {
		/* the core's sentence names the mode it does not serve */
		return hm_refuse_sampler([NSString stringWithFormat:@"filters %u/%u/%u, address modes %u/%u/%u, border %u, compare %u, "
							    "anisotropy %u: %s", desc.min_filter, desc.mag_filter, desc.mip_filter, desc.s_address,
							    desc.t_address, desc.r_address, desc.border_color, desc.compare_function,
							    desc.max_anisotropy, hakios_metal_error()]);
	}
	return [[HakiosMetalSamplerState alloc] initWithHakiosDevice:self sampler:sampler descriptor:descriptor];
}

/* Both halves of a depth/stencil state are served (hakios-metal's DepthState and StencilState): the faces are read into
 * the state once and each draw that binds it carries them. */
- (id)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor
{
	if (descriptor == nil || ![descriptor isKindOfClass:[MTLDepthStencilDescriptor class]]) {
		hm_refusal(self, _cmd, "was given no MTLDepthStencilDescriptor; it returns nil");
		return nil;
	}
	return [[HakiosMetalDepthStencilState alloc] initWithDevice:(id<MTLDevice>)self descriptor:descriptor];
}

/* MTLArgumentDescriptor members, in the layout the front end reads back (HakiosMetalArgumentEncoder) */
- (id)newArgumentEncoderWithArguments:(NSArray *)arguments
{
	return [[HakiosMetalArgumentEncoder alloc] initWithDevice:self arguments:arguments];
}

/* What a heap has to hold a texture or a buffer made from it: the core's plan of the texture, the same one creation
 * allocates by, so a heap sized from these (MPS sizes its temporary-texture heaps so) has room for what it is then asked
 * to make; HakiosMetalHeap counts each resource's allocatedSize, which is the same number. 4 KiB alignment: every
 * layout here starts on a page. */
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	MTLTextureUsage usage = [descriptor usage] & ~(MTLTextureUsage)MTLTextureUsagePixelFormatView;
	const MTLTextureType type = [descriptor textureType];
	const BOOL depth = [descriptor pixelFormat] == MTLPixelFormatDepth32Float || [descriptor pixelFormat] == MTLPixelFormatDepth32Float_Stencil8 ||
			   [descriptor pixelFormat] == MTLPixelFormatDepth16Unorm;   /* (redfin hm-int5) */
	const unsigned layers = type == MTLTextureType2DArray || type == MTLTextureType1DArray ? (unsigned)[descriptor arrayLength] :
				type == MTLTextureTypeCubeArray ? (unsigned)[descriptor arrayLength] * 6 : type == MTLTextureTypeCube ? 6 :
				type == MTLTextureType3D ? (unsigned)[descriptor depth] : 1;
	uint64_t bytes = 0;

	/* (the usage only decides what the plan accepts, not its bytes: Unknown is resolved as creation resolves it) */
	if (usage == MTLTextureUsageUnknown) {
		usage = depth || type == MTLTextureType2DMultisample ? MTLTextureUsageRenderTarget : MTLTextureUsageShaderRead;
	}
	if (type == MTLTextureType2DMultisample) {
		usage &= ~(MTLTextureUsage)MTLTextureUsageShaderWrite;
	}
	if (hakios_metal_texture_plan_bytes((unsigned)type, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],
					    (unsigned)[descriptor height], layers, (unsigned)[descriptor mipmapLevelCount],
					    (unsigned)[descriptor sampleCount], (unsigned)usage, &bytes) != 0) {
		hm_print("refused: -heapTextureSizeAndAlignWithDescriptor: of %lux%lu, pixel format %lu, type %lu: %s; it answers 0 bytes\n",
			 (unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
			 (unsigned long)type, hakios_metal_error());
		return (MTLSizeAndAlign){ 0, 4096 };
	}
	return (MTLSizeAndAlign){ (NSUInteger)bytes, 4096 };
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	(void)options;
	return (MTLSizeAndAlign){ length, 256 };   /* a buffer's allocatedSize is its length */
}

- (id)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor
{
	if (descriptor == nil) {
		hm_print("refused: a heap without a descriptor; it returns nil\n");
		return nil;
	}
	return [[HakiosMetalHeap alloc] initWithDevice:self descriptor:descriptor];
}

/* A resource group is a residency set of Apple's GPU drivers: what it names is made resident together through the
 * command buffer that is handed it. Every allocation here is resident for as long as it exists, so a group would say
 * nothing; and its protocol (MTLResourceGroupSPI) is the GPU bundle's, not in this process. nil is the answer callers
 * already take as "no group": AppleCVAPhoto in mediaserverd tests it before each use and skips the call. */
- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count
{
	(void)resources; (void)count;
	return nil;
}

- (id)newFence
{
	return [[HakiosMetalFence alloc] initWithDevice:(id<MTLDevice>)self];
}

- (id)newEvent
{
	return [[HakiosMetalEvent alloc] initWithDevice:(id<MTLDevice>)self];
}

- (id)newSharedEvent
{
	return [[HakiosMetalEvent alloc] initWithDevice:(id<MTLDevice>)self];
}

@end
