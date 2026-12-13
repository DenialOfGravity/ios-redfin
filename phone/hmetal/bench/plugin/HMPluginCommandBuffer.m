#import "HMPluginInternal.h"

/* ============================================================================================================
 * The command queue
 * ============================================================================================================ */

/* Apple's own semaphore on the queue, by name. A Metal that keeps it elsewhere is said out loud: the right answer then
 * is to find out, not to run with a queue that blocks on its 64th command buffer without a word. */
static dispatch_semaphore_t
hm_queue_semaphore(id queue)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		looked = YES;
		ivar = hm_ivar("_MTLCommandQueue", "_commandBufferSemaphore");
		if (ivar == NULL) {
			hm_print("_MTLCommandQueue has no _commandBufferSemaphore in this Metal: the slot every command buffer "
				 "takes cannot be given back, and a queue will block on its maxCommandBufferCount'th buffer\n");
		}
	}
	return ivar != NULL ? (dispatch_semaphore_t)object_getIvar(queue, ivar) : nil;
}

/* Apple's own completion-queue ivar, for the same reason: the base class's getter reads it, so a queue made from a
 * descriptor that carried one must read back as what it is */
static Ivar
hm_completion_ivar(void)
{
	static Ivar ivar;
	static BOOL looked;

	if (!looked) {
		looked = YES;
		ivar = hm_ivar("_MTLCommandQueue", "_completionQueue");
		if (ivar == NULL) {
			hm_print("_MTLCommandQueue has no _completionQueue in this Metal; -setCompletionQueue: keeps it in the plug-in's own field\n");
		}
	}
	return ivar;
}

@implementation HakiosMetalCommandQueue

+ (void)load
{
	hm_adopt(self, @protocol(MTLCommandQueue), "MTLCommandQueue");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device descriptor:(id)descriptor
{
	/* the initialiser IOGPUMetalCommandQueue sends to super; the descriptor must not be nil (the base asserts) */
	self = [super initWithDevice:device descriptor:descriptor];
	if (self == nil) {
		return nil;
	}
	_queue = hakios_metal_queue_new([device hakiosDevice]);
	if (_queue == NULL) {
		hm_print("refused: a command queue: %s\n", hakios_metal_error());
		[self release];
		return nil;
	}
	{
		/* boot-arg metal_defer=1: this queue's command buffers recorded by a thread of hakios-metal's own (deferred
		 * recording), so that the window server's render thread does not wait for each draw's encoding (some 40 us a
		 * draw on the phone, 2 November) */
		char args[1024] = "";
		size_t size = sizeof(args) - 1;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_defer=1") != NULL) {
			hakios_metal_queue_set_deferred(_queue, 1);
			HM_ONCE("command buffers recorded deferred, by a thread of hakios-metal's (metal_defer=1)\n");
		}
	}
	_device = [device retain];
	HM_ONCE("a command queue takes %lu command buffers at a time (maxCommandBufferCount); each one waits on the queue's "
		"semaphore in -[_MTLCommandBuffer initWithQueue:...], and this plug-in gives the slot back when the buffer "
		"completes%s\n", (unsigned long)[self maxCommandBufferCount],
		hm_queue_semaphore(self) != nil ? "" : ", EXCEPT that the semaphore was not found and it cannot");
	return self;
}

- (void)dealloc
{
	if (_queue != NULL) {
		hakios_metal_queue_free(_queue);
	}
	[_device release];
	[_completionQueue release];   /* only the plug-in's own copy; Apple's ivar is -[_MTLCommandQueue dealloc]'s */
	if (_deferred != NULL) {
		dispatch_release(_deferred);   /* every block on it holds a command buffer, which holds this queue: none is left */
	}
	[super dealloc];
}

- (hakios_metal_queue *)hakiosQueue { return _queue; }
- (id)device { return _device; }

/* (ws-hm-defer) HM_DEFER, decided at the queue's first command buffer (none is being recorded yet): 1 a queue whose first
 * buffer is made on CoreAnimation's render server thread in backboardd (HM_DEFER_THREAD, default "com.apple.coreanimation."),
 * 2 every queue. The thread is named HM_DEFER_NAME and follows the scheduling of the thread posting to it. */
- (void)hmdDecide
{
	@synchronized (self) {
		if (_hmdDecided) return;
		char name[64] = "";
		const char *prefix = getenv("HM_DEFER_THREAD"), *prog = getprogname();
		const int mode = hm_defer_mode();
		int policy = 0;
		struct sched_param sp = { 0 };
		static int said;

		pthread_getname_np(pthread_self(), name, sizeof(name));
		pthread_getschedparam(pthread_self(), &policy, &sp);
		if (prefix == NULL || prefix[0] == '\0') prefix = "com.apple.coreanimation.";
		const BOOL ca = prog != NULL && strcmp(prog, "backboardd") == 0 && strncmp(name, prefix, strlen(prefix)) == 0;
		if (!hakios_metal_queue_deferred(_queue) && (mode == 2 || (mode == 1 && ca))) {
			hakios_metal_queue_set_deferred2(_queue, 1, hm_defer_name());
		}
		if (mode != 0 && said++ < 12) {
			hm_print("defer: queue %p %s (HM_DEFER=%d): first command buffer made on thread '%s' (policy %d priority %d)%s%s\n", (void *)self,
				 hakios_metal_queue_deferred(_queue) ? "records deferred" : "records on the caller's thread", mode, name, policy,
				 sp.sched_priority, hakios_metal_queue_deferred(_queue) ? "; recording thread " : "",
				 hakios_metal_queue_deferred(_queue) ? hm_defer_name() : "");
		}
		_hmdDecided = YES;
	}
}

- (id)commandBuffer
{
	if (!_hmdDecided) [self hmdDecide];   /* (ws-hm-defer) */
	return [[[HakiosMetalCommandBuffer alloc] initWithHakiosQueue:self] autorelease];
}

/* retained and unretained references are the same here: hakios-metal keeps every buffer and kernel a command buffer
 * names alive until the GPU is done with it, whatever the application releases meanwhile */
- (id)commandBufferWithUnretainedReferences { return [self commandBuffer]; }

- (id)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor
{
	if (descriptor != nil && [descriptor errorOptions] != MTLCommandBufferErrorOptionNone) {
		HM_ONCE("a command buffer was asked for with error options %lu (encoder execution status); the error this "
			"plug-in reports is hakios-metal's sentence, without per-encoder status\n", (unsigned long)[descriptor errorOptions]);
	}
	return [self commandBuffer];
}

- (void)insertDebugCaptureBoundary { }   /* there is no GPU capture tool to mark a boundary for */

/*
 * What the system's daemons send a queue first (backboardd and mediaserverd: 58 -setGPUPriority: and 30
 * -setCompletionQueue: in a hundred seconds, each one an unrecognized-selector abort until answered). Both are required
 * members of <MTLCommandQueueSPI>, which is declared in the AGX bundle and so in no process here. -setGPUPriority: is
 * not bookkeeping in Apple's driver -- the number goes to the GPU's scheduler -- but hakios-metal has one ring and one
 * priority, so the number is remembered, reported back and said once not to schedule anything. The range check is
 * Apple's own (0..5, and 3 is background-only), and like Apple's it reports rather than refuses.
 */
- (BOOL)setGPUPriority:(NSUInteger)priority
{
	if (priority > 5 || priority == 3) {
		HM_ONCE("GPU priority %lu is outside what Apple's _validateGPUPriority allows (0..5, 3 background-only); kept as asked\n",
			(unsigned long)priority);
	}
	HM_ONCE("a GPU priority of %lu was asked for; this plug-in has one ring and one priority, so the number is remembered "
		"and reported back but nothing schedules by it\n", (unsigned long)priority);
	_gpuPriority = priority;
	return YES;
}

- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	if (offset != 0) {
		HM_ONCE("a GPU priority offset of %u is ignored: one ring has no bands to be placed in\n", (unsigned)offset);
	}
	return [self setGPUPriority:priority];
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority
{
	HM_ONCE("a background GPU priority of %lu was asked for; remembered, not honoured, as the foreground one\n",
		(unsigned long)priority);
	_backgroundGPUPriority = priority;
	return YES;
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset
{
	(void)offset;
	return [self setBackgroundGPUPriority:priority];
}

- (NSUInteger)getGPUPriority           { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGPUPriority; }

/* SERVED: the dispatch queue a daemon wants its completion handlers on, so that none runs on its render thread. Kept
 * in Apple's own ivar so that the base class's getter and this plug-in read the same thing. */
- (void)setCompletionQueue:(dispatch_queue_t)queue
{
	Ivar ivar = hm_completion_ivar();
	dispatch_queue_t held = ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;

	if (held == queue) {
		return;
	}
	[queue retain];
	[held release];
	if (ivar != NULL) {
		object_setIvar(self, ivar, queue);
	} else {
		_completionQueue = queue;
	}
}

- (dispatch_queue_t)hakiosCompletionQueue
{
	Ivar ivar = hm_completion_ivar();

	return ivar != NULL ? (dispatch_queue_t)object_getIvar(self, ivar) : _completionQueue;
}

/* A command buffer that waits for an event is committed to the GPU on _deferred once the value has come; every buffer
 * committed after it, while one is held, goes the same way, so that the queue's order is the order they reach the GPU
 * in (Metal's: a queue's buffers run in commit order). */
- (BOOL)hakiosDeferring
{
	return __atomic_load_n(&_deferring, __ATOMIC_ACQUIRE) != 0;
}

- (void)hakiosDefer:(dispatch_block_t)commit
{
	@synchronized (self) {
		if (_deferred == NULL) {
			_deferred = dispatch_queue_create("hakios.metal.deferred-commits", DISPATCH_QUEUE_SERIAL);
		}
	}
	__atomic_add_fetch(&_deferring, 1, __ATOMIC_ACQ_REL);
	dispatch_async(_deferred, ^{
		commit();
		__atomic_sub_fetch(&_deferring, 1, __ATOMIC_ACQ_REL);
	});
}

@end

/* ============================================================================================================
 * The command buffer: hakios-metal's, with Metal's handlers and slot bookkeeping around it
 * ============================================================================================================ */

/* (upstream 5c7defe71) Small constant payloads (-setVertexBytes:/-setFragmentBytes:/-setBytes:) in pooled 64 KB
 * command-buffer arenas instead of one kernel buffer per call (HM_BYTES_ARENA=0 disables). */
#define HM_ARENA_BYTES (64 * 1024)
#define HM_ARENA_ALIGN 256
#define HM_ARENA_POOL 32
static pthread_mutex_t hm_arena_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray *hm_arena_pool;

static int
hm_arena_on(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_BYTES_ARENA");
		on = e == NULL || e[0] == 0 || atoi(e) != 0;
	}
	return on;
}

static HakiosMetalBuffer *
hm_arena_take(id<MTLDevice> device)
{
	HakiosMetalBuffer *arena = nil;

	pthread_mutex_lock(&hm_arena_lock);
	if ([hm_arena_pool count] != 0) {
		arena = [[hm_arena_pool lastObject] retain];
		[hm_arena_pool removeLastObject];
	}
	pthread_mutex_unlock(&hm_arena_lock);
	return arena != nil ? arena : [device newBufferWithLength:HM_ARENA_BYTES options:0];
}

static void
hm_arenas_give(NSArray *arenas)
{
	if ([arenas count] == 0) return;
	pthread_mutex_lock(&hm_arena_lock);
	if (hm_arena_pool == nil) hm_arena_pool = [[NSMutableArray alloc] init];
	for (HakiosMetalBuffer *arena in arenas) {
		if ([hm_arena_pool count] < HM_ARENA_POOL) [hm_arena_pool addObject:arena];
	}
	pthread_mutex_unlock(&hm_arena_lock);
}

@implementation HakiosMetalCommandBuffer

- (HakiosMetalBuffer *)hakiosArenaBytes:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset
{
	const NSUInteger room = (length + HM_ARENA_ALIGN - 1) & ~(NSUInteger)(HM_ARENA_ALIGN - 1);
	HakiosMetalBuffer *arena;

	if (!hm_arena_on() || bytes == NULL || length == 0 || room > HM_ARENA_BYTES) return nil;
	os_unfair_lock_lock(&_arenaLock);
	arena = [_arenas lastObject];
	if (arena == nil || _arenaUsed + room > HM_ARENA_BYTES) {
		arena = hm_arena_take([self device]);
		if (arena == nil) {
			os_unfair_lock_unlock(&_arenaLock);
			return nil;
		}
		if (_arenas == nil) _arenas = [[NSMutableArray alloc] init];
		[_arenas addObject:arena];
		[arena release];
		_arenaUsed = 0;
	}
	*offset = _arenaUsed;
	_arenaUsed += room;
	os_unfair_lock_unlock(&_arenaLock);
	memcpy((uint8_t *)[arena contents] + *offset, bytes, length);
	if (hakios_metal_nouc() && [arena hakiosBuffer] != NULL) {
		(void)hakios_metal_buffer_set_shadow_at([arena hakiosBuffer], (uint64_t)*offset, bytes, (uint64_t)length);
	}
	return arena;
}

/* _MTLCommandBuffer declares conformance to nothing, and MPSCommandBufferImageCache tests conformsToProtocol: before it
 * asks the buffer anything else; a NO there ended mediaserverd 59 times. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLCommandBuffer), "MTLCommandBuffer");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosQueue:(HakiosMetalCommandQueue *)queue
{
	/* what IOGPUMetalCommandBuffer sends to super. THIS CALL BLOCKS when the queue's semaphore is empty, so by the
	 * time it returns a slot is held and owed (see -hakiosPaySlot) */
	const double hmPfBegan = hm_now();   /* (redfin hm-int8) the slot wait below, for HM_PROF>=2's pace line */
	self = [super initWithQueue:queue retainedReferences:YES synchronousDebugMode:NO];
	const double hmtMade = hm_now();   /* (redfin hm-trace) */
	hm_pf_made(hmPfBegan, hmtMade);
	if (self == nil) {
		return nil;
	}
	_queue = [queue retain];
	_cb = hakios_metal_cb_new([queue hakiosQueue]);
	_hmDeferred = _cb != NULL && hakios_metal_cb_deferred(_cb);   /* (ws-hm-defer) */
	_createdAt = hm_now();
	hm_tr_made();   /* (redfin hmv4) */
	if (_cb != NULL) {
		hakios_metal_cb_skip_refused(_cb, !hm_strict());
		hakios_metal_cb_set_profile(_cb, hm_fps_on() || hmt_level() >= 1);   /* (redfin hm-trace) pass stamps for HM_TRACE too */
		self->_hmt = hmt_new(_cb, hmPfBegan, hmtMade);
		if (hmt_level() >= 2) hakios_metal_cb_set_trace_draws(_cb, hmt_env_int("HM_TRACE_DRAW_TS", 0) ? 2 : 1);
		{   /* (redfin hmv3) HM_GMEM: 0 sysmem (default), 1 upstream's rule, N GMEM from N draws; ,T at most T tiles */
			unsigned tiles = 0;
			const int mode = hm_gmem_mode(&tiles);

			hakios_metal_cb_set_gmem(_cb, mode == 1 ? (hm_gmem_on() || hm_gmem_draws() != 0) : mode >= 2);
			hakios_metal_cb_set_gmem_min_draws(_cb, mode == 1 ? hm_gmem_draws() : mode >= 2 && mode != HM_GMEM_AUTO ? (unsigned)mode : 0);
			hakios_metal_cb_set_gmem_max_tiles(_cb, tiles);
			hakios_metal_cb_set_gmem_auto(_cb, mode == HM_GMEM_AUTO);   /* (redfin ws-hm-ubwc) */
		}
		hakios_metal_cb_set_gmem_binning(_cb, (hm_gmem_off() & 16) == 0);   /* metal_gmem_off's 16: every draw in every tile */
		hakios_metal_cb_set_null_fs_textures(_cb, (hm_gmem_off() & 32) != 0);   /* 32: no texture reads, to time the shaders alone */
		hakios_metal_cb_set_gmem_off(_cb, hm_gmem_off());
		hakios_metal_cb_set_gmem_tuned(_cb, (hm_gmem_off() & 8) == 0);   /* metal_gmem_off's 8: GMEM wherever a pass can have it */
		hakios_metal_cb_set_profile_draws(_cb, hm_fps_draws() || hm_prof_level() >= 3);   /* (ws-hm-sbar) HM_PROF=3 */
	}
	_owesSlot = YES;
	return self;
}

/*
 * Give the queue's slot back, exactly once: at completion, which is when Metal's own drivers give it back, or at
 * -dealloc for a buffer that was never committed. Apple's own "this buffer still owes a signal" flag is cleared at the
 * same time, so that its bookkeeping and this one cannot disagree about a debt that has been settled.
 */
- (void)hakiosPaySlot
{
	static Ivar flag;
	static BOOL looked;
	dispatch_semaphore_t semaphore;

	if (!_owesSlot) {
		return;
	}
	_owesSlot = NO;
	if (!looked) {
		looked = YES;
		flag = hm_ivar("_MTLCommandBuffer", "_needsCommandBufferSemaphoreSignal");
	}
	if (flag != NULL) {
		*(unsigned char *)((char *)self + ivar_getOffset(flag)) = 0;
	}
	semaphore = hm_queue_semaphore(_queue);
	if (semaphore != nil) {
		dispatch_semaphore_signal(semaphore);
	}
}

- (void)dealloc
{
	[self hakiosPaySlot];
	hmt_free(self->_hmt);   /* (redfin hm-trace) */
	self->_hmt = NULL;
	if (_cb != NULL) {
		BOOL recyc = hakios_metal_cb_status(_cb) != HAKIOS_METAL_ERROR;
		hakios_metal_cb_free(_cb);   /* one in flight is waited for inside; one completed is not */
		if (recyc) hm_arenas_give(_arenas);   /* never recycle arenas of a hung/quarantined CB */
	}
	[_arenas release];
	[_scheduled release];
	[_completed release];
	[_signals release];
	[_turned release];
	[_waits release];
	[_writeBacks release];   /* (ws-hm-alib) */
	if (_sent != NULL) {
		dispatch_release(_sent);
	}
	[_error release];
	[_queue release];
	[super dealloc];
}

- (hakios_metal_cb *)hakiosCommandBuffer { return _cb; }

- (id)device               { return [_queue device]; }
- (id)commandQueue         { return _queue; }
- (BOOL)retainedReferences { return YES; }
- (MTLCommandBufferErrorOption)errorOptions { return MTLCommandBufferErrorOptionNone; }

/* Metal's own numbers, which hakios_metal_status copies: not enqueued 0, enqueued 1, committed 2, scheduled 3,
 * completed 4, error 5 */
- (MTLCommandBufferStatus)status
{
	/* (ws-hm-defer) a deferred buffer with jobs still queued: committed (by -commit) or not, without waiting for them */
	if (_hmDeferred && !_hmDone && hakios_metal_cb_pending(_cb) > 0) {
		return _committed ? MTLCommandBufferStatusCommitted : MTLCommandBufferStatusNotEnqueued;
	}
	return (MTLCommandBufferStatus)hakios_metal_cb_status(_cb);
}

/* (ws-hm-defer) completed (or failed): the core's answer, or for a deferred buffer the plug-in's own mark, set where its
 * completed handlers are taken (asking the core would wait for the deferred thread) */
- (BOOL)hmdCompleted
{
	if (_hmDeferred) return __atomic_load_n(&_hmDone, __ATOMIC_ACQUIRE) != 0;
	return hakios_metal_cb_status(_cb) >= HAKIOS_METAL_COMPLETED;
}
- (BOOL)hakiosCommitted { return _committed; }   /* (redfin hmv12) a held commit too, before its send */

/* (ws-hm-alib) HM_BLIT_WB / HM_WB_SYNC: a SHADOW copy's write-back into its surface, run on the completing thread before
 * this buffer's shared events are signalled and before its completed handlers are delivered (on the daemon's completion
 * queue or here): -waitUntilCompleted, every handler and a waiter on an event see the surface's new rows. A blit target
 * is listed once a buffer (NO: already listed); a pass's or a kernel's once a binding, as their handlers were. */
- (BOOL)hakiosAddWriteBack:(id)texture blit:(BOOL)blit
{
	NSArray *entry = [NSArray arrayWithObjects:texture, [NSNumber numberWithBool:blit], nil];

	os_unfair_lock_lock(&_cbLock);
	if (_hmDeferred ? !__atomic_load_n(&_hmWbDone, __ATOMIC_ACQUIRE) : hakios_metal_cb_status(_cb) < HAKIOS_METAL_COMPLETED) {   /* (ws-hm-defer) */
		if (_writeBacks == nil) _writeBacks = [[NSMutableArray alloc] init];
		if (blit) {
			for (NSArray *e in _writeBacks) {
				if ([e objectAtIndex:0] == texture && [[e objectAtIndex:1] boolValue]) {
					os_unfair_lock_unlock(&_cbLock);
					return NO;
				}
			}
		}
		[_writeBacks addObject:entry];
		os_unfair_lock_unlock(&_cbLock);
		return YES;
	}
	os_unfair_lock_unlock(&_cbLock);
	[self hakiosRunWriteBack:entry];   /* (completed already: at once, as a late completed handler is) */
	return YES;
}

- (void)hakiosRunWriteBack:(NSArray *)entry
{
	id obj = [entry objectAtIndex:0];
	if ([obj isKindOfClass:[HakiosMetalBuffer class]]) {
		[(HakiosMetalBuffer *)obj hakiosEndUse];
		return;
	}
	HakiosMetalTexture *t = obj;
	const BOOL blit = [[entry objectAtIndex:1] boolValue];
	const long d0 = hm_shadow_wb_deferred;
	const uint32_t seed = [t iosurface] != NULL ? IOSurfaceGetSeed([t iosurface]) : 0;
	const double began = hm_now();

	[t hakiosWriteBackShadowFrom:self];
	__sync_fetch_and_add(&hm_wb_sync_runs, 1);
	if (blit) [t hmwbNoteBlitWriteBack:self deferred:hm_shadow_wb_deferred != d0 seed:seed ms:(hm_now() - began) * 1e3];
}

- (void)hakiosRunWriteBacks
{
	NSArray *list;

	os_unfair_lock_lock(&_cbLock);
	list = _writeBacks;
	_writeBacks = nil;
	__atomic_store_n(&_hmWbDone, 1, __ATOMIC_RELEASE);   /* (ws-hm-defer) */
	os_unfair_lock_unlock(&_cbLock);
	for (NSArray *e in list) [self hakiosRunWriteBack:e];
	[list release];
}

- (NSError *)error
{
	/* (ws-hm-defer) the status before the lock: a deferred buffer's waits for its thread, where a refused commit completes
	 * the buffer under this same lock */
	const int hmdStatus = _error != nil || (_hmDeferred && !_committed) ? 0 : (int)hakios_metal_cb_status(_cb);
	const char *hmdErr = hmdStatus == HAKIOS_METAL_ERROR ? hakios_metal_cb_error(_cb) : NULL;

	os_unfair_lock_lock(&_cbLock);
	if (_error == nil && hmdErr != NULL) {
		NSString *why = [NSString stringWithUTF8String:hmdErr];

		_error = [[NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
					  userInfo:@{ NSLocalizedDescriptionKey: why != nil ? why : @"(no reason recorded)" }] retain];
	}
	NSError *err = _error;
	os_unfair_lock_unlock(&_cbLock);
	return err;
}

/* no logs: the kernels this plug-in runs have no logging to collect; said once rather than answered nil quietly */
- (id)logs
{
	HM_ONCE("a command buffer's logs were asked for; there is no shader logging here, and nil is answered\n");
	return nil;
}

/* The times Metal reports: the start is when the work was committed (host clock), the end that plus what the GPU
 * says it took (hakios_metal_cb_gpu_nanoseconds: commit to fence). The kernel's times are the same two numbers --
 * there is no separate kernel scheduler clock to read on this port. */
- (CFTimeInterval)GPUStartTime    { double s, e; return hm_perf_gpu_times(_cb, _committedAt, &s, &e) ? s : _committedAt; }   /* (ws-hm-perf) */
- (double)hakiosCreatedAt         { return _createdAt; }
- (CFTimeInterval)GPUEndTime
{
	double s, e;   /* (ws-hm-perf) HM_PERF=1 */

	if (hm_perf_gpu_times(_cb, _committedAt, &s, &e)) return e;
	return _committedAt + (double)hakios_metal_cb_gpu_nanoseconds(_cb) / 1e9;
}
- (CFTimeInterval)kernelStartTime { return [self GPUStartTime]; }
- (CFTimeInterval)kernelEndTime   { return [self GPUEndTime]; }

/* --- the encoders --- */

- (id)computeCommandEncoder
{
	HMT(HMT_PASS, self);   /* (redfin hm-trace) */
	hm_perf_begin(_cb, 2);   /* (ws-hm-perf) HM_PERF */
	return [[[HakiosMetalComputeCommandEncoder alloc] initWithHakiosCommandBuffer:self] autorelease];
}

/* serial and concurrent dispatch are the same thing on one ring that runs a buffer's commands in order */
- (id)computeCommandEncoderWithDispatchType:(MTLDispatchType)type
{
	HMT(HMT_PASS, self);   /* (redfin hm-trace) */
	(void)type;
	return [self computeCommandEncoder];
}

- (id)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)descriptor
{
	HMT(HMT_PASS, self);   /* (redfin hm-trace) */
	(void)descriptor;   /* its sample buffer attachments name counters this GPU does not publish */
	return [self computeCommandEncoder];
}

- (id)blitCommandEncoder
{
	HMT(HMT_PASS, self);   /* (redfin hm-trace) */
	hm_perf_begin(_cb, 3);   /* (ws-hm-perf) HM_PERF */
	return [[[HakiosMetalBlitCommandEncoder alloc] initWithHakiosCommandBuffer:self] autorelease];
}

- (id)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)descriptor
{
	HMT(HMT_PASS, self);   /* (redfin hm-trace) */
	(void)descriptor;
	return [self blitCommandEncoder];
}

/*
 * The pass descriptor, read in full and once: colour attachment 0 (texture, load action, store action, clear colour)
 * becomes hakios-metal's render pass, and everything else the descriptor can carry is either harmless here or refused by
 * name. Metal reads none of it on this road (IOGPUMetalRenderCommandEncoder's init drops the descriptor), and the one
 * place Metal does look is -[MTLRenderPassColorAttachmentDescriptorInternal setTexture:], which asserts conformance to
 * MTLTextureImplementation -- declared by HakiosMetalTexture at +load for exactly this. NO: *why says what, and the pass
 * is not begun.
 */
/* A colour attachment's store action as the core takes it, and its resolve. MultisampleResolve (2) resolves and keeps
 * nothing of the samples (DontCare), StoreAndMultisampleResolve (3) keeps them too (Store); Unknown (4) is a Store until
 * -setColorStoreAction: decides. The resolve itself is a copy of the samples into RESOLVE at the end of the pass
 * (-endEncoding, hakios_metal_cb_blit reading SAMPLES a pixel): a texture of one sample, the attachment's size. */
static BOOL
hm_store_of(MTLRenderPassColorAttachmentDescriptor *c, NSUInteger i, unsigned *store, char *why, size_t size)
{
	MTLStoreAction a = [c storeAction];
	id<MTLTexture> r = [c resolveTexture], t = [c texture];
	BOOL resolves = a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve;

	if (r != nil || resolves) {
		if (r == nil || ![r isKindOfClass:[HakiosMetalTexture class]] || [r sampleCount] != 1 || [t sampleCount] < 2 ||
		    [c resolveSlice] != 0 || [c resolveDepthPlane] != 0 || [r width] != [t width] || [r height] != [t height]) {
			snprintf(why, size, "colour attachment %lu asks for a resolve (store action %lu) %s; a multisample attachment resolved into a "
				 "texture of this device of one sample, its size, one slice, is what is served", (unsigned long)i, (unsigned long)a,
				 r == nil ? "with no resolveTexture" : "of an attachment or into a texture that does not fit");
			return NO;
		}
	}
	*store = a == MTLStoreActionMultisampleResolve ? (unsigned)MTLStoreActionDontCare
	       : a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)a;
	return YES;
}

/* (ws-hm-camfix) HM_MSAA_FALLBACK: a pass naming a texture made single-sample in place of a multisample one is drawn with
 * one sample throughout. Each multisample colour attachment that resolves is drawn straight into its resolve target (its
 * level, slice, depth plane; the load and clear as asked; stored, the resolve dropped). SUBST: those attachments, a bit
 * each (the encoder keeps them: -setColorStoreAction: of a resolve there is a Store). Returns D itself when nothing changes. */
static const char hm_ms_subst_key = 0;

static MTLRenderPassDescriptor *
hm_msaa_pass(MTLRenderPassDescriptor *d, unsigned *subst)
{
	MTLRenderPassDescriptor *n = nil;
	BOOL down = NO;
	id dt, st;

	*subst = 0;
	if (hm_msaa_fallback() == 0 || d == nil || ![d isKindOfClass:[MTLRenderPassDescriptor class]]) {
		return d;
	}
	dt = [[d depthAttachment] texture];
	st = [[d stencilAttachment] texture];
	down = ([dt isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)dt hmMsWanted] > 1) ||
	       ([st isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)st hmMsWanted] > 1);
	for (NSUInteger i = 0; i < 8 && !down; i++) {
		id t = [[[d colorAttachments] objectAtIndexedSubscript:i] texture];

		down = [t isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)t hmMsWanted] > 1;
	}
	if (!down) {
		return d;
	}
	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[d colorAttachments] objectAtIndexedSubscript:i], *nc;
		id t = [c texture], r = [c resolveTexture];
		const MTLStoreAction a = [c storeAction];

		if (t == nil || ![t isKindOfClass:[HakiosMetalTexture class]] ||
		    ([(HakiosMetalTexture *)t hmMsWanted] < 2 && hakios_metal_texture_samples([(HakiosMetalTexture *)t hakiosTexture]) < 2)) {
			continue;
		}
		if (r == nil || ![r isKindOfClass:[HakiosMetalTexture class]] || hakios_metal_texture_samples([(HakiosMetalTexture *)r hakiosTexture]) != 1 ||
		    !(a == MTLStoreActionMultisampleResolve || a == MTLStoreActionStoreAndMultisampleResolve || a == MTLStoreActionUnknown)) {
			if (hakios_metal_texture_samples([(HakiosMetalTexture *)t hakiosTexture]) > 1) {
				HM_ONCE("msaa fallback: colour attachment %lu stays multisample (no resolve target to draw into) beside a "
					"single-sample one; the pass is refused for its sample counts\n", (unsigned long)i);
			}
			continue;
		}
		if (n == nil) {
			n = [[d copy] autorelease];
		}
		nc = [[n colorAttachments] objectAtIndexedSubscript:i];
		[nc setTexture:r];
		[nc setLevel:[c resolveLevel]];
		[nc setSlice:[c resolveSlice]];
		[nc setDepthPlane:[c resolveDepthPlane]];
		[nc setResolveTexture:nil];
		[nc setStoreAction:a == MTLStoreActionUnknown ? MTLStoreActionUnknown : MTLStoreActionStore];
		*subst |= 1u << i;
	}
	if ([dt isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)dt hmMsWanted] > 1) {   /* (GPU-15/GPU-16) depth resolve on 1x stand-in */
		MTLRenderPassDepthAttachmentDescriptor *da = [d depthAttachment];
		const MTLStoreAction daAct = [da storeAction];
		if (daAct == MTLStoreActionMultisampleResolve || daAct == MTLStoreActionStoreAndMultisampleResolve) {
			id dr = [da resolveTexture];
			if (n == nil) n = [[d copy] autorelease];
			MTLRenderPassDepthAttachmentDescriptor *nda = [n depthAttachment];
			if ([dr isKindOfClass:[HakiosMetalTexture class]] && hakios_metal_texture_samples([(HakiosMetalTexture *)dr hakiosTexture]) == 1) {
				[nda setTexture:dr];
				[nda setLevel:[da resolveLevel]];
				[nda setSlice:[da resolveSlice]];
				[nda setResolveTexture:nil];
				[nda setStoreAction:MTLStoreActionStore];
			} else {
				[nda setResolveTexture:nil];
				[nda setStoreAction:daAct == MTLStoreActionStoreAndMultisampleResolve ? MTLStoreActionStore : MTLStoreActionDontCare];
			}
		}
	}
	{
		static int told;

		if (told++ < 4) {
			hm_print("msaa fallback: a pass with a single-sample stand-in drawn with one sample; colour attachments drawn into "
				 "their resolve targets: %#x\n", *subst);
		}
	}
	return n != nil ? n : d;
}

BOOL
hm_ms_substituted(id encoder, NSUInteger index)
{
	NSNumber *m = objc_getAssociatedObject(encoder, &hm_ms_subst_key);

	return m != nil && index < 8 && (([m unsignedIntValue] >> index) & 1) != 0;
}

static void
hm_memless_note(MTLRenderPassDescriptor *d)
{
	static uint64_t seen[64];
	static unsigned count;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

	for (NSUInteger i = 0; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[d colorAttachments] objectAtIndexedSubscript:i];
		id t = c != nil ? [c texture] : nil;
		uint64_t key;
		int known = 0;

		if (t == nil || ![t isKindOfClass:[HakiosMetalTexture class]] || !hakios_metal_texture_memoryless([(HakiosMetalTexture *)t hakiosTexture])) continue;
		key = (uint64_t)i | (uint64_t)[c loadAction] << 4 | (uint64_t)[c storeAction] << 8 | (uint64_t)[t pixelFormat] << 12 |
		      (uint64_t)([t width] & 0xffff) << 24 | (uint64_t)([t height] & 0xffff) << 40 | 1ull << 63;
		pthread_mutex_lock(&lock);
		for (unsigned k = 0; k < count; k++) known |= seen[k] == key;
		if (!known && count < 64) seen[count++] = key;
		pthread_mutex_unlock(&lock);
		if (known || count >= 64) continue;
		hm_print("memless: a pass names memoryless colour attachment %lu (%lux%lu, format %lu): load %lu, store %lu; attachment 0 %s %lux%lu "
			 "storage %lu load %lu store %lu\n", (unsigned long)i, (unsigned long)[t width], (unsigned long)[t height],
			 (unsigned long)[t pixelFormat], (unsigned long)[c loadAction], (unsigned long)[c storeAction],
			 [[d colorAttachments][0] texture] != nil ? "is" : "is none", (unsigned long)[[[d colorAttachments][0] texture] width],
			 (unsigned long)[[[d colorAttachments][0] texture] height], (unsigned long)[[[d colorAttachments][0] texture] storageMode],
			 (unsigned long)[[d colorAttachments][0] loadAction], (unsigned long)[[d colorAttachments][0] storeAction]);
	}
}

static BOOL
hm_read_render_pass(MTLRenderPassDescriptor *d, struct hakios_metal_render_pass *pass, HakiosMetalTexture **texture, char *why, size_t size)
{
	MTLRenderPassColorAttachmentDescriptor *c0;
	id t0, depth, stencil;
	MTLClearColor clear;

	memset(pass, 0, sizeof(*pass));
	*texture = nil;
	if (d == nil || ![d isKindOfClass:[MTLRenderPassDescriptor class]]) {
		snprintf(why, size, "the pass descriptor is %s, not an MTLRenderPassDescriptor", d != nil ? class_getName(object_getClass(d)) : "nil");
		return NO;
	}
	c0 = [[d colorAttachments] objectAtIndexedSubscript:0];
	t0 = c0 != nil ? [c0 texture] : nil;   /* nil: a pass of depth alone, or one whose first target is a later index */
	/* the targets past 0, read as attachment 0 is (hakios-metal draws into the ones the function writes and clears the
	 * ones that ask for a Clear; the ones it does not write it leaves as they are) */
	for (NSUInteger i = 1; i < 8; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = [[d colorAttachments] objectAtIndexedSubscript:i];
		id t = c != nil ? [c texture] : nil;

		if (t == nil) {
			continue;
		}
		if (![t isKindOfClass:[HakiosMetalTexture class]] || ([t usage] & MTLTextureUsageRenderTarget) == 0) {
			snprintf(why, size, "colour attachment %lu is a %s%s", (unsigned long)i, class_getName(object_getClass(t)),
				 [t isKindOfClass:[HakiosMetalTexture class]] ? " made without MTLTextureUsageRenderTarget" : ", not a texture of this device");
			return NO;
		}
		/* (a 2D array's layer or a cube's face is its slice, a 3D texture's plane its depth plane: hakios-metal draws
		 * into that one, and refuses one past the texture's) */
		{
			MTLClearColor cc = [c clearColor];
			struct hakios_metal_color_attachment *m = &pass->more[i - 1];
			unsigned store;

			if (!hm_store_of(c, i, &store, why, size)) {
				return NO;
			}
			m->texture = [(HakiosMetalTexture *)t hakiosTexture];
			m->level = (unsigned)[c level];
			m->slice = (unsigned)([t textureType] == MTLTextureType3D ? [c depthPlane] : [c slice]);
			m->load_action = (unsigned)[c loadAction];
			m->store_action = store;
			m->clear_color[0] = cc.red;
			m->clear_color[1] = cc.green;
			m->clear_color[2] = cc.blue;
			m->clear_color[3] = cc.alpha;
		}
	}
	if (t0 != nil && ![t0 isKindOfClass:[HakiosMetalTexture class]]) {
		snprintf(why, size, "the texture of colour attachment 0 is a %s, not a texture of this device", class_getName(object_getClass(t0)));
		return NO;
	}
	if (t0 != nil && ([t0 usage] & MTLTextureUsageRenderTarget) == 0) {
		snprintf(why, size, "the texture of colour attachment 0 was made with usage %#lx, without MTLTextureUsageRenderTarget (4); a "
			 "draw into it is refused", (unsigned long)[t0 usage]);
		return NO;
	}
	/* (colour attachment 0's slice or depth plane as the others', below) */
	if (t0 != nil && !hm_store_of(c0, 0, &pass->store_action, why, size)) {
		return NO;
	}
	if ([c0 storeAction] == MTLStoreActionCustomSampleDepthStore) {
		snprintf(why, size, "colour attachment 0 has store action CustomSampleDepthStore (5), a depth store action, on a colour attachment");
		return NO;
	}
	if ([c0 storeActionOptions] != MTLStoreActionOptionNone) {
		HM_ONCE("a colour attachment carries store action options %#lx (custom sample positions); one sample here, nothing to position\n",
			(unsigned long)[c0 storeActionOptions]);
	}
	depth = [[d depthAttachment] texture];
	stencil = [[d stencilAttachment] texture];
	if (stencil != nil && stencil != depth) {
		snprintf(why, size, "a stencil attachment (%s) that is not the depth attachment's texture; the stencil served is the S8 "
			 "plane of the one Depth32Float_Stencil8 texture both name", class_getName(object_getClass(stencil)));
		return NO;
	}
	if (depth != nil && ![depth isKindOfClass:[HakiosMetalTexture class]]) {
		snprintf(why, size, "the depth attachment is a %s, not a texture of this device", class_getName(object_getClass(depth)));
		return NO;
	}
	if ([d visibilityResultBuffer] != nil) {
		/* occlusion queries: each draw's -setVisibilityResultMode:offset: counts into it (hakios-metal's draw) */
		if (![[d visibilityResultBuffer] isKindOfClass:[HakiosMetalBuffer class]]) {
			snprintf(why, size, "the visibility result buffer is a %s, not a buffer of this device",
				 class_getName(object_getClass([d visibilityResultBuffer])));
			return NO;
		}
		pass->visibility = [(HakiosMetalBuffer *)[d visibilityResultBuffer] hakiosBuffer];
	}
	if ([d renderTargetArrayLength] > 1) {
		snprintf(why, size, "renderTargetArrayLength %lu (layered rendering); one layer is served", (unsigned long)[d renderTargetArrayLength]);
		return NO;
	}
	if ([d defaultRasterSampleCount] > 1) {
		snprintf(why, size, "defaultRasterSampleCount %lu; one sample is served", (unsigned long)[d defaultRasterSampleCount]);
		return NO;
	}
	if ([d rasterizationRateMap] != nil) {
		snprintf(why, size, "a rasterization rate map is set (variable rate shading); not served");
		return NO;
	}
	if ([d imageblockSampleLength] != 0 || [d threadgroupMemoryLength] != 0 || [d tileWidth] != 0 || [d tileHeight] != 0) {
		HM_ONCE("a render pass asks for tile shading state (imageblock %lu bytes, threadgroup memory %lu, tile %lux%lu); this GPU has no "
			"tile memory and no tile pipeline can be made, so the numbers decide nothing\n", (unsigned long)[d imageblockSampleLength],
			(unsigned long)[d threadgroupMemoryLength], (unsigned long)[d tileWidth], (unsigned long)[d tileHeight]);
	}
	/* Unknown (4) is Metal's "decided later by -setColorStoreAction:"; until then it is a store, which is what sysmem does
	 * anyway: the RB writes the memory as it draws, there is no tile to store from */
	if (t0 == nil && depth == nil && pass->more[0].texture == NULL && pass->more[1].texture == NULL && pass->more[2].texture == NULL &&
	    pass->more[3].texture == NULL && pass->more[4].texture == NULL && pass->more[5].texture == NULL && pass->more[6].texture == NULL) {
		snprintf(why, size, "the pass has no attachment at all (no colour texture, no depth); nothing to draw into");
		return NO;
	}
	pass->color0 = t0 != nil ? [(HakiosMetalTexture *)t0 hakiosTexture] : NULL;
	pass->color0_level = (unsigned)[c0 level];   /* the core refuses a level past the texture's, with the numbers */
	pass->color0_slice = t0 != nil ? (unsigned)([t0 textureType] == MTLTextureType3D ? [c0 depthPlane] : [c0 slice]) : 0;
	/* (with no texture at 0 its actions say nothing; a Load spends no Clear on an attachment that is not there) */
	pass->load_action = t0 != nil ? (unsigned)[c0 loadAction] : (unsigned)MTLLoadActionLoad;
	if (t0 != nil && hm_timeline_on() && [t0 width] >= 1000 && [t0 height] >= 2000) {
		static unsigned seen[3], told, formats[8][2];
		if (pass->load_action < 3) seen[pass->load_action]++;
		for (unsigned f = 0; f < 8; f++) {
			if (formats[f][0] == (unsigned)[t0 pixelFormat] || formats[f][1] == 0) {
				formats[f][0] = (unsigned)[t0 pixelFormat];
				formats[f][1]++;
				break;
			}
		}
		static unsigned acts[3][2];
		if (pass->more[0].texture != NULL && pass->more[0].load_action < 3) acts[pass->more[0].load_action][pass->more[0].store_action ? 1 : 0]++;
		if (told % 200 == 199) {
			hm_print("timeline: attachment 1's load/store: dontcare %u/%u, load %u/%u, clear %u/%u (not stored/stored)\n", acts[0][0], acts[0][1], acts[1][0],
				 acts[1][1], acts[2][0], acts[2][1]);
		}
		static unsigned more[4];
		unsigned extra = 0;
		for (unsigned i = 0; i < 7; i++) extra += pass->more[i].texture != NULL;
		more[extra < 3 ? extra : 3]++;
		if (told % 200 == 199) hm_print("timeline: full-screen passes with 0, 1, 2, 3+ more colour attachments: %u %u %u %u\n", more[0], more[1], more[2], more[3]);
		if (++told % 200 == 0) {
			hm_print("timeline: full-screen passes by load action: dontcare %u load %u clear %u; by format: %u x%u, %u x%u, %u x%u, %u x%u\n", seen[0], seen[1],
				 seen[2], formats[0][0], formats[0][1], formats[1][0], formats[1][1], formats[2][0], formats[2][1], formats[3][0], formats[3][1]);
		}
	}
	/* (pass->store_action is hm_store_of's, read above with the resolve) */
	clear = [c0 clearColor];
	pass->clear_color[0] = clear.red;
	pass->clear_color[1] = clear.green;
	pass->clear_color[2] = clear.blue;
	pass->clear_color[3] = clear.alpha;
	if (depth != nil) {
		/* the depth attachment: Metal's actions passed through (Unknown, 4, is a store until -setDepthStoreAction: says
		 * otherwise, as for colour), the clear depth read only for a Clear; hakios-metal judges the format and size */
		MTLRenderPassDepthAttachmentDescriptor *da = [d depthAttachment];

		pass->depth = [(HakiosMetalTexture *)depth hakiosTexture];
		pass->depth_level = (unsigned)[da level];   /* the core refuses one past the texture's */
		pass->depth_slice = (unsigned)[da slice];   /* a depth 2D array's layer (a shadow cascade); the core refuses one past them */
		pass->depth_load_action = (unsigned)[da loadAction];
		pass->depth_store_action = [da storeAction] == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)[da storeAction];
		pass->clear_depth = [da clearDepth];
	}
	if (stencil != nil) {
		MTLRenderPassStencilAttachmentDescriptor *sa = [d stencilAttachment];

		pass->stencil = [(HakiosMetalTexture *)stencil hakiosTexture];
		pass->stencil_load_action = (unsigned)[sa loadAction];
		pass->stencil_store_action = [sa storeAction] == MTLStoreActionUnknown ? (unsigned)MTLStoreActionStore : (unsigned)[sa storeAction];
		pass->clear_stencil = [sa clearStencil] & 0xff;
	}
	pass->rotation = t0 != nil ? [t0 hakiosDirectRotation] : 0;   /* (DSP-15) */
	if ((pass->rotation == 1 || pass->rotation == 3) && pass->color0 != NULL) {
		const unsigned pw = hakios_metal_texture_width(pass->color0);
		const unsigned ph = hakios_metal_texture_height(pass->color0);
		if (pw != ph) {
			for (NSUInteger i = 1; i < 8; i++) {
				if (pass->more[i - 1].texture == NULL) continue;
				HakiosMetalTexture *mt = (HakiosMetalTexture *)[[[d colorAttachments] objectAtIndexedSubscript:i] texture];
				if (mt == nil || [mt hakiosDirectRotation] != 0) continue;
				const unsigned mw = hakios_metal_texture_width(pass->more[i - 1].texture);
				const unsigned mh = hakios_metal_texture_height(pass->more[i - 1].texture);
				if (mw >= ph && mh >= pw && (mw < pw || mh < ph)) {
					hakios_metal_texture *tt = [mt hakiosTransposedTexture];
					if (tt != NULL) {
						pass->more[i - 1].texture = tt;
						HM_ONCE("DSP-15: transposed color%lu attachment %ux%u -> %ux%u for direct rotation %u\n",
							(unsigned long)i, mw, mh, mh, mw, pass->rotation);
					}
				}
			}
			if (pass->depth != NULL && depth != nil && [(HakiosMetalTexture *)depth hakiosDirectRotation] == 0) {
				const unsigned dw = hakios_metal_texture_width(pass->depth);
				const unsigned dh = hakios_metal_texture_height(pass->depth);
				if (dw >= ph && dh >= pw && (dw < pw || dh < ph)) {
					hakios_metal_texture *td = [(HakiosMetalTexture *)depth hakiosTransposedTexture];
					if (td != NULL) {
						pass->depth = td;
						if (pass->stencil != NULL && stencil == depth) pass->stencil = td;
						HM_ONCE("DSP-15: transposed depth%s attachment %ux%u -> %ux%u for direct rotation %u\n",
							pass->stencil != NULL ? "/stencil" : "", dw, dh, dh, dw, pass->rotation);
					}
				}
			}
		}
	}
	if (hm_memless_log_on()) hm_memless_note(d);   /* (redfin memless) */
	*texture = t0;
	return YES;
}

/* whether a pass still owes a Clear -- of any colour attachment or of the depth -- and its Clears spent (made Loads) once
 * a draw or the pass's own clear has recorded them: one fill per attachment and pass, however many draws follow */
BOOL
hm_owes_clear(const struct hakios_metal_render_pass *pass)
{
	if (pass->load_action == (unsigned)MTLLoadActionClear || (pass->depth != NULL && pass->depth_load_action == (unsigned)MTLLoadActionClear) ||
	    (pass->stencil != NULL && pass->stencil_load_action == (unsigned)MTLLoadActionClear)) {
		return YES;
	}
	for (int i = 0; i < 7; i++) {
		if (pass->more[i].texture != NULL && pass->more[i].load_action == (unsigned)MTLLoadActionClear) {
			return YES;
		}
	}
	return NO;
}

void
hm_spend_clears(struct hakios_metal_render_pass *pass)
{
	pass->load_action = (unsigned)MTLLoadActionLoad;
	pass->depth_load_action = (unsigned)MTLLoadActionLoad;
	pass->stencil_load_action = (unsigned)MTLLoadActionLoad;
	for (int i = 0; i < 7; i++) {
		pass->more[i].load_action = (unsigned)MTLLoadActionLoad;
	}
}

/* A surface drawn into through a copy of its rows (-hakiosShadow:): the copy as the surface is now, for a Load, and
 * what the pass drew back into the surface once the command buffer is done -- as for a kernel's writes */
static void
hm_shadow_targets(MTLRenderPassDescriptor *d, id<MTLCommandBuffer> cb)
{
	for (NSUInteger i = 0; i < 8; i++) {
		id t = [[[d colorAttachments] objectAtIndexedSubscript:i] texture];

		if (t != nil && [t isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)t hakiosIsTurned]) {
			if ([[[d colorAttachments] objectAtIndexedSubscript:i] loadAction] == MTLLoadActionLoad) {   /* (redfin hmv4) HM_ROTFIX */
				[(HakiosMetalTexture *)t hakiosRefreshTurned:[(HakiosMetalCommandBuffer *)cb hakiosCommandBuffer]];
			} else {
				[(HakiosMetalTexture *)t hakiosMarkTurnedCurrent];   /* (DSP-14) */
			}
			[(HakiosMetalCommandBuffer *)cb hakiosTurnAtCommit:t];
			continue;
		}
		if (t != nil && [t isKindOfClass:[HakiosMetalTexture class]] && [(HakiosMetalTexture *)t iosurface] != NULL) {
			hm_surface_gen(IOSurfaceGetID([(HakiosMetalTexture *)t iosurface]), 1);   /* (redfin hmv4) a pass straight into a surface */
			[(HakiosMetalTexture *)t hmPlaneWritten:(id)cb];   /* (ws-hm-planes) */
		}
		if (t == nil || ![t isKindOfClass:[HakiosMetalTexture class]] || ![(HakiosMetalTexture *)t hakiosIsShadow]) {
			continue;
		}
		[(HakiosMetalTexture *)t hakiosRefreshShadow];
		[(HakiosMetalTexture *)t hakiosShadowUse:(id)cb writer:YES];   /* (redfin hmv12) HM_SHADOW_WAIT */
		if (hm_wb_sync()) {   /* (ws-hm-alib) HM_WB_SYNC */
			[(HakiosMetalCommandBuffer *)cb hakiosAddWriteBack:t blit:NO];
		} else {
			HakiosMetalTexture *drawn = [(HakiosMetalTexture *)t retain];

			[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
				[drawn hakiosWriteBackShadowFrom:(id)done];   /* (redfin hmv12) */
				[drawn release];
			}];
		}
	}
}

/* A pass that cannot be served ends the command buffer in error and gives NO encoder: a caller then sends its draws
 * to nil, and -commit reports the sentence. (The alternative, an encoder that fails its draws one by one, was measured
 * no clearer in the earlier plug-in, and a nil texture in a drawable was what cost it most -- here the nil is said.) */
- (id)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor
{
	HMT(HMT_PASS, self);   /* (redfin hm-trace) */
	struct hakios_metal_render_pass pass;
	HakiosMetalTexture *texture = nil;
	char why[256];

	unsigned hmMsSubst = 0;

	descriptor = hm_msaa_pass(descriptor, &hmMsSubst);   /* (ws-hm-camfix) HM_MSAA_FALLBACK */
	if (!hm_read_render_pass(descriptor, &pass, &texture, why, sizeof(why))) {
		hm_print("refused: a render pass: %s; the command buffer is failed and no encoder is returned\n", why);
		hakios_metal_cb_refuse(_cb, why);
		return nil;
	}
	{
		hm_perf_begin(_cb, 1);   /* (ws-hm-perf) HM_PERF */
		HakiosMetalRenderCommandEncoder *encoder = [[[HakiosMetalRenderCommandEncoder alloc] initWithHakiosCommandBuffer:self pass:&pass
													     colorTexture:texture] autorelease];

		hm_shadow_targets(descriptor, (id<MTLCommandBuffer>)self);
		if (hm_frame_target(texture)) _hmFrame = YES;   /* (redfin hmv3) */

		[encoder hakiosTakeResolves:descriptor];   /* hm_read_render_pass judged them */
		if (hmMsSubst != 0) {   /* (ws-hm-camfix) */
			objc_setAssociatedObject(encoder, &hm_ms_subst_key, [NSNumber numberWithUnsignedInt:hmMsSubst], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		}
		return encoder;
	}
}

/* a parallel encoder splits one pass across threads, each sub-encoder its own object (HakiosMetalParallelRenderCommandEncoder) */
- (id)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)descriptor
{
	HMT(HMT_PASS, self);   /* (redfin hm-trace) */
	struct hakios_metal_render_pass pass;
	HakiosMetalTexture *texture = nil;
	char why[256];

	unsigned hmMsSubst = 0;

	descriptor = hm_msaa_pass(descriptor, &hmMsSubst);   /* (ws-hm-camfix) HM_MSAA_FALLBACK (resolves set in-pass: refused, as before) */
	if (!hm_read_render_pass(descriptor, &pass, &texture, why, sizeof(why))) {
		hm_print("refused: a parallel render pass: %s; the command buffer is failed and no encoder is returned\n", why);
		hakios_metal_cb_refuse(_cb, why);
		return nil;
	}
	hm_shadow_targets(descriptor, (id<MTLCommandBuffer>)self);
	return [[[HakiosMetalParallelRenderCommandEncoder alloc] initWithHakiosCommandBuffer:self pass:&pass colorTexture:texture
											descriptor:descriptor] autorelease];
}

- (id)resourceStateCommandEncoder
{
	hm_refusal(self, _cmd, "has no sparse textures to map; it returns nil");
	return nil;
}

- (id)accelerationStructureCommandEncoder
{
	hm_refusal(self, _cmd, "has no ray tracing; it returns nil");
	return nil;
}

/* --- ordering --- */

/* Metal's -enqueue reserves this buffer's place in the queue's order before it is committed. hakios-metal runs
 * command buffers in COMMIT order, so a buffer enqueued first and committed second runs second: said once, because
 * that is the one case where the order an application asked for is not the order it gets. */
- (void)enqueue
{
	HM_ONCE("a command buffer was enqueued; this plug-in runs command buffers in the order they are COMMITTED, so a "
		"place reserved by enqueue is not kept\n");
}

/*
 * The work goes to the GPU here. hakios_metal_cb_commit submits synchronously (the status is 'scheduled' when it
 * returns) and runs the one callback on the queue's thread after completion or error -- or on THIS thread, inside
 * the call, for a buffer whose recording already failed, which is why nothing after the call assumes the callback has
 * not run yet. The object is retained across its own flight and released by the callback, so a buffer an application
 * released right after -commit lives until its handlers have run, as Metal's do.
 */
/*
 * boot-arg metal_fps (a diagnostic): every two seconds of a process's command buffers, how many frames it presented, how
 * many buffers it committed, how long the GPU was busy with them, how long -commit kept the caller's thread and how
 * long a buffer took from commit to completion. Which of the three is near the two seconds says where a low frame
 * rate comes from: the GPU, the driver's own work on the caller's thread, or the waiting between them.
 */
static struct {
	pthread_mutex_t lock;
	double since;
	unsigned presents, buffers;
	double gpu, commit, latency, latencyMax;
	unsigned passes, draws, dispatches, copies, gmemPasses, tiles;
	double shadowIn, shadowOut;   /* seconds in surface copies: taken from the surface, written back into it */
	unsigned shadowIns, shadowOuts;
	struct { unsigned kind, width, height, draws, tiles; double us; char why[96]; } slowest[4];   /* the slowest passes of the period (WHY: a sysmem pass's reason) */
	double passUs;                /* all passes timed, together */
	char gmemWhy[160];            /* the last reason a pass stayed in sysmem */
	struct { char name[96]; unsigned count; double us; } programs[48];   /* metal_fps=draws: GPU time by program */
	BOOL heavyShown;              /* metal_fps=draws: a heavy pass's draws printed this period */
	/* the gaps between one commit and the next, where something moves (under 0.25 s): on time for 60 Hz (20 ms at
	 * most), a frame missed (to 50), a stall (past 50) -- what a user sees as smooth or not, which the GPU's busy
	 * time alone does not say */
	double lastCommit;
	unsigned gapsOnTime, gapsLate, gapsStall;
	double encode, encodeMax;
	unsigned held;
	double waited;
	unsigned waits;
	double drawCpu, coreCpu;
	unsigned drawCalls;
	unsigned drawsOn[8];   /* the draw calls on each processor (TPIDR_EL0's number), and their time there */
	double drawUsOn[8];
	uint64_t lastTpidr;
	double sampledBytes[6];   /* metal_fps=timeline: the bound fragment textures' sizes, by hakiosStorageKind */
	struct { unsigned w, h, origin; double bytes; } bySize[16];
} hm_fps = { PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {{0, 0, 0, 0, 0, 0}}, 0, "", {{"", 0, 0}}, NO, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {0}, {0}, 0, {0}, {{0, 0, 0, 0}} };

/* boot-arg metal_gmem=1: tiled rendering (render::Options::gmem) for a pass that can have it, GMEM or sysmem chosen by
 * what each cost such passes before (hakios_metal_cb_set_gmem_tuned). Off by default: for CoreAnimation it won nothing
 * -- a pass of 23 draws took the GPU 5 ms in GMEM against 0.13 in sysmem, and SpringBoard's tour as a whole 7.1 ms a
 * command buffer against 6.5 -- since its passes touch little of the screen and read it back through framebuffer fetch,
 * which the texture unit does from GMEM at a quarter of its rate from memory. A game blending whole screens gains. */
static BOOL
hm_gmem_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_gmem=1") != NULL;
	}
	return on != 0;
}

/* metal_fps=draws: each draw of a sysmem pass timed alone, by program (only sysmem passes are: without metal_gmem=1) */
static BOOL
hm_fps_draws(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps=draws") != NULL;
	}
	return on != 0;
}

/* boot-arg metal_gmem_off=N: GMEM's refinements off by the bits of N (hakios_metal_cb_set_gmem_off; 8: the choice of GMEM
 * or sysmem by what each costs, hakios_metal_cb_set_gmem_tuned; 16: the hardware's binning,
 * hakios_metal_cb_set_gmem_binning; 32: every fragment texture the null one, wrong pictures but each draw's time without
 * its texture reads, hakios_metal_cb_set_null_fs_textures), for a bisect */
static unsigned
hm_gmem_off(void)
{
	static int bits = -1;

	if (bits < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		bits = 0;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_gmem_off=")) != NULL) {
			bits = atoi(at + strlen("metal_gmem_off="));
		}
	}
	return (unsigned)bits;
}

/* boot-arg metal_gmem_draws=N: GMEM for a pass whose like had at least N draws in the frame before
 * (hakios_metal_cb_set_gmem_min_draws), sysmem for the rest; 56 when not given, 0 turns it off. SpringBoard's tour: its
 * heavy passes in GMEM 14 ms where 80 draws took 12 to 32 in sysmem, 18 where 141 took 19 to 23, the light ones left
 * in sysmem, the GPU's whole time the same (4.48 s against 4.43). */
static unsigned
hm_gmem_draws(void)
{
	static int draws = -1;

	if (draws < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		const char *at;

		draws = 56;
		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "metal_gmem_draws=")) != NULL) {
			draws = atoi(at + strlen("metal_gmem_draws="));
		}
	}
	return (unsigned)draws;
}

BOOL
hm_fps_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = hm_prof_level() >= 1 || (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps") != NULL);   /* (redfin hmv2) HM_PROF */
	}
	return on != 0;
}

/* one buffer done (GPU seconds, commit-to-completion seconds, what it held) or one frame presented (present set) */
/* (redfin hm-int4) HM_POOL_LOG: this process's GPU memory by kind (hakios_metal_pool_stats), every N s at most; FORCE: now */
void
hm_pool_note(double now, int force)
{
	static double every = -1, last = 0;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

	if (every < 0) {
		const char *e = getenv("HM_POOL_LOG");
		every = e != NULL ? atof(e) : 0;
	}
	if (!force && (every <= 0 || now - last < every)) return;
	pthread_mutex_lock(&lock);
	if (!force && now - last < every) {
		pthread_mutex_unlock(&lock);
		return;
	}
	last = now;
	pthread_mutex_unlock(&lock);
	unsigned long long s[8];
	hakios_metal_pool_stats(s);
	const unsigned long long known = s[0] + s[1] + s[2] + s[3] + s[4] + s[5];
	hm_print("pool: %.1f MB: app %.1f, textures %.1f, pieces %.1f (free %.1f), programs %.1f, private %.1f, tables %.1f, command streams %.1f\n",
		 s[7] / 1048576.0, s[0] / 1048576.0, s[1] / 1048576.0, s[2] / 1048576.0, s[6] / 1048576.0, s[3] / 1048576.0, s[4] / 1048576.0,
		 s[5] / 1048576.0, s[7] > known ? (s[7] - known) / 1048576.0 : 0.0);
}

static void
hm_fps_note(BOOL present, double gpu, double latency, hakios_metal_cb *cb)
{
	const double now = hm_now();

	hm_pool_note(now, 0);   /* (redfin hm-int4) HM_POOL_LOG */
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	if (hm_fps.since == 0) {
		hm_fps.since = now;
	}
	hm_prof_note(cb, gpu, present);   /* (redfin hmv2) HM_PROF=2 */
	if (present) {
		hm_fps.presents++;
	} else {
		hm_fps.buffers++;
		hm_fps.gpu += gpu;
		hm_fps.latency += latency;
		hm_fps.latencyMax = MAX(hm_fps.latencyMax, latency);
		if (cb != NULL) {
			unsigned passes = 0, draws = 0, dispatches = 0, copies = 0, clears = 0;

			hakios_metal_cb_counts(cb, &passes, &draws, &dispatches, &copies, &clears);
			hm_fps.passes += passes + copies + clears + dispatches;
			hm_fps.draws += draws;
			hm_fps.dispatches += dispatches;
			hm_fps.copies += copies + clears;
			{
				unsigned gp = 0, tl = 0;

				hakios_metal_cb_gmem_counts(cb, &gp, &tl);
				hm_fps.gmemPasses += gp;
				hm_fps.tiles += tl;
				if (hakios_metal_cb_gmem_refusal(cb)[0] != 0) {
					strlcpy(hm_fps.gmemWhy, hakios_metal_cb_gmem_refusal(cb), sizeof(hm_fps.gmemWhy));
				}
			}
			/* (diagnostic, metal_fps=passes) every pass of one command buffer in 200 that took the GPU 4 ms or more: what a
			 * frame in motion is made of, pass by pass */
			{
				static int passesOn = -1;
				static unsigned seen;
				if (passesOn < 0) {
					char args[1024] = "";
					size_t size = sizeof(args) - 1;
					passesOn = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps=passes") != NULL;
				}
				int n = passesOn ? hakios_metal_cb_pass_time(cb, 0, NULL, NULL, NULL, NULL, NULL) : 0;
				double total = 0, us;
				unsigned kind, width, height, draws;
				for (int i = 0; i < n; i++) {
					hakios_metal_cb_pass_time(cb, (unsigned)i, &kind, &width, &height, &draws, &us);
					total += us;
				}
				if (n > 0 && total >= 4000 && seen++ % 200 == 0) {
					hm_print("passes: %d passes, %.2f ms on the GPU\n", n, total / 1e3);
					for (int i = 0; i < n; i++) {
						hakios_metal_cb_pass_time(cb, (unsigned)i, &kind, &width, &height, &draws, &us);
						unsigned attached = 0, touched = 0;
						hakios_metal_cb_pass_attachments(cb, (unsigned)i, &attached, &touched);
						hm_print("passes:   %2d kind %u %ux%u draws %u tiles %d attached %#x touched %#x %.3f ms\n", i, kind, width, height,
							 draws, hakios_metal_cb_pass_tiles(cb, (unsigned)i), attached, touched, us / 1e3);
					}
				}
			}
			/* the draws of the slowest pass over 20 ms, once a period: what a heavy frame is made of */
			/* (and with metal_fps=timeline every pass of a few draws over 8 ms, 15 of them: a few draws that cost so much
			 * are a shader's doing, not the pass's) */
			static unsigned fewShown;
			if (hm_fps_draws() && (!hm_fps.heavyShown || hm_timeline_on())) {
				unsigned slow = 0, kind, width, height, draws, slowDraws = 0;
				double slowUs = 0, us;
				int n = hakios_metal_cb_pass_time(cb, 0, NULL, NULL, NULL, NULL, NULL);

				for (int i = 0; i < n; i++) {
					hakios_metal_cb_pass_time(cb, (unsigned)i, &kind, &width, &height, &draws, &us);
					if (us > slowUs) slowUs = us, slow = (unsigned)i, slowDraws = draws;
				}
				const BOOL few = hm_timeline_on() && slowUs > 8000 && slowDraws <= 20 && fewShown < 15;
				fewShown += few ? 1 : 0;
				/* (metal_fps=mainpass: the draws of a pass of 40 draws or more over 4 ms, 6 of them -- a frame in motion's
				 * full-screen pass, which is under the 20 ms a heavy pass is shown from) */
				static int mainOn = -1;
				static unsigned mainShown;
				if (mainOn < 0) {
					char args[1024] = "";
					size_t size = sizeof(args) - 1;
					mainOn = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps=mainpass") != NULL;
				}
				const BOOL main = mainOn && slowUs > 4000 && slowDraws >= 40 && mainShown < 6;
				mainShown += main ? 1 : 0;
				if ((slowUs > 20000 && !hm_fps.heavyShown) || few || main) {
					hm_fps.heavyShown = YES;
					hm_print("fps: ... a heavy pass, %.1f ms%s%s; its draws:\n", slowUs / 1e3,
						 hakios_metal_cb_pass_sysmem_why(cb, slow)[0] != 0 ? ", in sysmem: " : "", hakios_metal_cb_pass_sysmem_why(cb, slow));
					for (unsigned i = 0;; i++) {
						const char *name = NULL;
						unsigned pass, area[4];
						double dus = 0;

						if (hakios_metal_cb_draw_place(cb, i, &pass, area) <= (int)i || hakios_metal_cb_draw_time(cb, i, &name, &dus) <= (int)i) {
							break;
						}
						if (pass == slow) {
							hm_print("fps: ...   %s %.0f us over %ux%u at (%u,%u)\n", name, dus, area[2] - area[0] + 1, area[3] - area[1] + 1, area[0], area[1]);
						}
					}
				}
			}
			for (unsigned i = 0; hm_fps_draws(); i++) {
				const char *name = NULL;
				double us = 0;
				int k;

				if (hakios_metal_cb_draw_time(cb, i, &name, &us) <= (int)i || name == NULL) {
					break;
				}
				for (k = 0; k < 48 && hm_fps.programs[k].name[0] != 0 && strcmp(hm_fps.programs[k].name, name) != 0; k++) {
				}
				if (k == 48) {
					continue;
				}
				if (hm_fps.programs[k].name[0] == 0) {
					strlcpy(hm_fps.programs[k].name, name, sizeof(hm_fps.programs[k].name));
				}
				hm_fps.programs[k].count++;
				hm_fps.programs[k].us += us;
			}
			/* metal_fps=timeline: a heavy buffer's every pass, the first 12 such buffers */
			static unsigned heavyListed;
			const BOOL listAll = gpu > 0.015 && heavyListed < 80 && hm_timeline_on();
			NSMutableString *all = listAll ? [NSMutableString string] : nil;

			heavyListed += listAll ? 1 : 0;
			for (unsigned i = 0;; i++) {
				unsigned kind, width, height, draws;
				double us;

				if (hakios_metal_cb_pass_time(cb, i, &kind, &width, &height, &draws, &us) <= (int)i) {
					if (all != nil) hm_print("timeline: a buffer of %.1f ms on the GPU:%s\n", gpu * 1e3, [all UTF8String]);
					break;
				}
				if (all != nil) {
					unsigned attached = 0, touched = 0;
					hakios_metal_cb_pass_attachments(cb, i, &attached, &touched);
					const char *sysWhy = hakios_metal_cb_pass_sysmem_why(cb, i);

					[all appendFormat:@" [%u %ux%u %u draws%@ %.2f ms]", kind, width, height, draws,
							  hakios_metal_cb_pass_tiles(cb, i) > 0 ? [NSString stringWithFormat:@" %d tiles (attachments %#x, touched %#x)",
														      hakios_metal_cb_pass_tiles(cb, i), attached, touched] :
							  kind == 0 && sysWhy[0] != 0 ? [NSString stringWithFormat:@" in sysmem: %s", sysWhy] : @"",
							  us / 1e3];
				}
				hm_fps.passUs += us;
				for (int k = 0; k < 4; k++) {
					if (us > hm_fps.slowest[k].us) {
						memmove(&hm_fps.slowest[k + 1], &hm_fps.slowest[k], (size_t)(3 - k) * sizeof(hm_fps.slowest[0]));
						hm_fps.slowest[k].kind = kind;
						hm_fps.slowest[k].width = width;
						hm_fps.slowest[k].height = height;
						hm_fps.slowest[k].draws = draws;
						hm_fps.slowest[k].tiles = (unsigned)MAX(hakios_metal_cb_pass_tiles(cb, i), 0);
						strlcpy(hm_fps.slowest[k].why, hakios_metal_cb_pass_sysmem_why(cb, i), sizeof(hm_fps.slowest[k].why));
						hm_fps.slowest[k].us = us;
						break;
					}
				}
			}
		}
	}
	if (now - hm_fps.since >= 2.0) {
		const double span = now - hm_fps.since;

		const double per = hm_fps.buffers ? (double)hm_fps.buffers : 1.0;

		hm_print("fps: %.1f frames/s over %.1f s (%u presented, %u command buffers); GPU busy %.0f ms (%.0f%%), -commit on the "
			 "caller's thread %.0f ms, commit to completion %.1f ms on average, %.1f at most; a buffer holds %.1f passes "
			 "(each with its flush and wait for idle), %.1f draws, %.1f dispatches, %.1f copies or clears; %.1f passes in GMEM "
			 "(%.1f tiles)\n",
			 hm_fps.presents / span, span, hm_fps.presents, hm_fps.buffers, hm_fps.gpu * 1e3, 100.0 * hm_fps.gpu / span,
			 hm_fps.commit * 1e3, hm_fps.buffers ? hm_fps.latency * 1e3 / hm_fps.buffers : 0.0, hm_fps.latencyMax * 1e3,
			 hm_fps.passes / per, hm_fps.draws / per, hm_fps.dispatches / per, hm_fps.copies / per, hm_fps.gmemPasses / per,
			 hm_fps.tiles / per);
		if (hm_fps.gapsOnTime + hm_fps.gapsLate + hm_fps.gapsStall != 0) {
			hm_print("fps: ... gaps between commits while something moves: %u on time (20 ms at most), %u a frame late (to 50 ms), "
				 "%u stalls (past 50); a buffer made to committed %.1f ms on average, %.1f at most; %u held for an event; "
				 "%u waits for completion, %.0f ms in them; %u draw calls, %.0f us of ours each (%.0f of them the core's)\n",
				 hm_fps.gapsOnTime, hm_fps.gapsLate, hm_fps.gapsStall, hm_fps.encode * 1e3 / per, hm_fps.encodeMax * 1e3, hm_fps.held,
				 hm_fps.waits, hm_fps.waited * 1e3, hm_fps.drawCalls, hm_fps.drawCalls ? hm_fps.drawCpu * 1e6 / hm_fps.drawCalls : 0.0,
				 hm_fps.drawCalls ? hm_fps.coreCpu * 1e6 / hm_fps.drawCalls : 0.0);
		}
		if (hm_sampling()) hm_sample_report();
		if (hm_timeline_on() && hm_fps.sampledBytes[0] + hm_fps.sampledBytes[1] + hm_fps.sampledBytes[2] + hm_fps.sampledBytes[3] + hm_fps.sampledBytes[4] +
		    hm_fps.sampledBytes[5] > 0) {
			hm_print("fps: ... textures bound to draws (MB, by their size): surfaces %.0f, shared %.0f, over buffers %.0f, private %.0f, memoryless %.0f, "
				 "compressed %.0f\n",
				 hm_fps.sampledBytes[0] / 1e6, hm_fps.sampledBytes[1] / 1e6, hm_fps.sampledBytes[2] / 1e6, hm_fps.sampledBytes[3] / 1e6,
				 hm_fps.sampledBytes[4] / 1e6, hm_fps.sampledBytes[5] / 1e6);
			memset(hm_fps.sampledBytes, 0, sizeof(hm_fps.sampledBytes));
			for (unsigned k = 0; k < 16 && hm_fps.bySize[k].bytes != 0; k++) {
				hm_print("fps: ... sampled: %ux%u origin %u: %.0f MB\n", hm_fps.bySize[k].w, hm_fps.bySize[k].h, hm_fps.bySize[k].origin,
					 hm_fps.bySize[k].bytes / 1e6);
			}
			memset(hm_fps.bySize, 0, sizeof(hm_fps.bySize));
		}
		{
			unsigned made, reused;
			unsigned long long bytes;

			hakios_metal_buffer_counts(&made, &reused, &bytes);
			hm_print("fps: ... buffers: %u made (%llu KB), %u taken again from the pool\n", made, bytes >> 10, reused);
		}
		if (hm_fps.drawCalls != 0) {
			char by[200] = "";
			size_t at = 0;

			for (unsigned c = 0; c < 8; c++) {
				if (hm_fps.drawsOn[c] != 0 && at < sizeof(by)) {
					at += (size_t)snprintf(by + at, sizeof(by) - at, " cpu%u %u at %.0f us", c, hm_fps.drawsOn[c], hm_fps.drawUsOn[c] / hm_fps.drawsOn[c]);
				}
			}
			hm_print("fps: ... draw calls by processor:%s (TPIDR_EL0 %#llx)\n", by, (unsigned long long)hm_fps.lastTpidr);
			memset(hm_fps.drawsOn, 0, sizeof(hm_fps.drawsOn));
			memset(hm_fps.drawUsOn, 0, sizeof(hm_fps.drawUsOn));
		}
		if (hm_fps.slowest[0].us > 0) {
			static const char *const kinds[] = {"draw", "copy", "clear", "dispatch"};
			char line[1024];
			size_t n = 0;

			for (int k = 0; k < 4 && hm_fps.slowest[k].us > 0 && n < sizeof(line) - 1; k++) {
				char tiles[128] = "";

				if (hm_fps.slowest[k].tiles != 0) {
					snprintf(tiles, sizeof(tiles), " in %u tiles", hm_fps.slowest[k].tiles);
				} else if (hm_fps.slowest[k].kind == 0 && hm_fps.slowest[k].why[0] != 0) {
					/* (why it stayed in sysmem: SpringBoard's "home" pass, 1127x2438 and 33 draws, did with no reason seen) */
					snprintf(tiles, sizeof(tiles), " in sysmem (%s)", hm_fps.slowest[k].why);
				}
				n += (size_t)snprintf(line + n, sizeof(line) - n, "%s %s %ux%u%s%u%s %.2f ms", k ? ";" : "",
						      kinds[hm_fps.slowest[k].kind & 3], hm_fps.slowest[k].width, hm_fps.slowest[k].height,
						      hm_fps.slowest[k].kind == 0 ? " draws " : " ", hm_fps.slowest[k].kind == 0 ? hm_fps.slowest[k].draws : 0,
						      tiles, hm_fps.slowest[k].us / 1e3);
				n = MIN(n, sizeof(line) - 1);   /* (snprintf says what it would have written: never past the line) */
			}
			hm_print("fps: ... passes timed by the GPU: %.0f ms in all; the slowest:%s\n", hm_fps.passUs / 1e3, line);
		}
		for (int shown = 0; shown < 8; shown++) {
			int best = -1;

			for (int k = 0; k < 48 && hm_fps.programs[k].name[0] != 0; k++) {
				if (hm_fps.programs[k].count != 0 && (best < 0 || hm_fps.programs[k].us > hm_fps.programs[best].us)) {
					best = k;
				}
			}
			if (best < 0) {
				break;
			}
			hm_print("fps: ... draws of %s: %u, %.2f ms on the GPU (%.0f us each)\n", hm_fps.programs[best].name,
				 hm_fps.programs[best].count, hm_fps.programs[best].us / 1e3, hm_fps.programs[best].us / hm_fps.programs[best].count);
			hm_fps.programs[best].count = 0;
		}
		memset(hm_fps.programs, 0, sizeof(hm_fps.programs));
		hm_fps.heavyShown = NO;
		if (hm_fps.gmemWhy[0] != 0) {
			hm_print("fps: ... a pass left in sysmem: %s\n", hm_fps.gmemWhy);
			hm_fps.gmemWhy[0] = 0;
		}
		memset(hm_fps.slowest, 0, sizeof(hm_fps.slowest));
		hm_fps.passUs = 0;
		if (hm_fps.shadowIns + hm_fps.shadowOuts != 0) {
			hm_print("fps: ... surface copies on the processor: %u taken from their surfaces in %.0f ms, %u written back in %.0f ms\n",
				 hm_fps.shadowIns, hm_fps.shadowIn * 1e3, hm_fps.shadowOuts, hm_fps.shadowOut * 1e3);
		}
		hm_fps.passes = hm_fps.draws = hm_fps.dispatches = hm_fps.copies = hm_fps.gmemPasses = hm_fps.tiles = 0;
		hm_fps.shadowIn = hm_fps.shadowOut = 0;
		hm_fps.shadowIns = hm_fps.shadowOuts = 0;
		hm_fps.since = now;
		hm_fps.presents = hm_fps.buffers = 0;
		hm_fps.gpu = hm_fps.commit = hm_fps.latency = hm_fps.latencyMax = 0;
		hm_fps.gapsOnTime = hm_fps.gapsLate = hm_fps.gapsStall = hm_fps.held = 0;
		hm_fps.encode = hm_fps.encodeMax = hm_fps.waited = 0;
		hm_fps.waits = hm_fps.drawCalls = 0;
		hm_fps.drawCpu = hm_fps.coreCpu = 0;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/* time spent copying a surface's rows into its copy (IN) or back (OUT) */
void
hm_fps_shadow(BOOL in, double seconds)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	if (in) {
		hm_fps.shadowIn += seconds;
		hm_fps.shadowIns++;
	} else {
		hm_fps.shadowOut += seconds;
		hm_fps.shadowOuts++;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/*
 * boot-arg metal_fps=sample (a diagnostic): where a draw call's time goes on this phone, sampled. A thread of its own
 * stops the thread that is inside a draw call every 200 us, reads its program counter and lets it go on; the counts by
 * function (dladdr) are printed with metal_fps's lines. The host's run of the same encoding takes 5 us a draw where
 * this phone took 40 on a fast core, so the difference is something the host does not show.
 */
volatile mach_port_t hm_sample_thread;   /* the thread inside a draw call, or 0 */
static uint64_t hm_samples[16384], hm_samplesBy[16384], hm_samplesBy2[16384];   /* the PC, and the first caller outside the system's libraries */
static volatile unsigned hm_sampled;

BOOL
hm_sampling(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps=sample") != NULL;
	}
	return on != 0;
}

void *
hm_sampler(void *unused)
{
	(void)unused;
	for (;;) {
		usleep(200);
		const mach_port_t t = hm_sample_thread;
		if (t == 0 || hm_sampled >= sizeof(hm_samples) / sizeof(hm_samples[0])) continue;
		if (thread_suspend(t) != KERN_SUCCESS) continue;
		arm_thread_state64_t st;
		mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
		if (thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&st, &n) == KERN_SUCCESS && hm_sample_thread == t) {
			/* (the frame chain, for the first return address in this plug-in: who called into the system) */
			static uintptr_t lo, hi;
			if (hi == 0) {
				Dl_info me;
				if (dladdr((const void *)hm_sampler, &me)) lo = (uintptr_t)me.dli_fbase, hi = lo + (64u << 20);
			}
			uint64_t by = 0, by2 = 0, fp = __darwin_arm_thread_state64_get_fp(st), lr = __darwin_arm_thread_state64_get_lr(st);
			if (lr >= lo && lr < hi) by = lr;
			for (int d = 0; d < 24 && by2 == 0 && fp != 0 && (fp & 7) == 0; d++) {
				const uint64_t *f = (const uint64_t *)fp;
				const uint64_t ret = f[1] & 0x0000007fffffffffull;
				if (ret >= lo && ret < hi && ret != by) {
					if (by == 0) by = ret;
					else by2 = ret;
				}
				fp = f[0];
			}
			hm_samplesBy[hm_sampled] = by;
			hm_samplesBy2[hm_sampled] = by2;
			hm_samples[hm_sampled++] = __darwin_arm_thread_state64_get_pc(st);
		}
		thread_resume(t);
	}
	return NULL;
}

/* the samples so far by function, the 12 most, into the log; then from nothing again */
static void
hm_sample_report(void)
{
	static struct { const char *name; unsigned count; } by[256];
	unsigned kinds = 0, total = hm_sampled;

	if (total == 0) return;
	for (unsigned i = 0; i < total; i++) {
		Dl_info info;
		const char *name = dladdr((const void *)hm_samples[i], &info) && info.dli_sname ? info.dli_sname : "?";
		/* (in the system's code: named by the caller of ours it was reached from) */
		static char named[256][160];
		Dl_info caller;
		if (hm_samplesBy[i] != 0 && (strcmp(name, "<redacted>") == 0 || strncmp(name, "mach_", 5) == 0 || strncmp(name, "_kernelrpc", 10) == 0) &&
		    dladdr((const void *)hm_samplesBy[i], &caller) && caller.dli_sname) {
			char buf[160];
			Dl_info caller2;
			const char *n2 = hm_samplesBy2[i] != 0 && dladdr((const void *)hm_samplesBy2[i], &caller2) && caller2.dli_sname ? caller2.dli_sname : "";
			snprintf(buf, sizeof(buf), "%.24s <- %.60s <- %.60s", name, caller.dli_sname, n2);
			unsigned k = 0;
			while (k < 256 && named[k][0] != 0 && strcmp(named[k], buf) != 0) k++;
			if (k < 256) {
				if (named[k][0] == 0) strlcpy(named[k], buf, sizeof(named[k]));
				name = named[k];
			}
		}
		unsigned k = 0;
		while (k < kinds && by[k].name != name && strcmp(by[k].name, name) != 0) k++;
		if (k == kinds) {
			if (kinds == 256) continue;
			by[kinds].name = name, by[kinds].count = 0, kinds++;
		}
		by[k].count++;
	}
	for (unsigned r = 0; r < 12 && r < kinds; r++) {
		unsigned best = r;
		for (unsigned k = r + 1; k < kinds; k++) if (by[k].count > by[best].count) best = k;
		const typeof(by[0]) t = by[r]; by[r] = by[best]; by[best] = t;
		hm_print("fps: ... sampled in draw calls: %4.1f%% %s\n", 100.0 * by[r].count / total, by[r].name);
	}
	hm_sampled = 0;
}

/* the driver's own time in a draw call (the plug-in's and the core's encoding), of the caller's thread */

void
hm_fps_set_last_tpidr(uint64_t tpidr)
{
	hm_fps.lastTpidr = tpidr;
}

void
hm_fps_note_sampled(unsigned kind, unsigned origin, unsigned w, unsigned h, double bytes)
{
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.sampledBytes[kind] += bytes;
	unsigned k = 0;
	while (k < 16 && hm_fps.bySize[k].bytes != 0 && !(hm_fps.bySize[k].w == w && hm_fps.bySize[k].h == h && hm_fps.bySize[k].origin == origin)) k++;
	if (k < 16) {
		hm_fps.bySize[k].w = w, hm_fps.bySize[k].h = h, hm_fps.bySize[k].origin = origin;
		hm_fps.bySize[k].bytes += bytes;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

void
hm_fps_drew(double seconds, unsigned cpu)
{
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.drawCpu += seconds;
	hm_fps.drawCalls++;
	if (cpu < 8) {
		hm_fps.drawsOn[cpu]++;
		hm_fps.drawUsOn[cpu] += seconds * 1e6;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/* ...and of that, the core's (hakios_metal_cb_draw*) */
void
hm_fps_core(double seconds)
{
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.coreCpu += seconds;
	pthread_mutex_unlock(&hm_fps.lock);
}

/* time a client spent in -waitUntilCompleted: a renderer that waits there cannot draw its next frame meanwhile */
static void
hm_fps_waited(double seconds)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.waited += seconds;
	hm_fps.waits++;
	pthread_mutex_unlock(&hm_fps.lock);
}

/* a command buffer's life from its making to -commit (the client's encoding, ours included), and whether it was held
 * for an event it waits on */
static void
hm_fps_encoded(double seconds, BOOL held)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.encode += seconds;
	if (seconds > hm_fps.encodeMax) hm_fps.encodeMax = seconds;
	hm_fps.held += held ? 1 : 0;
	pthread_mutex_unlock(&hm_fps.lock);
}

static void
hm_fps_commit(double seconds)
{
	if (!hm_fps_on()) {
		return;
	}
	pthread_mutex_lock(&hm_fps.lock);
	hm_fps.commit += seconds;
	{
		const double now = hm_now(), gap = now - hm_fps.lastCommit;

		if (hm_fps.lastCommit != 0 && gap < 0.25) {
			if (gap <= 0.020) hm_fps.gapsOnTime++;
			else if (gap <= 0.050) hm_fps.gapsLate++;
			else hm_fps.gapsStall++;
		}
		hm_fps.lastCommit = now;
	}
	pthread_mutex_unlock(&hm_fps.lock);
}

/* boot-arg metal_fps=timeline (a diagnostic): each command buffer of the first 400 after the 30th second, as when it was
 * made, committed and completed (ms of this process's clock) and what the GPU spent on it -- where a frame's time goes
 * between the client, the driver and the GPU */
BOOL
hm_timeline_on(void)
{
	static int on = -1;

	if (on < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		on = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_fps=timeline") != NULL;
	}
	return on != 0;
}

static void
hm_timeline(double created, double committed, double completed, double gpu)
{
	static unsigned printed;
	static double first;

	if (first == 0) first = hm_now();
	if (!hm_timeline_on() || created - first < 30.0 || printed >= 400) return;
	printed++;
	hm_print("timeline: made %.1f committed %.1f done %.1f gpu %.2f\n", created * 1e3, committed * 1e3, completed * 1e3, gpu * 1e3);
}

/* (redfin hm-int8) HM_PROF>=2: per frame (a buffer that drew the display's IOSurface): blocked (the buffer slot wait in
 * -initWithHakiosQueue: and the waitUntilScheduled / waitUntilCompleted calls since the last frame's commit), the gap
 * from the last frame's commit to this frame's first buffer made (time outside hm: CoreAnimation's swap ring wait, its
 * layout), the CPU encode from the first buffer made to the frame's commit, commit -> kernel submit returned (held
 * commits, the core's stream copy, the kernel call with its scanout gate), that kernel call alone, commit -> completed,
 * and frames committed while an earlier frame was still unretired. A line "prof: pace" every 5 s. */
#define HM_PF_N 512
static struct {
	pthread_mutex_t lock;
	double since, firstMade, lastCommit, blocked, slot, waits;
	int open, inflight, maxInflight;
	unsigned frames, overlapped, done, noKernel;
	float blk[HM_PF_N], gap[HM_PF_N], enc[HM_PF_N], c2k[HM_PF_N], kcall[HM_PF_N], c2d[HM_PF_N];
	float cal[HM_PF_N], dq[HM_PF_N], dl[HM_PF_N], qd[HM_PF_N];   /* (ws-hm-defer) caller hm ms, thread ms, commit -> core commit ms, depth */
	unsigned long long dc[6];   /* (ws-hm-defer) hakios_metal_defer_counts at the window's start */
	unsigned nb, nd;
	double slotSum, waitSum;
} hm_pf = { PTHREAD_MUTEX_INITIALIZER };

int64_t
hm_pf_cont_ns(void)    /* the core's transport clock (iokit_transport.cpp nowNs: mach_continuous_time) */
{
	static mach_timebase_info_data_t tb;

	if (tb.denom == 0) mach_timebase_info(&tb);
	return (int64_t)(mach_continuous_time() * tb.numer / tb.denom);
}

/* a command buffer made: began = before the slot wait, made = after it */
void
hm_pf_made(double began, double made)
{
	if (hm_prof_level() < 2) return;
	pthread_mutex_lock(&hm_pf.lock);
	if (!hm_pf.open) {
		hm_pf.open = 1;
		hm_pf.firstMade = began;
		hm_pf.slot = hm_pf.waits = 0;
	}
	hm_pf.slot += made - began;
	pthread_mutex_unlock(&hm_pf.lock);
}

void
hm_pf_wait(double secs)
{
	if (hm_prof_level() < 2) return;
	pthread_mutex_lock(&hm_pf.lock);
	hm_pf.waits += secs;
	pthread_mutex_unlock(&hm_pf.lock);
}

/* a frame's buffer committed (the -commit call's time): its commit time in the transport's clock */
int64_t
hm_pf_commit(double at)
{
	if (hm_prof_level() < 2) return 0;
	const int64_t ns = hm_pf_cont_ns();
	pthread_mutex_lock(&hm_pf.lock);
	if (hm_pf.nb < HM_PF_N) {
		const unsigned i = hm_pf.nb++;
		hm_pf.blk[i] = (float)((hm_pf.open ? hm_pf.slot + hm_pf.waits : 0) * 1e3);
		hm_pf.gap[i] = (float)(hm_pf.open && hm_pf.lastCommit != 0 && hm_pf.firstMade > hm_pf.lastCommit ?
				       (hm_pf.firstMade - hm_pf.lastCommit) * 1e3 : 0);
		hm_pf.enc[i] = (float)(hm_pf.open && at > hm_pf.firstMade ? (at - hm_pf.firstMade) * 1e3 : 0);
	}
	if (hm_pf.open) hm_pf.slotSum += hm_pf.slot, hm_pf.waitSum += hm_pf.waits;
	hm_pf.frames++;
	if (hm_pf.inflight > 0) hm_pf.overlapped++;
	hm_pf.inflight++;
	if (hm_pf.inflight > hm_pf.maxInflight) hm_pf.maxInflight = hm_pf.inflight;
	hm_pf.lastCommit = at;
	hm_pf.open = 0;
	pthread_mutex_unlock(&hm_pf.lock);
	return ns;
}

static int
hm_pf_cmp(const void *a, const void *b)
{
	const float x = *(const float *)a, y = *(const float *)b;
	return x < y ? -1 : x > y;
}

static void
hm_pf_stat(float *v, unsigned n, double *mean, double *p95)
{
	double sum = 0;

	*mean = *p95 = 0;
	if (n == 0) return;
	for (unsigned i = 0; i < n; i++) sum += v[i];
	qsort(v, n, sizeof(v[0]), hm_pf_cmp);
	*mean = sum / n;
	*p95 = v[(n * 95 + 99) / 100 - 1];
}

/* a frame's buffer completed (the completion handler): commit -> kernel submit, the kernel call, commit -> completed */
void
hm_pf_done(hakios_metal_cb *cb, int64_t commitNs)
{
	if (hm_prof_level() < 2 || commitNs == 0) return;
	int64_t cns = 0, kin = 0, kout = 0;
	const int sent = hakios_metal_cb_submit_times(cb, &cns, &kin, &kout);
	const int64_t now = hm_pf_cont_ns();
	const double t = hm_now();
	pthread_mutex_lock(&hm_pf.lock);
	if (hm_pf.inflight > 0) hm_pf.inflight--;
	if (hm_pf.since == 0) hm_pf.since = t;
	if (hm_pf.nd < HM_PF_N) {
		const unsigned i = hm_pf.nd++;
		hm_pf.c2k[i] = sent == 0 && kout > commitNs ? (float)((kout - commitNs) / 1e6) : 0;
		hm_pf.kcall[i] = sent == 0 && kout > kin ? (float)((kout - kin) / 1e6) : 0;
		hm_pf.c2d[i] = now > commitNs ? (float)((now - commitNs) / 1e6) : 0;
		{   /* (ws-hm-defer) */
			int64_t w = 0;
			unsigned j = 0, d = 0;

			hm_pf.cal[i] = (float)(__atomic_exchange_n(&hmd_caller_done_ns, 0, __ATOMIC_RELAXED) / 1e6);
			hm_pf.dq[i] = hakios_metal_cb_defer_stats(cb, &w, &j, &d) == 0 ? (float)(w / 1e6) : 0;
			hm_pf.qd[i] = (float)d;
			hm_pf.dl[i] = sent == 0 && cns > commitNs ? (float)((cns - commitNs) / 1e6) : 0;
		}
	}
	hm_pf.done++;
	if (sent != 0) hm_pf.noKernel++;
	if (t - hm_pf.since >= 5.0) {
		double m[6], q[6];
		const double secs = t - hm_pf.since, fr = hm_pf.frames ? hm_pf.frames : 1;

		hm_pf_stat(hm_pf.blk, hm_pf.nb, &m[0], &q[0]);
		hm_pf_stat(hm_pf.gap, hm_pf.nb, &m[1], &q[1]);
		hm_pf_stat(hm_pf.enc, hm_pf.nb, &m[2], &q[2]);
		hm_pf_stat(hm_pf.c2k, hm_pf.nd, &m[3], &q[3]);
		hm_pf_stat(hm_pf.kcall, hm_pf.nd, &m[4], &q[4]);
		hm_pf_stat(hm_pf.c2d, hm_pf.nd, &m[5], &q[5]);
		hm_print("prof: pace %.1f s: %u frames (%.1f fps) | mean/p95 ms a frame: blocked %.2f/%.2f (buffer slot %.2f, "
			 "waitUntil* %.2f) | gap last commit -> first buffer made %.2f/%.2f | encode first buffer made -> commit "
			 "%.2f/%.2f | commit -> kernel submit %.2f/%.2f (kernel call %.2f/%.2f) | commit -> completed %.2f/%.2f | "
			 "committed with an earlier frame unretired %u of %u (most in flight %d) | not sent %u\n",
			 secs, hm_pf.frames, hm_pf.frames / secs, m[0], q[0], hm_pf.slotSum * 1e3 / fr, hm_pf.waitSum * 1e3 / fr,
			 m[1], q[1], m[2], q[2], m[3], q[3], m[4], q[4], m[5], q[5], hm_pf.overlapped, hm_pf.frames,
			 hm_pf.maxInflight, hm_pf.noKernel);
		{   /* (redfin xrreuse) HM_XR_REUSE: extended-range copies decoded / reused this period */
			static unsigned long long rwas[6];
			unsigned long long r[6];

			hakios_metal_xr_reuse_stats(r);
			if (hakios_metal_xr_reuse_mode() != 0 || r[0] != rwas[0]) {
				hm_print("prof: xr reuse %.1f s: decoded %llu (%.1f a frame), reused %llu | no seed %llu, seed moved %llu, rows changed %llu, "
					 "forgotten %llu (HM_XR_REUSE=%d)\n", secs, r[0] - rwas[0], (double)(r[0] - rwas[0]) / fr, r[1] - rwas[1],
					 r[2] - rwas[2], r[5] - rwas[5], r[3] - rwas[3], r[4] - rwas[4], hakios_metal_xr_reuse_mode());
			}
			memcpy(rwas, r, sizeof(rwas));
		}
		{   /* (ws-hm-defer) the caller's hm time, the deferred thread's, its queue, the callers' waits for it */
			double cm, cq, dm, dqq, lm, lq, qm, qq;
			unsigned long long dc[6];
			const unsigned nd = hm_pf.nd;
			float qdmax = 0;
			char tn[64] = "-";
			int pol = 0, pri = 0, qos = 0, ap = 0;

			for (unsigned k = 0; k < nd; k++) qdmax = hm_pf.qd[k] > qdmax ? hm_pf.qd[k] : qdmax;
			hm_pf_stat(hm_pf.cal, nd, &cm, &cq);
			hm_pf_stat(hm_pf.dq, nd, &dm, &dqq);
			hm_pf_stat(hm_pf.dl, nd, &lm, &lq);
			hm_pf_stat(hm_pf.qd, nd, &qm, &qq);
			hakios_metal_defer_counts(dc);
			const int hasDefer = cb != NULL && hakios_metal_cb_defer_thread(cb, tn, sizeof(tn), &pol, &pri, &qos, &ap) == 0;
			hm_print("prof: pace %.1f s: defer (HM_DEFER=%d): mean/p95 ms a frame: hm on the caller's thread %.2f/%.2f | deferred "
				 "thread on the frame's buffer %.2f/%.2f | commit -> core commit %.2f/%.2f | queue depth at commit %.1f/%.0f (max "
				 "%.0f) | deferred threads busy %.2f a frame (%llu jobs) | callers waited for them %llu times, %.2f ms a frame | "
				 "deepest queue %llu | thread '%s' policy %d priority %d qos %#x %s\n",
				 secs, hm_defer_mode(), cm, cq, dm, dqq, lm, lq, qm, qq, qdmax, (dc[0] - hm_pf.dc[0]) / 1e6 / fr,
				 dc[1] - hm_pf.dc[1], dc[2] - hm_pf.dc[2], (dc[3] - hm_pf.dc[3]) / 1e6 / fr, dc[5], tn, pol, pri, qos,
				 !hasDefer ? "(no deferred queue)" : ap > 0 ? "(taken)" : ap < 0 ? "(REFUSED by the system)" : "(not yet)");
			memcpy(hm_pf.dc, dc, sizeof(dc));
		}
		hm_pf.since = t;
		hm_pf.frames = hm_pf.overlapped = hm_pf.done = hm_pf.noKernel = 0;
		hm_pf.nb = hm_pf.nd = 0;
		hm_pf.slotSum = hm_pf.waitSum = 0;
		hm_pf.maxInflight = hm_pf.inflight;
	}
	pthread_mutex_unlock(&hm_pf.lock);
}

void
hm_completed(hakios_metal_cb *cb, void *context)
{
	HakiosMetalCommandBuffer *self = (HakiosMetalCommandBuffer *)context;
	static int tlLines = -1;

	if (__builtin_expect(tlLines < 0, 0)) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		tlLines = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "touch_lat=1") != NULL;
	}
	const BOOL wantTrace = hm_trace_on();
	const BOOL wantFps = hm_fps_on() || hm_pool_log_on();
	const BOOL wantTl = hm_timeline_on();
	if (__builtin_expect(wantTl || tlLines || wantTrace || wantFps, 0)) {
		const double now = hm_now();
		const double gpuS = (wantTl || tlLines || wantFps) ? (double)hakios_metal_cb_gpu_nanoseconds(cb) / 1e9 : 0.0;
		if (wantTl) hm_timeline([self hakiosCreatedAt], self->_committedAt, now, gpuS);
		if (tlLines) {
			fprintf(stderr, "tl: M made %.0f committed %.0f done %.0f gpu %.0f\n", [self hakiosCreatedAt] * 1e6,
				self->_committedAt * 1e6, now * 1e6, gpuS * 1e6);
		}
		if (wantTrace) {
			int64_t q = 0, r = 0;
			const double cr = [self hakiosCreatedAt];
			hakios_metal_cb_gpu_split(cb, &q, &r);
			hm_tr_split_q = (double)q / 1e9, hm_tr_split_r = (double)r / 1e9;
			hm_tr_buffer(self->_committedAt - cr, self->_hmCommitSecs, now - self->_committedAt, now - cr);
		}
		if (wantFps) {
			if (self->_hmFrame && !hm_presents_seen) hm_fps_note(YES, 0, 0, NULL);
			hm_fps_note(NO, gpuS, now - self->_committedAt, cb);
		}
	} else if (__builtin_expect(__atomic_load_n(&hm_prewarm_active, __ATOMIC_RELAXED) != 0, 0)) {
		hm_tr_last_done = hm_now();
	}
	if (__builtin_expect(self->_hmt != NULL, 0)) hmt_done(self->_hmt, cb);
	if (__builtin_expect(hm_prof_level() >= 2, 0)) {
		__atomic_add_fetch(&hmd_caller_done_ns, __atomic_exchange_n(&self->_hmCallerNs, 0, __ATOMIC_RELAXED), __ATOMIC_RELAXED);
		if (self->_hmFrame) hm_pf_done(cb, self->_hmPfCommitNs);
	}
	hm_fail_note(cb);   /* (redfin hmv5) HM_FAILLOG */
	@autoreleasepool {
		[self hakiosCompletedNow];
	}
	/* (GPU-36) offload CB dealloc + hakios_metal_cb_free + arena recycle off hakios.metal.waiter */
	dispatch_async(hm_reap_queue(), ^{
		@autoreleasepool {
			[self release];
		}
	});
}

- (void)hakiosTurnAtCommit:(id)texture
{
	if (_turned == nil) _turned = [[NSMutableArray alloc] init];
	if (![_turned containsObject:texture]) [_turned addObject:texture];
}

- (void)hakiosFlushTurnedSurface:(uint32_t)surfaceId
{
	if (surfaceId == 0 || _turned == nil || [_turned count] == 0) return;
	for (NSUInteger i = [_turned count]; i > 0; i--) {
		HakiosMetalTexture *t = [_turned objectAtIndex:i - 1];
		if ([t hakiosSurfaceID] == surfaceId) {
			[t retain];
			[_turned removeObjectAtIndex:i - 1];
			[t hakiosTurnInto:_cb];
			[t release];
		}
	}
}

- (void)commit
{
	/* (ws-hm-camfix) alive until -commit returns, whatever its completion and the handlers it runs release (Metal's
	 * guarantee; mediaserverd's Espresso crashed in -hakiosDeliverScheduled on a buffer freed during the commit) */
	__atomic_add_fetch(&hmGpu16LastCommitStep, 1, __ATOMIC_RELAXED);
	[self retain];
	[self hmCommitBody];
	[self release];
}

- (void)hmCommitBody
{
	BOOL met = YES;

	if (_committed) {
		HM_ONCE("a command buffer was committed twice; Metal asserts on that, this plug-in does nothing the second time\n");
		return;
	}
	_committed = YES;
	_committedAt = hm_now();
	hm_tr_committed(_committedAt - _createdAt);   /* (redfin hmv4) */
	hmt_committed(self->_hmt, _hmFrame);   /* (redfin hm-trace) */
	if (_hmFrame) self->_hmPfCommitNs = hm_pf_commit(_committedAt);   /* (redfin hm-int8) */
	[self retain];   /* (ws-hm-defer: before the turned copies, which may run on the deferred thread) */
	/* each turned framebuffer drawn into, laid into its surface by the 2D engine after everything that drew it */
	for (HakiosMetalTexture *t in _turned) {
		if (_hmDeferred) {   /* (ws-hm-defer) on the thread, after the draws (a 2D copy here would wait for them all) */
			hakios_metal_cb_post(_cb, hmd_turn, [[NSArray alloc] initWithObjects:t, self, nil]);
			continue;
		}
		[t hakiosTurnInto:_cb];
	}
	for (NSArray *w in _waits) {
		met = met && [[w objectAtIndex:0] hakiosReached:[[w objectAtIndex:1] unsignedLongLongValue]];
	}
	hm_fps_encoded(_committedAt - _createdAt, !met || [_queue hakiosDeferring]);
	if (!met || [_queue hakiosDeferring]) {
		/* held: committed to the GPU from the queue's own serial queue once every value it waits for has come */
		NSArray *waits = [_waits copy];

		_sent = dispatch_semaphore_create(0);
		__sync_fetch_and_add(&hm_held_commits, 1);   /* (redfin hmv10) */
		[self retain];
		[_queue hakiosDefer:^{
			for (NSArray *w in waits) {
				[[w objectAtIndex:0] hakiosWaitFor:[[w objectAtIndex:1] unsignedLongLongValue]];
			}
			[waits release];
			hmt_commit_call(self->_hmt, _cb, hm_completed, self);   /* (redfin hm-trace) */
			hakios_metal_cb_post(_cb, hmd_sent, self);   /* (ws-hm-defer) sent once the core has committed it (here, or on the thread) */
		}];
		return;
	}
	if (_hmDeferred) {   /* (ws-hm-defer) the commit goes to the thread: "sent" (and the scheduled handlers) once it is done */
		const double began = hm_now();

		_sent = dispatch_semaphore_create(0);
		[self retain];   /* (hmd_sent's) */
		hmt_commit_call(self->_hmt, _cb, hm_completed, self);   /* (redfin hm-trace) */
		hakios_metal_cb_post(_cb, hmd_sent, self);
		self->_hmCommitSecs = hm_now() - began;
		hm_fps_commit(hm_now() - began);
		return;
	}
	{
		const double began = hm_now();

		hmt_commit_call(self->_hmt, _cb, hm_completed, self);   /* (redfin hm-trace) */
		self->_hmCommitSecs = hm_now() - began;   /* (redfin hmv4) */
		hm_fps_commit(hm_now() - began);
	}
	[self hakiosDeliverScheduled];
}

/* (ws-hm-defer) the held / deferred commit has reached the core (and the kernel): -waitUntilScheduled's semaphore, then
 * the scheduled handlers */
- (void)hmdMarkSent
{
	dispatch_semaphore_signal(_sent);
	[self hakiosDeliverScheduled];
}

/* (ws-hm-defer) hmd_sent / hmd_turn: run on the deferred thread (in the buffer's order) or, not deferred, at once */
static void
hmd_sent(void *context)
{
	HakiosMetalCommandBuffer *self = (HakiosMetalCommandBuffer *)context;

	@autoreleasepool {
		[self hmdMarkSent];
	}
	[self release];
}

static void
hmd_turn(void *context)
{
	NSArray *a = (NSArray *)context;

	@autoreleasepool {
		[(HakiosMetalTexture *)[a objectAtIndex:0] hakiosTurnInto:[(HakiosMetalCommandBuffer *)[a objectAtIndex:1] hakiosCommandBuffer]];
	}
	[a release];
}

/* abstract in _MTLCommandBuffer (its body is doesNotRecognizeSelector:), so inheriting it aborts. The deadline is
 * for a GPU scheduler to order by; there is one ring here and nothing to tell, but the COMMIT must happen: a late
 * frame is a late frame, a frame never committed is a daemon waiting for ever. */
- (void)commitWithDeadline:(NSUInteger)deadline
{
	(void)deadline;
	HM_ONCE("a command buffer was committed with a deadline; one ring, no scheduler to tell: committed, deadline not promised\n");
	[self commit];
}

- (void)waitUntilScheduled
{
	HMT(HMT_WAIT, self);   /* (redfin hm-trace) */
	if (!_committed) {
		HM_ONCE("a command buffer was waited on for scheduling before it was committed; Metal would wait for ever, "
			"this plug-in returns\n");
	}
	/* committed: hakios_metal_cb_commit returned with it scheduled, so there is nothing left to wait for -- (redfin hmv10)
	 * unless it was held: then until it has been sent (HM_SCHED_WAIT) */
	if (_committed && _sent != NULL) {   /* always since hm-int2 (was HM_SCHED_WAIT) */
		const double hmPfW = hm_now();   /* (redfin hm-int8) */
		__sync_fetch_and_add(&hm_sched_waits, 1);
		dispatch_semaphore_wait(_sent, DISPATCH_TIME_FOREVER);
		hm_pf_wait(hm_now() - hmPfW);
		dispatch_semaphore_signal(_sent);
	}
}

/* (redfin hmv10) private Metal API CoreAnimation uses before its swap: committed and on the GPU when it returns */
- (BOOL)commitAndWaitUntilSubmitted
{
	[self commit];
	[self waitUntilScheduled];
	return [self error] == nil;
}

- (void)waitUntilCompleted
{
	HMT(HMT_WAIT, self);   /* (redfin hm-trace) */
	if (!_committed) {
		HM_ONCE("a command buffer was waited on before it was committed; Metal would wait for ever, this plug-in returns\n");
		return;
	}
	if (_sent != NULL) {
		/* a held commit: first that it has reached the GPU (passed on to the next waiter) */
		dispatch_semaphore_wait(_sent, DISPATCH_TIME_FOREVER);
		dispatch_semaphore_signal(_sent);
	}
	{
		const double began = hm_now();

		hakios_metal_cb_wait(_cb);   /* returns after the completion callback has run: the handlers are delivered by then */
		hm_fps_waited(hm_now() - began);
		hm_pf_wait(hm_now() - began);   /* (redfin hm-int8) */
	}
}

/* --- handlers --- */

/* where a handler runs: on the completion queue the daemon named, if it named one, else right here */
- (void)hakiosDeliver:(MTLCommandBufferHandler)handler
{
	dispatch_queue_t queue = [_queue hakiosCompletionQueue];

	if (queue != nil) {
		dispatch_async(queue, ^{ handler((id<MTLCommandBuffer>)self); });   /* the block retains the buffer and the handler */
		return;
	}
	handler((id<MTLCommandBuffer>)self);
}

- (void)hakiosDeliverScheduled
{
	NSArray *scheduled;

	os_unfair_lock_lock(&_cbLock);
	scheduled = _scheduled;
	_scheduled = nil;
	os_unfair_lock_unlock(&_cbLock);
	for (id handler in scheduled) {
		[self hakiosDeliver:(MTLCommandBufferHandler)handler];
	}
	[scheduled release];
}

- (void)hakiosCompletedNow
{
	NSArray *completed, *wbs;

	/* (GPU-36) skip error lock on the 99.999% non-error path */
	if (__builtin_expect(_error == nil && hakios_metal_cb_status(_cb) == HAKIOS_METAL_ERROR, 0)) {
		[self error];
	}
	if (_signals == nil) {
		/* fast single-lock path: drain writeBacks & completed together if no writeBacks pending */
		os_unfair_lock_lock(&_cbLock);
		wbs = _writeBacks;
		_writeBacks = nil;
		__atomic_store_n(&_hmWbDone, 1, __ATOMIC_RELEASE);
		if (__builtin_expect(wbs == nil, 1)) {
			completed = _completed;
			_completed = nil;
			__atomic_store_n(&_hmDone, 1, __ATOMIC_RELEASE);
			os_unfair_lock_unlock(&_cbLock);
		} else {
			os_unfair_lock_unlock(&_cbLock);
			for (NSArray *e in wbs) [self hakiosRunWriteBack:e];
			[wbs release];
			os_unfair_lock_lock(&_cbLock);
			completed = _completed;
			_completed = nil;
			__atomic_store_n(&_hmDone, 1, __ATOMIC_RELEASE);
			os_unfair_lock_unlock(&_cbLock);
		}
	} else {
		[self hakiosRunWriteBacks];
		for (NSArray *sg in _signals) {
			[[sg objectAtIndex:0] hakiosSignal:[[sg objectAtIndex:1] unsignedLongLongValue]];
		}
		os_unfair_lock_lock(&_cbLock);
		completed = _completed;
		_completed = nil;
		__atomic_store_n(&_hmDone, 1, __ATOMIC_RELEASE);
		os_unfair_lock_unlock(&_cbLock);
	}
	for (id handler in completed) {
		[self hakiosDeliver:(MTLCommandBufferHandler)handler];
	}
	[completed release];
	[self hakiosPaySlot];
}

/* A handler added once the stage it is about has passed is delivered at once rather than dropped: Metal calls that
 * undefined, and losing it would be exactly the kind of silence this file exists to stop having. */
- (void)addScheduledHandler:(MTLCommandBufferHandler)handler
{
	if (handler == NULL) {
		return;
	}
	os_unfair_lock_lock(&_cbLock);
	if (!_committed) {
		if (_scheduled == nil) {
			_scheduled = [[NSMutableArray alloc] init];
		}
		[_scheduled addObject:[[handler copy] autorelease]];
		os_unfair_lock_unlock(&_cbLock);
		return;
	}
	os_unfair_lock_unlock(&_cbLock);
	[self hakiosDeliver:handler];
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)handler
{
	if (handler == NULL) {
		return;
	}
	os_unfair_lock_lock(&_cbLock);
	if (_hmDeferred ? !__atomic_load_n(&_hmDone, __ATOMIC_ACQUIRE) : hakios_metal_cb_status(_cb) < HAKIOS_METAL_COMPLETED) {   /* (ws-hm-defer) */
		if (_completed == nil) {
			_completed = [[NSMutableArray alloc] init];
		}
		[_completed addObject:[[handler copy] autorelease]];
		os_unfair_lock_unlock(&_cbLock);
		return;
	}
	os_unfair_lock_unlock(&_cbLock);
	[self hakiosDeliver:handler];
}

/* --- presenting --- */

/* Metal's definition is a scheduled handler that sends the drawable -present (MTLCommandBuffer.h): its display then
 * waits for the GPU's work on the surface before it shows it. Nothing here waits so: the compositor and the display
 * read the surface as soon as it is presented, and a drawable presented when its buffer was merely scheduled was
 * shown half resolved -- sokol's clear sample, a band of black rows in some frames. So it is presented when the
 * buffer has COMPLETED, which is what Metal's display waits for anyway; the drawable is kept until then */
- (void)presentDrawable:(id)drawable
{
	HMT(HMT_PRESENT, self);   /* (redfin hm-trace) */
	if (drawable == nil) {
		return;
	}
	if (![drawable respondsToSelector:@selector(present)]) {
		hm_print("refused: -presentDrawable: of a %s, which does not answer -present; nothing is presented\n", class_getName(object_getClass(drawable)));
		return;
	}
	[drawable retain];
	[self addCompletedHandler:^(id<MTLCommandBuffer> cb) {
		(void)cb;
		[drawable present];
		[drawable release];
		hm_presents_seen = 1;   /* (redfin hmv3) */
		hm_fps_note(YES, 0, 0, NULL);
	}];
}

- (void)presentDrawable:(id)drawable atTime:(CFTimeInterval)time
{
	HMT(HMT_PRESENT, self);   /* (redfin hm-trace) */
	(void)time;
	[self presentDrawable:drawable];
}

- (void)presentDrawable:(id)drawable afterMinimumDuration:(CFTimeInterval)duration
{
	HMT(HMT_PRESENT, self);   /* (redfin hm-trace) */
	(void)duration;
	[self presentDrawable:drawable];
}

/* MTLEvent orders work across command buffers and queues (HakiosMetalEvent): a signal is applied when this buffer
 * completes, a wait holds the buffer back from the GPU until the value has come. An event of another kind -- another
 * device's, another process's handle -- has no value here to wait for, and fails the buffer by name. */
- (void)encodeSignalEvent:(id)event value:(uint64_t)value
{
	if (![event isKindOfClass:[HakiosMetalEvent class]]) {
		hm_print("refused: a signal of a %s, not an event of this device; the command buffer is failed\n", class_getName(object_getClass(event)));
		hakios_metal_cb_refuse(_cb, "a signal of an event that is not this device's");
		return;
	}
	if (_signals == nil) _signals = [[NSMutableArray alloc] init];
	[_signals addObject:@[ event, @(value) ]];
}

- (void)encodeWaitForEvent:(id)event value:(uint64_t)value
{
	if (![event isKindOfClass:[HakiosMetalEvent class]]) {
		hm_print("refused: a wait for a %s, not an event of this device; the command buffer is failed\n", class_getName(object_getClass(event)));
		hakios_metal_cb_refuse(_cb, "a wait for an event that is not this device's");
		return;
	}
	if (_waits == nil) _waits = [[NSMutableArray alloc] init];
	[_waits addObject:@[ event, @(value) ]];
}

/* Sent by the window server to every command buffer it makes (78 unrecognized-selector aborts in one boot): declared on
 * IOGPUMetalCommandBuffer, a class and not a protocol. Protected content is memory the GPU reads and the processor
 * cannot, which this port has none of, so the value is kept and not honoured -- the window server asks for it on
 * buffers that carry no protected content at all. */
- (void)setProtectionOptions:(NSUInteger)options
{
	if (options != 0 && _protectionOptions != options) {
		HM_ONCE("a command buffer was asked for protection options %lu; there is no protected memory here, so the "
			"request is kept and not honoured\n", (unsigned long)options);
	}
	_protectionOptions = options;
}

- (NSUInteger)protectionOptions { return _protectionOptions; }

@end
