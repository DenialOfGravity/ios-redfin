#import "HMPluginInternal.h"

/* (ws-hm-alib) HM_BLIT_WB: blits, views and replaceRegion over a SHADOW copy (see bench/plugin.py) */
/* (ws-hm-camfix) HM_MSAA_FALLBACK: unset or 1 = a multisample texture the core refuses is made single-sample; 2 = every
 * multisample texture is; 0 = refused as before */
int
hm_msaa_fallback(void)
{
	static int v = -1;

	if (v < 0) {
		const char *e = getenv("HM_MSAA_FALLBACK");

		v = e == NULL || e[0] == '\0' ? 1 : e[0] == '0' ? 0 : e[0] == '2' ? 2 : 1;
	}
	return v;
}


@implementation HakiosMetalFence
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
	}
	return self;
}
- (void)dealloc
{
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[label retain];
	[_label release];
	_label = label;
}
@end

@implementation HakiosMetalEvent
- (instancetype)initWithDevice:(id<MTLDevice>)device
{
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_lock = [[NSCondition alloc] init];
		_listeners = [[NSMutableArray alloc] init];
	}
	return self;
}
- (void)dealloc
{
	[_listeners release];
	[_lock release];
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label
{
	[label retain];
	[_label release];
	_label = label;
}
- (uint64_t)signaledValue
{
	uint64_t v;

	[_lock lock];
	v = _value;
	[_lock unlock];
	return v;
}
- (void)setSignaledValue:(uint64_t)value { [self hakiosSignal:value]; }

/* the value set (a completing command buffer's signal, or the processor's), the waiters woken, and every listener whose
 * value it reaches called on its own dispatch queue, once */
- (void)hakiosSignal:(uint64_t)value
{
	NSMutableArray *due = [NSMutableArray array];

	[_lock lock];
	_value = value;
	for (NSArray *l in [[_listeners copy] autorelease]) {
		if ([[l objectAtIndex:0] unsignedLongLongValue] <= value) {
			[due addObject:l];
			[_listeners removeObject:l];
		}
	}
	[_lock broadcast];
	[_lock unlock];
	for (NSArray *l in due) {
		MTLSharedEventListener *listener = [l objectAtIndex:1];
		MTLSharedEventNotificationBlock block = [l objectAtIndex:2];
		dispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;

		[self retain];
		dispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			block((id<MTLSharedEvent>)self, value);
			[self release];
		});
	}
}
- (BOOL)hakiosReached:(uint64_t)value
{
	return [self signaledValue] >= value;
}
- (void)hakiosWaitFor:(uint64_t)value
{
	[_lock lock];
	while (_value < value) {
		[_lock wait];
	}
	[_lock unlock];
}
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block
{
	BOOL now;

	if (block == nil) {
		return;
	}
	[_lock lock];
	now = _value >= value;
	if (!now) {
		[_listeners addObject:@[ @(value), listener != nil ? (id)listener : (id)[NSNull null], [[block copy] autorelease] ]];
	}
	[_lock unlock];
	if (now) {
		dispatch_queue_t q = [listener respondsToSelector:@selector(dispatchQueue)] ? [listener dispatchQueue] : nil;
		const uint64_t v = [self signaledValue];

		[self retain];
		dispatch_async(q != nil ? q : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
			block((id<MTLSharedEvent>)self, v);
			[self release];
		});
	}
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds
{
	NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)milliseconds / 1000.0];
	BOOL reached;

	[_lock lock];
	while (_value < value && [_lock waitUntilDate:until]) {
	}
	reached = _value >= value;
	[_lock unlock];
	return reached;
}
- (id)newSharedEventHandle
{
	hm_refusal(self, _cmd, "has no handle another process could open (the value lives in this process alone); it returns nil");
	return nil;
}
@end

/* the tight layout's numbers for one level: its rows of blocks, a row's bytes, and where the level starts */
void
hm_tight_level(NSUInteger width, NSUInteger height, NSUInteger levels, unsigned bw, unsigned bh, unsigned bytes, NSUInteger level,
	       NSUInteger *offset, NSUInteger *rowBytes, NSUInteger *rows)
{
	NSUInteger at = 0;

	for (NSUInteger l = 0; l < levels; l++) {
		const NSUInteger w = MAX(width >> l, (NSUInteger)1), h = MAX(height >> l, (NSUInteger)1);
		const NSUInteger row = (w + bw - 1) / bw * bytes, down = (h + bh - 1) / bh;

		if (l == level) {
			*offset = at;
			*rowBytes = row;
			*rows = down;
			return;
		}
		at += row * down;
	}
	*offset = at;   /* (LEVEL past the last: where the next would start, the whole size) */
	*rowBytes = 0;
	*rows = 0;
}

@implementation HakiosMetalTextureLayout
- (instancetype)initWithDescriptor:(MTLTextureDescriptor *)descriptor blockW:(unsigned)bw blockH:(unsigned)bh bytes:(unsigned)bytes
{
	self = [super init];
	if (self != nil) {
		_blockW = bw;
		_blockH = bh;
		_bytes = bytes;
		_width = [descriptor width];
		_height = [descriptor height];
		_levels = MAX([descriptor mipmapLevelCount], (NSUInteger)1);
	}
	return self;
}

- (NSUInteger)size
{
	NSUInteger offset, row, rows;

	hm_tight_level(_width, _height, _levels, _blockW, _blockH, _bytes, _levels, &offset, &row, &rows);
	return offset;
}

- (NSUInteger)alignment { return 64; }
- (void)initializeTextureMemory:(void *)memory { (void)memory; }   /* nothing to set up: the bytes are rows, nothing else */
- (void)finalizeTextureMemory:(void *)memory { (void)memory; }

/* "hakios-tight-v1\0": this layout's name for staged bytes to be checked against (16 bytes, ImageIO keeps them) */
struct hm_watermark { uint64_t a, b; };
- (struct hm_watermark)watermark
{
	struct hm_watermark w = { 0, 0 };   /* (upstream 9fb61a08) plain ATX watermark so every process reads it */
	return w;
}

/* REGION of LEVEL (slice 0, depth 1) between the caller's rows and the tight layout's, in whole blocks either way */
static BOOL
hm_layout_rows(HakiosMetalTextureLayout *l, unsigned bw, unsigned bh, unsigned bytes, NSUInteger width, NSUInteger height, NSUInteger levels,
	       NSUInteger slice, NSUInteger level, MTLRegion r, NSUInteger *at, NSUInteger *rowBytes, NSUInteger *rows, NSUInteger *pitch)
{
	NSUInteger offset, row, down;

	(void)l;
	if (slice != 0 || level >= levels || r.origin.z != 0 || r.size.depth != 1 || r.origin.x % bw != 0 || r.origin.y % bh != 0) {
		hm_print("refused: a texture layout's copy of %lux%lu at (%lu, %lu) of level %lu, slice %lu: one slice, depth 1, whole blocks\n",
			 (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)r.origin.x, (unsigned long)r.origin.y,
			 (unsigned long)level, (unsigned long)slice);
		return NO;
	}
	hm_tight_level(width, height, levels, bw, bh, bytes, level, &offset, &row, &down);
	*at = offset + r.origin.y / bh * row + r.origin.x / bw * bytes;
	*rowBytes = (r.size.width + bw - 1) / bw * bytes;
	*rows = (r.size.height + bh - 1) / bh;
	*pitch = row;
	return YES;
}

- (void)copyFromLinearBytes:(const void *)linear linearOffset:(NSUInteger)linearOffset linearBytesPerRow:(NSUInteger)linearBytesPerRow
	linearBytesPerImage:(NSUInteger)linearBytesPerImage toTextureMemory:(void *)memory textureSlice:(NSUInteger)slice
	       textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region
{
	NSUInteger at, rowBytes, rows, pitch;

	(void)linearBytesPerImage;
	if (!hm_layout_rows(self, _blockW, _blockH, _bytes, _width, _height, _levels, slice, level, region, &at, &rowBytes, &rows, &pitch)) return;
	for (NSUInteger r = 0; r < rows; r++) {
		memcpy((uint8_t *)memory + at + r * pitch, (const uint8_t *)linear + linearOffset + r * linearBytesPerRow, rowBytes);
	}
}

- (void)copyFromTextureMemory:(const void *)memory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level
		textureRegion:(MTLRegion)region toLinearBytes:(void *)linear linearOffset:(NSUInteger)linearOffset
	    linearBytesPerRow:(NSUInteger)linearBytesPerRow linearBytesPerImage:(NSUInteger)linearBytesPerImage
{
	NSUInteger at, rowBytes, rows, pitch;

	(void)linearBytesPerImage;
	if (!hm_layout_rows(self, _blockW, _blockH, _bytes, _width, _height, _levels, slice, level, region, &at, &rowBytes, &rows, &pitch)) return;
	for (NSUInteger r = 0; r < rows; r++) {
		memcpy((uint8_t *)linear + linearOffset + r * linearBytesPerRow, (const uint8_t *)memory + at + r * pitch, rowBytes);
	}
}
@end

@implementation HakiosMetalArgumentEncoder
HM_REFUSES_OUT_LOUD

+ (void)load
{
	hm_adopt(self, @protocol(MTLArgumentEncoder), "MTLArgumentEncoder");
}

- (instancetype)initWithDevice:(id)device arguments:(NSArray *)arguments
{
	self = [super init];
	if (self == nil) return nil;
	NSArray *sorted = [arguments sortedArrayUsingComparator:^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
		return [a index] < [b index] ? NSOrderedAscending : [a index] > [b index] ? NSOrderedDescending : NSOrderedSame;
	}];
	_device = [device retain];
	_count = [sorted count];
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	for (NSUInteger i = 0; i < _count; i++) {
		MTLArgumentDescriptor *d = sorted[i];
		_ids[i] = [d index];
		_offsets[i] = _length;
		_lengths[i] = [d arrayLength] != 0 ? [d arrayLength] : 1;
		_length += 8 * _lengths[i];
	}
	return self;
}

/* a function's set as its metadata lays it out (hakios_metal_argument_buffer_layout): each member at its own offset,
 * one element each -- the front end reads an array member as members of their own -- and the set eight bytes a member */
- (instancetype)initWithDevice:(id)device ids:(const unsigned *)ids offsets:(const unsigned *)offsets count:(NSUInteger)count
{
	self = [super init];
	if (self == nil) return nil;
	_device = [device retain];
	_count = count;
	_ids = calloc(_count + 1, sizeof(NSUInteger));
	_offsets = calloc(_count + 1, sizeof(NSUInteger));
	_lengths = calloc(_count + 1, sizeof(NSUInteger));
	for (NSUInteger i = 0; i < _count; i++) {
		_ids[i] = ids[i];
		_offsets[i] = offsets[i];
		_lengths[i] = 1;
		_length = MAX(_length, (NSUInteger)offsets[i] + 8);
	}
	return self;
}

- (void)dealloc
{
	free(_ids);
	free(_offsets);
	free(_lengths);
	[_buffer release];
	[_label release];
	[_device release];
	[super dealloc];
}

- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { [label retain]; [_label release]; _label = label; }
- (void)hakiosSetSource:(const char *)source { snprintf(_source, sizeof(_source), "%s", source); }
- (NSUInteger)encodedLength { return _length; }
- (NSUInteger)alignment { return 8; }

- (void)setArgumentBuffer:(id)buffer offset:(NSUInteger)offset
{
	[buffer retain];
	[_buffer release];
	_buffer = buffer;
	_base = offset;
}

- (void)setArgumentBuffer:(id)buffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)arrayElement
{
	[self setArgumentBuffer:buffer offset:startOffset + arrayElement * _length];
}

/* the eight bytes of member ID's element ELEMENT in the buffer set above, or NULL (said once) */
- (uint64_t *)hakiosSlot:(NSUInteger)index element:(NSUInteger)element
{
	if (_buffer == nil) {
		HM_ONCE("an argument encoder was given a member before an argument buffer; nothing is written\n");
		return NULL;
	}
	for (NSUInteger i = 0; i < _count; i++) {
		if (index >= _ids[i] && index < _ids[i] + _lengths[i]) {
			const NSUInteger at = _base + _offsets[i] + 8 * (index - _ids[i] + element);
			if (at + 8 > [(id<MTLBuffer>)_buffer length]) return NULL;
			return (uint64_t *)((uint8_t *)[(id<MTLBuffer>)_buffer contents] + at);
		}
	}
	{
		/* which encoder: where its layout came from and the ids it has, so that a member missing from it is told from a
		 * member missing from the function's own set */
		char ids[160] = "";
		size_t n = 0;

		for (NSUInteger i = 0; i < _count && n < sizeof(ids); i++) {
			n += (size_t)snprintf(ids + n, sizeof(ids) - n, "%s%lu", i ? "," : "", (unsigned long)_ids[i]);
		}
		hm_print("refused: an argument encoder's member %lu, which its layout has not got (ids %s, from %s); nothing is written\n",
			 (unsigned long)index, ids, _source[0] ? _source : "a descriptor array");
	}
	return NULL;
}

- (void)setBuffer:(id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0];
	if (w != NULL) *w = buffer != nil ? [(id<MTLBuffer>)buffer gpuAddress] + offset : 0;
}

- (void)setBuffers:(const id *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}

- (void)setTexture:(id)texture atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0];
	if (w != NULL) *w = texture != nil ? [(id<MTLTexture>)texture gpuResourceID]._impl : 0;
}

- (void)setTextures:(const id *)textures withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setTexture:textures[i] atIndex:range.location + i];
}

- (void)setSamplerState:(id)sampler atIndex:(NSUInteger)index
{
	uint64_t *w = [self hakiosSlot:index element:0];
	if (w != NULL) *w = sampler != nil ? [(id<MTLSamplerState>)sampler gpuResourceID]._impl : 0;
}

- (void)setSamplerStates:(const id *)samplers withRange:(NSRange)range
{
	for (NSUInteger i = 0; i < range.length; i++) [self setSamplerState:samplers[i] atIndex:range.location + i];
}

- (void *)constantDataAtIndex:(NSUInteger)index
{
	hm_print("refused: -[MTLArgumentEncoder constantDataAtIndex:%lu]: inlined constant data has no place in the eight-bytes-a-member "
		 "layout; it returns NULL\n", (unsigned long)index);
	return NULL;
}

- (id)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
	hm_print("refused: a nested argument encoder (member %lu): argument buffers inside argument buffers are not served; it returns nil\n",
		 (unsigned long)index);
	return nil;
}
@end

@implementation HakiosMetalHeap

- (NSUInteger)allocatedSize { return [_descriptor size]; }
/* MPS asks a heap Apple's SPI (-protectionOptions first, which raised and took mediaserverd down once heaps were sized
 * and made): what MTLHeapSPI declares is answered or named by the forwarding below, never an unrecognized selector */
HM_REFUSES_OUT_LOUD

- (instancetype)initWithDevice:(id)device descriptor:(MTLHeapDescriptor *)descriptor
{
	if (objc_getProtocol("MTLHeapSPI") != NULL) {
		hm_adopt([self class], objc_getProtocol("MTLHeapSPI"), "MTLHeapSPI");
	}
	self = [super init];
	if (self != nil) {
		_device = [device retain];
		_descriptor = [descriptor copy];
	}
	return self;
}
- (void)dealloc
{
	[_descriptor release];
	[_label release];
	[_device release];
	[super dealloc];
}
- (id<MTLDevice>)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { [label retain]; [_label release]; _label = label; }
- (MTLStorageMode)storageMode { return [_descriptor storageMode]; }
- (MTLCPUCacheMode)cpuCacheMode { return [_descriptor cpuCacheMode]; }
- (MTLHazardTrackingMode)hazardTrackingMode { return [_descriptor hazardTrackingMode]; }
- (MTLResourceOptions)resourceOptions { return [_descriptor resourceOptions]; }
- (MTLHeapType)type { return [_descriptor type]; }
- (NSUInteger)protectionOptions { return 0; }   /* no protected memory on this port, as a texture answers */
- (NSUInteger)size { return [_descriptor size]; }
- (NSUInteger)usedSize { return _used; }
- (NSUInteger)currentAllocatedSize { return [_descriptor size]; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
	(void)alignment;
	return [_descriptor size] > _used ? [_descriptor size] - _used : 0;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }

/* a resource from the budget: the device's own allocation, refused (nil) when it would overrun the heap, as Metal's is */
- (id)hakiosCounted:(id)resource
{
	NSUInteger size = resource != nil ? [(id<MTLResource>)resource allocatedSize] : 0;

	if (resource == nil) return nil;
	if (_used + size > [_descriptor size]) {
		[resource release];
		return nil;
	}
	_used += size;
	return resource;
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
	return [self hakiosCounted:[_device newBufferWithLength:length options:options]];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor
{
	return [self hakiosCounted:[_device newTextureWithDescriptor:descriptor]];
}
/* (upstream 4d86b443c) placement heap resource: its own allocation checked to fit at offset */
- (id)hakiosPlaced:(id)resource offset:(NSUInteger)offset
{
	NSUInteger size = resource != nil ? [(id<MTLResource>)resource allocatedSize] : 0;

	if (resource == nil) return nil;
	if ([_descriptor type] != MTLHeapTypePlacement || offset > [_descriptor size] || size > [_descriptor size] - offset) {
		hm_print("refused: a resource of %lu bytes at offset %lu of a %s heap of %lu bytes; it returns nil\n", (unsigned long)size,
			 (unsigned long)offset, [_descriptor type] == MTLHeapTypePlacement ? "placement" : "non-placement",
			 (unsigned long)[_descriptor size]);
		[resource release];
		return nil;
	}
	HM_ONCE("a placement heap's resource: an allocation of its own, at no offset of a shared one (nothing aliases)\n");
	return resource;
}
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
	return [self hakiosPlaced:[_device newBufferWithLength:length options:options] offset:offset];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset
{
	return [self hakiosPlaced:[_device newTextureWithDescriptor:descriptor] offset:offset];
}
/* acceleration structures belong to ray tracing, which this GPU's path does not have (the device has none either) */
- (id)newAccelerationStructureWithSize:(NSUInteger)size { (void)size; return [self hakiosNoRayTracing]; }
- (id)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d { (void)d; return [self hakiosNoRayTracing]; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset { (void)size; (void)offset; return [self hakiosNoRayTracing]; }
- (id)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d offset:(NSUInteger)offset
{
	(void)d; (void)offset;
	return [self hakiosNoRayTracing];
}
- (id)hakiosNoRayTracing
{
	hm_print("refused: an acceleration structure from a heap: no ray tracing on this GPU's path; it returns nil\n");
	return nil;
}
@end

/* ============================================================================================================
 * The buffer: hakios-metal's GPU memory with its CPU mapping
 * ============================================================================================================ */

@implementation HakiosMetalBuffer

/* Conformance is a static property of the class and callers test it (MPS tests the command buffer's before anything
 * else); it is declared for the one protocol this class does answer. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLBuffer), "MTLBuffer");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device length:(NSUInteger)length
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	static uint32_t hmBufFailTotal = 0, hmBufFailStreak = 0;
	_buffer = hakios_metal_buffer_new([device hakiosDevice], length);
	if (_buffer == NULL) {
		uint32_t tot = __atomic_add_fetch(&hmBufFailTotal, 1, __ATOMIC_RELAXED);
		uint32_t stk = __atomic_add_fetch(&hmBufFailStreak, 1, __ATOMIC_RELAXED);
		if (tot <= 8 || (tot <= 4096 && (tot & (tot - 1)) == 0) || (tot % 65536) == 0) {
			hm_print("refused: a buffer of %lu bytes (#%u): %s\n", (unsigned long)length, tot, hakios_metal_error());
		}
		if (stk >= 64) {
			usleep(1000);
		}
		[self release];
		return nil;
	}
	__atomic_store_n(&hmBufFailStreak, 0, __ATOMIC_RELAXED);
	_device = [device retain];
	return self;
}

- (void)dealloc
{
	if (_buffer != NULL) {
		hakios_metal_buffer_free(_buffer);   /* a command buffer still using it keeps its own reference */
	}
	if (_deallocator != nil) {
		_deallocator(_callerBytes, _callerLength);
		[_deallocator release];
	}
	[_device release];
	[super dealloc];
}

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device existingBuffer:(hakios_metal_buffer *)buf callerBytes:(void *)bytes length:(NSUInteger)length writable:(BOOL)writable
{
	self = [super init];
	if (self == nil) return nil;
	_buffer = buf;
	_device = [device retain];
	_callerBytes = bytes;
	_callerLength = length;
	_callerWritable = writable;
	_zeroCopy = YES;
	return self;
}

- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length
{
	_deallocator = deallocator != nil ? [deallocator copy] : nil;
	_callerBytes = bytes;
	_callerLength = length;
	_callerWritable = hm_probe_writable(bytes, length);
}

- (BOOL)hakiosHasCallerBytes { return !_zeroCopy && _callerBytes != NULL && _callerLength != 0 && _callerWritable; }

- (void)hakiosBeginUseOn:(id)commandBuffer
{
	if (_zeroCopy || !_callerWritable || _callerBytes == NULL || _callerLength == 0 || _buffer == NULL || commandBuffer == nil) return;
	if ([commandBuffer hakiosAddWriteBack:self blit:YES]) {
		if (__atomic_fetch_add(&_gpuInflight, 1, __ATOMIC_ACQ_REL) == 0) {
			void *g = hakios_metal_buffer_contents(_buffer);
			if (g != NULL) memcpy(g, _callerBytes, _callerLength);
		}
	}
}

- (void)hakiosEndUse
{
	if (__atomic_sub_fetch(&_gpuInflight, 1, __ATOMIC_ACQ_REL) == 0) {
		if (_callerWritable && _callerBytes != NULL && _callerLength != 0 && _buffer != NULL) {
			void *g = hakios_metal_buffer_contents(_buffer);
			if (g != NULL) memcpy(_callerBytes, g, _callerLength);
		}
	}
}

- (hakios_metal_buffer *)hakiosBuffer { return _buffer; }

- (void *)contents          { return (_callerBytes != NULL && _callerWritable) ? _callerBytes : hakios_metal_buffer_contents(_buffer); }
- (NSUInteger)length        { return (NSUInteger)hakios_metal_buffer_length(_buffer); }
- (uint64_t)gpuAddress      { return hakios_metal_buffer_gpu_address(_buffer); }
- (NSUInteger)allocatedSize { return [self length]; }
- (id)device                { return _device; }

/* The memory is write-combined and the GPU reads it through no cache of the processor's, so there is nothing to push
 * out: a no-op that is the truth about this memory, not an omission (and the method is macOS-only in any case). */
- (void)didModifyRange:(NSRange)range { (void)range; }

/* what was asked for does not change what was given: one kind of memory, described as what it is */
- (MTLStorageMode)storageMode               { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode             { return MTLCPUCacheModeWriteCombined; }
- (MTLResourceOptions)resourceOptions       { return MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (id)heap                                  { return nil; }   /* every buffer is its own allocation; nil is Metal's answer for that */
- (NSUInteger)heapOffset                    { return 0; }
- (BOOL)isAliasable                         { return NO; }
- (void)makeAliasable
{
	HM_ONCE("a buffer was asked to become aliasable; every buffer here is its own allocation and none aliases another\n");
}

/* the kernel holds the pages from allocation to release, so a buffer here is never volatile, whatever was asked */
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
	return (MTLPurgeableState)hakios_metal_buffer_set_purgeable(_buffer, (unsigned)state);   /* (GPU-11) HM_PURGE */
}

/* A texture over the buffer's own bytes (hakios-metal: Texture::overBuffer), when the rows are ones the TP takes from
 * memory as they lie: a pitch and a start that are multiples of 64 bytes. Rows that are not -- QuartzCore's
 * copy_image_to_texture hands an image's own row bytes, whatever its width made them -- are copied into a texture of
 * the GPU's layout instead, as the texture is made: a copy then, not a view, so a later write to the buffer is not seen
 * through it. Its one caller writes the buffer before and never after. */
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
{
	MTLTextureUsage usage;
	hakios_metal_texture *texture;

	if (descriptor == nil || ![descriptor isKindOfClass:[MTLTextureDescriptor class]]) {
		hm_refusal(self, _cmd, "was given no MTLTextureDescriptor; it returns nil");
		return nil;
	}
	usage = [descriptor usage] == MTLTextureUsageUnknown ? (MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)
							      : [descriptor usage];
	usage &= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
	texture = hakios_metal_texture_new_buffer(_buffer, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
						  (unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)usage, (uint64_t)offset,
						  (uint64_t)bytesPerRow);
	if (texture == NULL && (bytesPerRow % 64 != 0 || offset % 64 != 0)) {
		const uint8_t *from = (const uint8_t *)hakios_metal_buffer_contents(_buffer) + offset;

		HM_ONCE("a texture over a buffer's rows of %lu bytes from %lu, which the GPU cannot take as they lie, is a copy of them, "
			"made now\n", (unsigned long)bytesPerRow, (unsigned long)offset);
		texture = hakios_metal_texture_new_levels([_device hakiosDevice], (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],
							  (unsigned)[descriptor width], (unsigned)[descriptor height], 1, (unsigned)usage);
		/* (upstream d7170b7f) check the source rows against the buffer before reading */
		if (texture != NULL && (hakios_metal_buffer_holds_region(_buffer, (uint64_t)offset, texture, (unsigned)[descriptor width],
									 (unsigned)[descriptor height], 0, (uint64_t)bytesPerRow, 0) != 0 ||
					hakios_metal_texture_replace(texture, 0, 0, (unsigned)[descriptor width], (unsigned)[descriptor height], from,
								     (uint64_t)bytesPerRow) != 0)) {
			hakios_metal_texture_free(texture);
			texture = NULL;
		}
	}
	if (texture == NULL) {
		hm_print("refused: a texture over a buffer (%lux%lu, pixel format %lu, rows of %lu bytes from %lu): %s; nil\n",
			 (unsigned long)[descriptor width], (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],
			 (unsigned long)bytesPerRow, (unsigned long)offset, hakios_metal_error());
		return nil;
	}
	return [[HakiosMetalTexture alloc] initWithHakiosDevice:_device texture:texture descriptor:descriptor usage:usage];
}

/* the SPI form QuartzCore sends: the image size beside the rows, which a single 2D level does not need */
- (id)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
			bytesPerImage:(NSUInteger)bytesPerImage
{
	(void)bytesPerImage;
	return [self newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
}

/* debug markers name ranges for a GPU debugger; there is none here, and keeping nothing loses nothing */
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers { }

@end

/* ============================================================================================================
 * The texture: hakios-metal's GPU memory in the GPU's own layout, with Metal's vocabulary for a texture over it
 * ============================================================================================================ */

@implementation HakiosMetalTexture

- (unsigned)hakiosStorageKind
{
	return _iosurface != NULL ? 0 : 1 + (unsigned)((_askedOptions >> MTLResourceStorageModeShift) & 0xf);
}

/* The four protocols a texture answers, declared at runtime because no base class brings them: the public <MTLTexture>
 * (compiled into this image by the @protocol() reference) and three of Metal.framework's own, which are in every process
 * that loaded Metal. Where Metal tests a texture's conformance at all it tests MTLTextureImplementation, not MTLTexture
 * (-[MTLRenderPassColorAttachmentDescriptorInternal setTexture:], a render path); the compute path tests nothing. */
+ (void)load
{
	hm_adopt(self, @protocol(MTLTexture), "MTLTexture");
	hm_adopt(self, objc_getProtocol("MTLTextureSPI"), "MTLTextureSPI");
	hm_adopt(self, objc_getProtocol("MTLTextureImplementation"), "MTLTextureImplementation");
	hm_adopt(self, objc_getProtocol("MTLResourceSPI"), "MTLResourceSPI");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device texture:(hakios_metal_texture *)texture
			  descriptor:(MTLTextureDescriptor *)descriptor usage:(MTLTextureUsage)usage
{
	/* -[_MTLObjectWithLabel init] is the designated initialiser of a resource: _MTLResource adds no ivars and no
	 * initialiser of its own, and Apple's own texture chain ends in the same init */
	self = [super init];
	if (self == nil) {
		hakios_metal_texture_free(texture);
		return nil;
	}
	_device = [device retain];
	_texture = texture;
	_usage = usage;
	_askedOptions = [descriptor resourceOptions];
	_allowGPUOptimizedContents = [descriptor allowGPUOptimizedContents];
	_uniqueIdentifier = hm_next_resource_id();
	{
		const MTLPixelFormat hmFmt = [descriptor pixelFormat];
		_hmIsXr = (hmFmt == (MTLPixelFormat)552 || hmFmt == (MTLPixelFormat)553 || hmFmt == (MTLPixelFormat)554 || hmFmt == (MTLPixelFormat)555);
		_hmPlainTex = !_hmIsXr;
	}
	return self;
}

- (void)dealloc
{
	if (_texture != NULL && (_parent == nil || _ownsView)) {
		hakios_metal_texture_free(_texture);   /* a command buffer still using it keeps its memory */
	}
	if (_iosurface != NULL) {
		__sync_fetch_and_sub(&hm_surf_live, 1);   /* (redfin hmv8) */
		static int said;
		if (hm_trace_on() && IOSurfaceGetWidth(_iosurface) * IOSurfaceGetHeight(_iosurface) >= 2000000 && _parent == nil &&
		    (_usage & MTLTextureUsageRenderTarget) != 0 && said++ < 400) {
			hm_print("trace: display-sized surface %u (%zux%zu) let go (frame %llu, %.0f ms after the last buffer completed: encode %.1f GPU %.1f ms; "
				 "%ld textures over surfaces left)\n", IOSurfaceGetID(_iosurface), IOSurfaceGetWidth(_iosurface), IOSurfaceGetHeight(_iosurface),
				 hm_tr_frame(), (hm_now() - hm_tr_last_done) * 1e3, hm_tr_last_enc * 1e3, hm_tr_last_gpu * 1e3, hm_surf_live);
			hm_tr_event("display-sized surface %u let go", IOSurfaceGetID(_iosurface));
		}
		CFRelease(_iosurface);
	}
	free(_shadowBase);
	[_shadowUsers release];   /* (redfin hmv12) */
	if (_turnedSurface != NULL) {
		hakios_metal_texture_free(_turnedSurface);
	}
	if (_transposedTex != NULL) {
		hakios_metal_texture_free(_transposedTex);
	}
	[_parent release];
	if (_deallocator != nil) {
		_deallocator(_deallocBytes, _deallocLength);
		Block_release(_deallocator);
	}
	[_device release];
	[super dealloc];
}

- (hakios_metal_texture *)hakiosTexture { return _texture; }

- (void)hakiosSetDeallocator:(void (^)(void *, NSUInteger))deallocator bytes:(void *)bytes length:(NSUInteger)length
{
	_deallocator = Block_copy(deallocator);
	_deallocBytes = bytes;
	_deallocLength = length;
}

/* --- <MTLResource>: one kind of memory, described as what it is (the buffer says the same) --- */

- (id)device                                { return _device; }
- (MTLStorageMode)storageMode               { return MTLStorageModeShared; }
- (MTLCPUCacheMode)cpuCacheMode             { return MTLCPUCacheModeWriteCombined; }
- (MTLResourceOptions)resourceOptions       { return MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (id)heap                                  { return nil; }
- (NSUInteger)heapOffset                    { return 0; }
- (BOOL)isAliasable                         { return NO; }

/* the layout's own bytes, every level and slice of it (the core's plan, which -heapTextureSizeAndAlignWithDescriptor:
 * answers with too, so that a heap counts a texture as it sized it); a view's are its parent's memory */
- (NSUInteger)allocatedSize
{
	return (NSUInteger)hakios_metal_texture_allocated_bytes(_texture);
}

/* a texture is its own kernel allocation, as a buffer is; there is no heap to alias within */
- (void)makeAliasable
{
	HM_ONCE("a texture was asked to become aliasable; every texture here is its own allocation and none aliases another\n");
}

- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state
{
	return (MTLPurgeableState)hakios_metal_texture_set_purgeable(_texture, (unsigned)state);   /* (GPU-11) HM_PURGE */
}

/* --- <MTLResourceSPI> --- */

/* complete the moment it exists: the memory is mapped and -replaceRegion: has copied when it returns; nothing is deferred
 * (CoreAnimation's finish_image waits on this, and NO would be a wait for ever) */
- (BOOL)isComplete                               { return YES; }
- (void)waitUntilComplete                        { }
- (MTLResourceOptions)unfilteredResourceOptions  { return _askedOptions; }
- (NSUInteger)protectionOptions                  { return 0; }   /* no protected memory on this port */
- (BOOL)isPurgeable                              { return NO; }
- (BOOL)doesAliasResource:(id)resource           { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)doesAliasAllResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (int)responsibleProcess                        { return 0; }   /* no accounting of GPU memory by process in this kernel */
- (void)setResponsibleProcess:(int)pid           { (void)pid; }

/* --- <MTLTexture>: the shape --- */

- (NSUInteger)width                 { return ([self hakiosDirectRotation] == 1 || [self hakiosDirectRotation] == 3) ? hakios_metal_texture_height(_texture) : hakios_metal_texture_width(_texture); }
- (NSUInteger)height                { return ([self hakiosDirectRotation] == 1 || [self hakiosDirectRotation] == 3) ? hakios_metal_texture_width(_texture) : hakios_metal_texture_height(_texture); }
- (NSUInteger)depth                 { return hakios_metal_texture_type(_texture) == MTLTextureType3D ? hakios_metal_texture_depth(_texture) : 1; }
- (MTLPixelFormat)pixelFormat       { return _ycbcr != 0 || _ycbcrNative ? _ycbcrFormat :
				      _turnedSurface != NULL ? (MTLPixelFormat)hakios_metal_texture_format(_turnedSurface) :   /* (DSP-14) its surface's */
				      (MTLPixelFormat)hakios_metal_texture_format(_texture); }
- (MTLTextureType)textureType       { return _hmMsWanted > 1 ? MTLTextureType2DMultisample : (MTLTextureType)hakios_metal_texture_type(_texture); }
- (MTLTextureUsage)usage            { return _usage; }
- (NSUInteger)mipmapLevelCount      { return hakios_metal_texture_levels(_texture); }
- (NSUInteger)arrayLength
{
	const unsigned type = hakios_metal_texture_type(_texture);

	return type == MTLTextureType2DArray || type == MTLTextureType1DArray ? hakios_metal_texture_depth(_texture) :
	       type == MTLTextureTypeCubeArray ? hakios_metal_texture_depth(_texture) / 6 : 1;
}
- (NSUInteger)sampleCount           { return _hmMsWanted > 1 ? _hmMsWanted : hakios_metal_texture_samples(_texture); }
- (NSUInteger)hmMsWanted            { return _hmMsWanted; }   /* (ws-hm-camfix) */
- (void)hmSetMsWanted:(NSUInteger)samples { _hmMsWanted = samples; }
- (BOOL)isFramebufferOnly           { return NO; }    /* every texture here can be read back and written by the processor */
- (BOOL)allowGPUOptimizedContents   { return _allowGPUOptimizedContents; }
- (id)parentTexture                 { return _parent; }
- (NSUInteger)parentRelativeLevel   { return _parentLevel; }
- (NSUInteger)parentRelativeSlice   { return _parentSlice; }
- (id)rootResource                  { return self; }
- (id)buffer                        { return nil; }   /* not a view of an MTLBuffer either: the memory is the texture's own */
- (NSUInteger)bufferOffset          { return 0; }
- (NSUInteger)bufferBytesPerRow     { return (NSUInteger)hakios_metal_texture_bytes_per_row(_texture); }   /* the GPU's pitch */
- (IOSurfaceRef)iosurface           { return _iosurface; }
- (NSUInteger)iosurfacePlane        { return _iosurfacePlane; }
/* A surface whose rows the GPU cannot take as they lie (a pitch that is not a multiple of 64 bytes: a client that chose
 * its own bytesPerRow, 480 for a 120-pixel BGRA picture) is read through a copy of its rows in a texture of the GPU's
 * layout. The copy is made again whenever the surface's seed has moved, which IOSurface does on every unlock after a
 * write, at the moment the texture is bound for a draw -- so a draw sees the surface as it was when the draw was encoded,
 * which is what a sample of a surface another program is still writing could show anyway. */
- (BOOL)hakiosIsShadow { return _shadow || (_parent != nil && hm_blit_wb() && [_parent hakiosIsShadow]); }   /* (ws-hm-alib) a view of a copy too */
- (BOOL)hakiosIsTurned { return _turnedSurface != NULL; }

- (void)hakiosSetTurned:(hakios_metal_texture *)surface rotation:(unsigned)rotation
{
	_turnedSurface = surface;
	_turn = rotation;
}

/* the framebuffer as drawn, turned into the surface the display scans out */
- (void)hakiosTurnInto:(hakios_metal_cb *)cb
{
	if (_turnedSurface != NULL && hakios_metal_cb_blit_rotated(cb, _texture, _turnedSurface, _turn) != 0) {
		HM_ONCE("refused: a turned framebuffer's copy into its surface: %s\n", hakios_metal_error());
	}
	if (_turnedSurface != NULL && _iosurface != NULL) {   /* (redfin hmv4) the surface now holds this texture's frame */
		_turnGen = hm_surface_gen(IOSurfaceGetID(_iosurface), 1);
		_turnGenKnown = YES;
	}
}

/* (redfin hmv4) HM_ROTFIX: before a pass that loads, the surface turned back into this texture if something else wrote it */
- (void)hakiosRefreshTurned:(hakios_metal_cb *)cb
{
	if (_turnedSurface == NULL || _iosurface == NULL || !hm_rotfix_on()) return;
	const uint32_t gen = hm_surface_gen(IOSurfaceGetID(_iosurface), 0);
	if (_turnGenKnown && gen == _turnGen) return;
	if (hakios_metal_cb_blit_rotated(cb, _turnedSurface, _texture, _turn == 2 ? 2 : 4 - _turn) != 0) {
		HM_ONCE("refused: a surface turned back into its turned framebuffer (HM_ROTFIX): %s\n", hakios_metal_error());
		return;
	}
	hm_tr_event("turned framebuffer over surface %u loaded from the surface (write %u, had %u)", IOSurfaceGetID(_iosurface), gen, _turnGen);
	_turnGen = gen;
	_turnGenKnown = YES;
}

- (void)hakiosMarkTurnedCurrent
{
	if (_turnedSurface != NULL && _iosurface != NULL) {
		_turnGen = hm_surface_gen(IOSurfaceGetID(_iosurface), 0);
		_turnGenKnown = YES;
	}
}

- (hakios_metal_texture *)hakiosSampledTexture
{
	if (_turnedSurface != NULL) return _turnedSurface;
	if (_parent != nil && !_ownsView) return [(HakiosMetalTexture *)_parent hakiosSampledTexture];
	return _texture;
}

- (uint32_t)hakiosSurfaceID
{
	if (_iosurface != NULL) return IOSurfaceGetID(_iosurface);
	if (_parent != nil) return [(HakiosMetalTexture *)_parent hakiosSurfaceID];
	return 0;
}

- (void)hakiosSetDirectRotation:(unsigned)rotation
{
	_directRot = rotation;
}

- (unsigned)hakiosDirectRotation
{
	if (_directRot != 0) return _directRot;
	if (_parent != nil) return [(HakiosMetalTexture *)_parent hakiosDirectRotation];
	return 0;
}

- (hakios_metal_texture *)hakiosTransposedTexture
{
	if (_transposedTex != NULL) return _transposedTex;
	if (_texture == NULL || _device == nil) return NULL;
	@synchronized (self) {
		if (_transposedTex != NULL) return _transposedTex;
		hakios_metal_device *dev = [_device hakiosDevice];
		const unsigned w = hakios_metal_texture_height(_texture);
		const unsigned h = hakios_metal_texture_width(_texture);
		const unsigned fmt = hakios_metal_texture_format(_texture);
		const unsigned type = hakios_metal_texture_type(_texture);
		const unsigned levels = hakios_metal_texture_levels(_texture);
		const unsigned samples = hakios_metal_texture_samples(_texture);
		const unsigned usage = hakios_metal_texture_usage(_texture);
		if (hakios_metal_texture_memoryless(_texture)) {
			_transposedTex = hakios_metal_texture_new_memoryless(dev, type, fmt, w, h, levels, samples, usage, 0);
		} else if (samples > 1) {
			_transposedTex = hakios_metal_texture_new_multisample(dev, fmt, w, h, samples, usage);
		} else {
			_transposedTex = hakios_metal_texture_new_levels(dev, type, fmt, w, h, levels, usage);
		}
	}
	return _transposedTex;
}

/* A copy a kernel or a pass may have written: its rows back into the surface, the surface's seed moving as for any
 * write, and the copy then current with it (the next refresh does not read back what was just written). */
/* (ws-hm-photos) the rows a shadow copy mirrors: the whole surface's, or one plane's (HM_PLANE_SHADOW) */
- (uint8_t *)hmShadowRows
{
	return _hmPlaneShadow ? (uint8_t *)IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane) : (uint8_t *)IOSurfaceGetBaseAddress(_iosurface);
}
- (size_t)hmShadowRowBytes
{
	return _hmPlaneShadow ? IOSurfaceGetBytesPerRowOfPlane(_iosurface, _iosurfacePlane) : IOSurfaceGetBytesPerRow(_iosurface);
}
- (size_t)hmShadowHeight
{
	return _hmPlaneShadow ? IOSurfaceGetHeightOfPlane(_iosurface, _iosurfacePlane) : IOSurfaceGetHeight(_iosurface);
}

- (void)hakiosWriteBackShadow
{
	if (_parent != nil) {
		[_parent hakiosWriteBackShadow];
		return;
	}
	if (!_shadow || _iosurface == NULL || ((_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) == 0 && !_blitWritten)) {   /* (ws-hm-alib) */
		return;
	}
	/* Only the bytes the GPU changed from the base go back. CoreAnimation draws one surface (the App Library's
	 * snapshot) in several passes through several textures, each a copy of its own, and the next pass's copy is taken
	 * when it is encoded -- before the last one's command buffer has written back when the GPU is busy. Writing a
	 * whole copy back then put its stale rows over what the other pass drew: black bands that moved from frame to
	 * frame. Against the base, each copy carries only its own drawing, and passes into different parts merge. */
	const size_t bytes = [self hmShadowRowBytes] * [self hmShadowHeight];   /* (ws-hm-photos) a plane's rows under HM_PLANE_SHADOW */
	const double began = hm_now();
	uint8_t *now = malloc(bytes);

	if (now == NULL || IOSurfaceLock(_iosurface, 0, NULL) != kIOReturnSuccess) {
		free(now);
		return;
	}
	uint8_t *surface = [self hmShadowRows];   /* (ws-hm-photos) */

	memcpy(now, _shadowBase != NULL ? _shadowBase : surface, bytes);
	(void)hakios_metal_texture_read(_texture, 0, 0, hakios_metal_texture_width(_texture), hakios_metal_texture_height(_texture), now,
					(uint64_t)[self hmShadowRowBytes]);
	if (_shadowBase == NULL) {
		memcpy(surface, now, bytes);
	} else {
		for (size_t i = 0; i < bytes; i++) {
			if (now[i] != _shadowBase[i]) {
				surface[i] = now[i];
			}
		}
	}
	IOSurfaceUnlock(_iosurface, 0, NULL);
	free(_shadowBase);
	_shadowBase = now;
	_shadowSeed = IOSurfaceGetSeed(_iosurface);
	hm_fps_shadow(NO, hm_now() - began);
}

/* (ws-hm-planes) HM_PLANE_NATIVE: the rows are one plane of the surface, in place */
- (void)hmSetPlaneNative
{
	_hmPlaneNative = YES;
}

/* (ws-hm-planes) CB writes this plane (a kernel binding it writable, a pass drawing into it): when it completes, the
 * surface's seed moves (a write lock and unlock), as after Apple's driver writes a surface, so what converts the
 * picture from its planes does it again. Once a buffer. */
- (void)hmPlaneWritten:(id)cb
{
	if (_parent != nil) {
		[(HakiosMetalTexture *)_parent hmPlaneWritten:cb];
		return;
	}
	if (!_hmPlaneNative || _iosurface == NULL || cb == nil || !hm_plane_seed_on() || _hmPlaneLastCb == (void *)cb ||
	    ![cb respondsToSelector:@selector(addCompletedHandler:)]) {
		return;
	}
	_hmPlaneLastCb = (void *)cb;
	HakiosMetalTexture *written = [self retain];
	IOSurfaceRef s = (IOSurfaceRef)CFRetain(_iosurface);

	[cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
		if (IOSurfaceLock(s, 0, NULL) == kIOReturnSuccess) {
			IOSurfaceUnlock(s, 0, NULL);
		}
		hm_surface_gen(IOSurfaceGetID(s), 1);
		if (written->_hmPlaneLastCb == (void *)done) written->_hmPlaneLastCb = NULL;
		CFRelease(s);
		[written release];
	}];
}

/* (ws-hm-photos) HM_PLANE_SHADOW: a copy of one plane of a multi-plane surface */
- (void)hmShadowPlane:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	_hmPlainTex = NO;
	[self hakiosSetIOSurface:surface plane:plane];
	_hmPlaneShadow = YES;
	_shadow = YES;
	_shadowSeed = IOSurfaceGetSeed(surface) + 1;   /* (not the surface's seed: the first refresh copies) */
	[self hakiosRefreshShadow];
}

- (void)hakiosShadow:(IOSurfaceRef)surface
{
	_hmPlainTex = NO;
	[self hakiosSetIOSurface:surface plane:0];
	_shadow = YES;
	_shadowSeed = IOSurfaceGetSeed(surface) + 1;   /* (not the surface's seed: the first refresh copies) */
	[self hakiosRefreshShadow];
}

/* A '420f' or '420v' surface sampled as Metal's private format 500. Apple's texture unit converts YCbCr to RGB as it
 * samples, and CoreAnimation's shader (fixed_frag_lph_cph) takes the sample as the colour: it does no conversion of
 * its own. The A6xx texture unit has no such conversion -- it returns (Y, Cb, Cr) as they are (probe 9m2), which drew
 * the home screen's wallpaper with its orange pink and its teal olive. So such a texture is an RGBA8 copy converted
 * here, from the surface's matrix (its IOSurfaceYCbCrMatrix attachment: BT.709 when it says so, BT.601 otherwise,
 * which is what the wallpaper's own HEIC declares) and range, made again when the surface's seed moves as the other
 * copies are. Each 2x2 block of luma takes its one chroma sample (the 4:2:0 siting). */
/* (redfin hmyc) the matrix (1 BT.601, 2 BT.709) and range of a two-plane surface: its IOSurfaceYCbCrMatrix attachment
 * when it has one; without (SweetSurface drops values), an HD '420v' picture (1280x720 and up, a decoder's) BT.709 as
 * CoreVideo tags those and SweetMetal2 takes them, anything else BT.601 (the wallpaper's HEIC, the camera's 420f).
 * Full range unless '420v'. */
void
hm_ycbcr_kind(IOSurfaceRef surface, int *matrix, int *full)
{
	CFTypeRef value = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceYCbCrMatrix"));
	CFTypeRef cloc = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceChromaLocationTopField"));
	const uint32_t pf = IOSurfaceGetPixelFormat(surface);
	const BOOL video = (pf == 0x34323076u || pf == 0x78343230u);   /* '420v' or 'x420' */
	int locBits = 0;
	if (cloc != NULL) {
		if (CFGetTypeID(cloc) == CFStringGetTypeID()) {
			if (CFStringCompare((CFStringRef)cloc, CFSTR("Center"), 0) == kCFCompareEqualTo) locBits = 3;
			else if (CFStringCompare((CFStringRef)cloc, CFSTR("Left"), 0) == kCFCompareEqualTo) locBits = 2;
		}
		CFRelease(cloc);
	}
	*full = (!video ? 1 : 0) | (locBits << 2);
	*matrix = video && IOSurfaceGetWidth(surface) * IOSurfaceGetHeight(surface) >= 1280 * 720 ? 2 : 1;
	if (value != NULL) {
		if (CFGetTypeID(value) == CFStringGetTypeID()) {
			if (CFStringFind((CFStringRef)value, CFSTR("2020"), 0).location != kCFNotFound) *matrix = 3;
			else if (CFStringFind((CFStringRef)value, CFSTR("709"), 0).location != kCFNotFound) *matrix = 2;
			else if (CFStringFind((CFStringRef)value, CFSTR("601"), 0).location != kCFNotFound) *matrix = 1;
		}
		CFRelease(value);
	}
}

- (void)hakiosShadowYCbCr:(IOSurfaceRef)surface format:(MTLPixelFormat)format
{
	_hmPlainTex = NO;
	int matrix = 1, full = 1;   /* (redfin hmyc) hm_ycbcr_kind: the native path's rule */

	hm_ycbcr_kind(surface, &matrix, &full);
	_ycbcr = matrix;
	_ycbcrFormat = format;
	_ycbcrFull = full != 0;
	[self hakiosShadow:surface];
}


/* (redfin hmyc) HM_YCBCR=native: the GPU converts at the next draw whenever the surface's seed moved (hakiosRefreshShadow
 * tells the core at each bind); nothing is copied here */
- (void)hakiosYCbCrNative:(IOSurfaceRef)surface format:(MTLPixelFormat)format
{
	_hmPlainTex = NO;
	[self hakiosSetIOSurface:surface plane:0];
	_ycbcrNative = YES;
	_ycbcrFormat = format;
	_ycbcrSeed = IOSurfaceGetSeed(surface);
	hakios_metal_texture_ycbcr_touch(_texture, _ycbcrSeed);
}

/* (redfin hmyc) the core's conversion (hakios_metal_ycbcr_convert): the integers ycbcr_decode uses on the GPU, so
 * HM_YCBCR=cpu and native draw the same bytes (nearest chroma, 16.16 fixed point, within 1 LSB of the exact formula);
 * 540 the planes as they are (R Cr, G Y, B Cb) -- VideoToolbox applies the matrix itself */
- (void)hakiosConvertYCbCr
{
	const size_t w = hakios_metal_texture_width(_texture), h = hakios_metal_texture_height(_texture);
	const uint8_t *luma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 0), *chroma = IOSurfaceGetBaseAddressOfPlane(_iosurface, 1);
	const size_t lumaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0), chromaRow = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1);
	const size_t cw = IOSurfaceGetWidthOfPlane(_iosurface, 1), ch = IOSurfaceGetHeightOfPlane(_iosurface, 1);
	if (_ycbcrFormat == (MTLPixelFormat)543) {
		/* (DSP-12) P010 10-bit MSB-aligned ('x420'/'xf20') -> RGBA16Unorm (R=Cr, G=Y, B=Cb, A=1) */
		if (luma == NULL || chroma == NULL || cw < (w + 1) / 2 || ch < (h + 1) / 2 || lumaRow < 2 * w || chromaRow < 4 * cw) {
			return;
		}
		uint64_t *rows16 = malloc(w * h * 8);
		if (rows16 == NULL) return;
		for (size_t y = 0; y < h; y++) {
			const uint16_t *l = (const uint16_t *)(luma + y * lumaRow);
			const uint16_t *c = (const uint16_t *)(chroma + (y >> 1) * chromaRow);
			uint64_t *o = rows16 + y * w;
			for (size_t x = 0; x < w; x++) {
				const size_t ci = x & ~(size_t)1;
				const uint64_t yv = l[x] & 0xFFC0u;
				const uint64_t cb = c[ci] & 0xFFC0u;
				const uint64_t cr = c[ci + 1] & 0xFFC0u;
				o[x] = cr | (yv << 16) | (cb << 32) | (0xFFFFULL << 48);
			}
		}
		(void)hakios_metal_texture_replace(_texture, 0, 0, (unsigned)w, (unsigned)h, rows16, (uint64_t)w * 8);
		free(rows16);
		return;
	}
	uint8_t *rows = malloc(w * h * 4);

	if (rows == NULL || luma == NULL || chroma == NULL || cw < (w + 1) / 2 || ch < (h + 1) / 2 || lumaRow < w || chromaRow < 2 * cw) {
		free(rows);
		return;
	}
	hakios_metal_ycbcr_convert(luma, lumaRow, chroma, chromaRow, (unsigned)w, (unsigned)h, (unsigned)_ycbcr, _ycbcrFull ? 1 : 0,
				   _ycbcrFormat == (MTLPixelFormat)540, rows, (uint64_t)w * 4);
	(void)hakios_metal_texture_replace(_texture, 0, 0, (unsigned)w, (unsigned)h, rows, (uint64_t)w * 4);
	free(rows);
}

/* (redfin hmv12) HM_SHADOW_WAIT: CB reads (or, WRITER, draws and writes back) this copy. Readers stay listed until
 * their buffer completes, writers until their write-back has run; buffers not committed are not waited for (the one
 * being encoded), and one that only this list still holds was given up. */
- (void)hakiosShadowUse:(id)cb writer:(BOOL)writer
{
	if (_parent != nil) {
		[_parent hakiosShadowUse:cb writer:writer];
		return;
	}
	if (!_shadow || cb == nil || ![cb isKindOfClass:[HakiosMetalCommandBuffer class]] || !hm_shadow_wait()) {
		return;
	}
	@synchronized (self) {
		if (_shadowUsers == nil) _shadowUsers = [[NSMutableArray alloc] init];
		[self hakiosShadowPrune];
		if (!writer) {
			for (NSArray *u in _shadowUsers) {
				if ([u objectAtIndex:0] == cb) return;
			}
		}
		[_shadowUsers addObject:[NSArray arrayWithObjects:cb, [NSNumber numberWithBool:writer], nil]];
	}
}

/* (lock held) readers whose buffer completed, and entries whose buffer nobody else holds */
- (void)hakiosShadowPrune
{
	NSMutableIndexSet *gone = [NSMutableIndexSet indexSet];

	for (NSUInteger i = 0; i < [_shadowUsers count]; i++) {
		NSArray *u = [_shadowUsers objectAtIndex:i];
		HakiosMetalCommandBuffer *b = [u objectAtIndex:0];

		if ([b retainCount] <= 1 || (![[u objectAtIndex:1] boolValue] && [b hmdCompleted])) {   /* (ws-hm-defer) */
			[gone addIndex:i];
		}
	}
	[_shadowUsers removeObjectsAtIndexes:gone];
}

/* before the processor rewrites the copy: every committed buffer listed done with it (at most HM_SHADOW_WAIT_MS);
 * NO (and no wait) when ONLY_IF_IDLE and one is not: HM_SHADOW_FRESH's refresh with the seed unmoved is left to a
 * later buffer rather than stalling every frame behind the GPU */
- (BOOL)hakiosShadowWaitUsers:(BOOL)onlyIfIdle
{
	if (!hm_shadow_wait() || _shadowUsers == nil) {
		return YES;
	}
	const double began = hm_now();
	BOOL waited = NO;

	for (;;) {
		BOOL busy = NO;

		@synchronized (self) {
			[self hakiosShadowPrune];
			for (NSArray *u in _shadowUsers) {
				if ([(HakiosMetalCommandBuffer *)[u objectAtIndex:0] hakiosCommitted]) busy = YES;
			}
		}
		if (!busy) break;
		if (onlyIfIdle) {
			__sync_fetch_and_add(&hm_shadow_fresh_put_off, 1);
			return NO;
		}
		if (hm_now() - began > hm_shadow_wait_secs()) {
			__sync_fetch_and_add(&hm_shadow_wait_cut, 1);
			break;
		}
		waited = YES;
		usleep(200);
	}
	if (waited) {
		__sync_fetch_and_add(&hm_shadow_waits, 1);
		__sync_fetch_and_add(&hm_shadow_wait_us, (long)((hm_now() - began) * 1e6));
	}
	return YES;
}

/* the write-back of CB's drawing: deferred when a later committed buffer is still drawing the copy (reading it now
 * would catch that drawing half done); that buffer's write-back, against the same base, carries this one's too */
- (void)hakiosWriteBackShadowFrom:(id)cb
{
	if (_parent != nil) {
		[_parent hakiosWriteBackShadowFrom:cb];
		return;
	}
	BOOL later = NO;

	if (hm_shadow_wait() && _shadowUsers != nil) {
		@synchronized (self) {
			for (NSArray *u in _shadowUsers) {
				HakiosMetalCommandBuffer *b = [u objectAtIndex:0];

				if (b != cb && [[u objectAtIndex:1] boolValue] && [b hakiosCommitted] && ![b hmdCompleted]) {   /* (ws-hm-defer) */
					later = YES;
				}
			}
		}
	}
	if (later) {
		__sync_fetch_and_add(&hm_shadow_wb_deferred, 1);
	} else {
		[self hakiosWriteBackShadow];
	}
	if (_shadowUsers != nil) {
		@synchronized (self) {
			for (NSUInteger i = 0; i < [_shadowUsers count]; i++) {
				NSArray *u = [_shadowUsers objectAtIndex:i];

				if ([u objectAtIndex:0] == cb && [[u objectAtIndex:1] boolValue]) {
					[_shadowUsers removeObjectAtIndex:i];
					break;
				}
			}
		}
	}
}

- (void)hakiosRefreshShadow
{
	if (_parent != nil) {
		[_parent hakiosRefreshShadow];   /* the rows a view reads are its parent's, copy included */
		return;
	}
	if (_ycbcrNative && _iosurface != NULL) {   /* (redfin hmyc) the GPU converts again at the next draw if the seed moved */
		const uint32_t ys = IOSurfaceGetSeed(_iosurface);

		if (ys != _ycbcrSeed) {
			_ycbcrSeed = ys;
			hakios_metal_texture_ycbcr_touch(_texture, ys);
		}
		return;
	}
	if (_hmIsXr && !_shadow && _iosurface != NULL && _texture != NULL && hakios_metal_xr_reuse_mode() != 0) {   /* (GPU-36) XR only */
		const uint32_t xs = IOSurfaceGetSeed(_iosurface);

		if (!_xrSeedKnown || xs != _xrSeed) {
			_xrSeed = xs;
			_xrSeedKnown = YES;
			hakios_metal_texture_xr_touch(_texture, xs);
		}
	}
	uint32_t seed;

	if (!_shadow || _iosurface == NULL) {
		return;
	}
	BOOL forced = NO;
	if ((seed = IOSurfaceGetSeed(_iosurface)) == _shadowSeed) {   /* (redfin hmv8) HM_SHADOW_FRESH */
		if (!hm_shadow_fresh() || _ycbcr != 0 || (_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0 || _blitWritten ||
		    _shadowFrame == hm_tr_frame()) {
			return;
		}
		forced = YES;
	}
	if (![self hakiosShadowWaitUsers:forced]) {   /* (redfin hmv12) HM_SHADOW_WAIT: no buffer still reading or drawing the copy */
		return;   /* (a forced refresh with buffers in flight: the next buffer tries again) */
	}
	_shadowFrame = hm_tr_frame();
	__sync_fetch_and_add(&hm_shadow_copies, 1);
	if (forced) __sync_fetch_and_add(&hm_shadow_forced, 1);
	if (IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
		return;
	}
	const double began = hm_now();
	if (_ycbcr != 0) {
		[self hakiosConvertYCbCr];
	} else {
		(void)hakios_metal_texture_replace(_texture, 0, 0, hakios_metal_texture_width(_texture), hakios_metal_texture_height(_texture),
						   [self hmShadowRows], (uint64_t)[self hmShadowRowBytes]);   /* (ws-hm-photos) */
		/* a copy something writes keeps what it took, for -hakiosWriteBackShadow to tell its own drawing from */
		if ((_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0 || _blitWritten) {   /* (ws-hm-alib) */
			const size_t bytes = [self hmShadowRowBytes] * [self hmShadowHeight];   /* (ws-hm-photos) */

			if (_shadowBase == NULL) {
				_shadowBase = malloc(bytes);
			}
			if (_shadowBase != NULL) {
				memcpy(_shadowBase, [self hmShadowRows], bytes);
			}
		}
	}
	IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, NULL);
	_shadowSeed = seed;
	hm_fps_shadow(YES, hm_now() - began);
	if (hm_trace_on() || hm_now() - began > 0.008) {   /* (redfin hmv4) a surface copied in on the processor */
		const double ms = (hm_now() - began) * 1e3;

		hm_tr_event("surface %u copied in (%s, %zux%zu rows %zu): %.1f ms", IOSurfaceGetID(_iosurface), _ycbcr ? "YCbCr" : "rows",
			    IOSurfaceGetWidth(_iosurface), IOSurfaceGetHeight(_iosurface), IOSurfaceGetBytesPerRow(_iosurface), ms);
		if (ms > 8) hm_print("trace: surface %u copied in on the processor (%s, %zux%zu, rows %zu, seed %u): %.1f ms\n", IOSurfaceGetID(_iosurface),
				      _ycbcr ? "YCbCr converted" : "rows", IOSurfaceGetWidth(_iosurface), IOSurfaceGetHeight(_iosurface),
				      IOSurfaceGetBytesPerRow(_iosurface), seed, ms);
	}
}

- (void)hakiosSetIOSurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
	if (surface != NULL) {
		CFRetain(surface);
	}
	if (_iosurface != NULL) {
		CFRelease(_iosurface);
	}
	if ((_iosurface == NULL) != (surface == NULL)) {   /* (redfin hmv8) */
		const long live = __sync_add_and_fetch(&hm_surf_live, surface != NULL ? 1 : -1);
		if (live > hm_surf_live_max) hm_surf_live_max = live;
	}
	_iosurface = surface;
	_iosurfacePlane = plane;
}
- (BOOL)isShareable                 { return NO; }
- (BOOL)isSparse                    { return NO; }
- (NSUInteger)firstMipmapInTail     { return 0; }
- (NSUInteger)tailSizeInBytes       { return 0; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
/* the identity: red 2, green 3, blue 4, alpha 5 (MTLTextureSwizzle). The catch-all's zeros would be four
 * MTLTextureSwizzleZero, a texture every channel of which reads 0. */
- (MTLTextureSwizzleChannels)swizzle { return _swizzled ? _swizzle : MTLTextureSwizzleChannelsDefault; }

/* what an argument buffer holds for this texture: the core's id, which a draw or dispatch reading the buffer finds the
 * texture by (a view of a level or slices is a texture of its own, with its own) */
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { hakios_metal_texture_resource_id(_texture) };

	return rid;
}

/* A shared texture handle names GPU memory to another process; the kernel's allocations are per client here. */
- (id)newSharedTextureHandle
{
	hm_refusal(self, _cmd, "has no shared textures to hand across processes; it returns nil");
	return nil;
}

/* A view is a second descriptor over the same memory. The one this plug-in makes is the view that changes nothing --
 * same format, type, every level, every slice -- which is what sokol-gfx asks for every image it samples (it binds
 * views, never images): such a view IS the texture under a second object, so it shares the parent's hakios texture and
 * keeps the parent alive. A view that reinterprets the format or picks out levels needs a descriptor of its own, which
 * hakios-metal does not make yet; LOUD because of what a quiet nil did in the earlier plug-in: CoreAnimation's
 * update_image stored it, unchecked, over a texture it already had, and images composited as nothing. */
- (id)hakiosViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels
			 slices:(NSRange)slices asked:(SEL)cmd
{
	HakiosMetalTexture *view;

	if ([self pixelFormat] != (MTLPixelFormat)550 && [self pixelFormat] != (MTLPixelFormat)551) {
		pixelFormat = hm_xr10_format(pixelFormat);   /* (redfin hmv4, DSP-14: preserve 550/551 over b3a8) */
	}
	hakios_metal_texture *own = NULL;
	/* the texture's slices, as Metal counts a view's: a 2D array's layers, a cube's six faces, one for the rest */
	const NSUInteger allSlices = [self textureType] == MTLTextureType2DArray || [self textureType] == MTLTextureType1DArray ? [self arrayLength] :
				     [self textureType] == MTLTextureTypeCubeArray ? 6 * [self arrayLength] : [self textureType] == MTLTextureTypeCube ? 6 : 1;

	/* the whole texture as it is shares its handle; anything else (a level, a slice, another format of the same size a
	 * pixel -- MPS takes each level of a pyramid so) is the core's own view of the same memory */
	if (pixelFormat != [self pixelFormat] || type != [self textureType] || levels.location != 0 ||
	    levels.length != [self mipmapLevelCount] || slices.location != 0 || slices.length != allSlices) {
		own = hakios_metal_texture_new_view(_texture, (unsigned)pixelFormat, (unsigned)type, (unsigned)levels.location, (unsigned)levels.length,
						    (unsigned)slices.location, (unsigned)slices.length);
		if (own == NULL) {
			hm_print("refused: -[%s %s] format %lu type %lu levels %lu+%lu slices %lu+%lu of a texture of format %lu type %lu "
				 "with %lu levels: %s; it returns nil\n",
				 class_getName(object_getClass(self)), sel_getName(cmd), (unsigned long)pixelFormat, (unsigned long)type,
				 (unsigned long)levels.location, (unsigned long)levels.length, (unsigned long)slices.location,
				 (unsigned long)slices.length, (unsigned long)[self pixelFormat], (unsigned long)[self textureType],
				 (unsigned long)[self mipmapLevelCount], hakios_metal_error());
			return nil;
		}
	}
	view = [[HakiosMetalTexture alloc] init];   /* -[_MTLObjectWithLabel init], as the designated initialiser above */
	if (view == nil) {
		if (own != NULL) hakios_metal_texture_free(own);
		return nil;
	}
	view->_parent = [self retain];
	view->_device = [_device retain];
	view->_texture = own != NULL ? own : _texture;
	view->_ownsView = own != NULL;
	view->_parentLevel = levels.location;
	view->_parentSlice = slices.location;
	view->_usage = _usage;
	view->_askedOptions = _askedOptions;
	view->_allowGPUOptimizedContents = _allowGPUOptimizedContents;
	view->_uniqueIdentifier = hm_next_resource_id();
	if (_iosurface != NULL) {
		view->_iosurface = (IOSurfaceRef)CFRetain(_iosurface);
		view->_iosurfacePlane = _iosurfacePlane;
	}
	return view;
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
{
	return [self hakiosViewWithPixelFormat:pixelFormat textureType:[self textureType]
					levels:NSMakeRange(0, [self mipmapLevelCount]) slices:NSMakeRange(0, 1) asked:_cmd];
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
{
	return [self hakiosViewWithPixelFormat:pixelFormat textureType:type levels:levels slices:slices asked:_cmd];
}

- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)type levels:(NSRange)levels slices:(NSRange)slices
			    swizzle:(MTLTextureSwizzleChannels)swizzle
{
	HakiosMetalTexture *view = [self hakiosViewWithPixelFormat:pixelFormat textureType:type levels:levels slices:slices asked:_cmd];
	hakios_metal_texture *swizzled;

	if (view == nil || (swizzle.red == MTLTextureSwizzleRed && swizzle.green == MTLTextureSwizzleGreen &&
			    swizzle.blue == MTLTextureSwizzleBlue && swizzle.alpha == MTLTextureSwizzleAlpha)) {
		return view;
	}
	/* the same memory through a descriptor of its own, its swizzle over the view's (the core composes them) */
	swizzled = hakios_metal_texture_new_swizzled(view->_texture, swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha);
	if (swizzled == NULL) {
		hm_print("refused: a view swizzled (%u %u %u %u): %s; it returns nil\n", swizzle.red, swizzle.green, swizzle.blue, swizzle.alpha,
			 hakios_metal_error());
		[view release];
		return nil;
	}
	if (view->_ownsView) hakios_metal_texture_free(view->_texture);
	view->_texture = swizzled;
	view->_ownsView = YES;
	view->_swizzled = YES;
	view->_swizzle = swizzle;
	return view;
}

/* --- <MTLTexture>: the bytes --- */

/* a level or slice this texture has not got, a region with depth, or no bytes at all: refused by name and nothing is
 * copied, because a copy into level 0 instead would read as a result */
- (BOOL)hakiosRegion:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice bytes:(const void *)bytes isFor:(const char *)what
{
	const BOOL layered = hm_layered(hakios_metal_texture_type(_texture));
	if (level >= hakios_metal_texture_levels(_texture) || (slice != 0 && !(layered && slice < hakios_metal_texture_depth(_texture)))) {
		hm_print("refused: %s of level %lu, slice %lu: this texture has %u level(s) and one slice; nothing is copied\n",
			 what, (unsigned long)level, (unsigned long)slice, hakios_metal_texture_levels(_texture));
		return NO;
	}
	if ((region.origin.z != 0 || region.size.depth != 1) && hakios_metal_texture_type(_texture) != MTLTextureType3D) {
		hm_print("refused: %s of a region at z %lu with depth %lu: a 2D texture has z 0 and depth 1; nothing is copied\n",
			 what, (unsigned long)region.origin.z, (unsigned long)region.size.depth);
		return NO;
	}
	if (bytes == NULL) {
		hm_print("refused: %s with no bytes; nothing is copied\n", what);
		return NO;
	}
	return YES;
}

/* The 4-argument form is Apple's own convenience over the 6-argument one: -[IOGPUMetalTexture replaceRegion:mipmapLevel:
 * withBytes:bytesPerRow:] sends the 6-argument form with slice 0 and bytesPerImage 0, and AGXTexture overrides only the
 * 6-argument forms. The same shape here, so that one implementation holds every rule. */
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow
{
	[self replaceRegion:region mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0];
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
	  bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
{
	if (![self hakiosRegion:region level:level slice:slice bytes:bytes isFor:"replaceRegion"]) {
		return;
	}
	/* a 2D array's layer SLICE, or a cube's face: the core's slice copy, one slice at the layer */
	if (hm_layered(hakios_metal_texture_type(_texture))) {
		if (hakios_metal_texture_replace_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)slice, (unsigned)region.size.width,
						    (unsigned)region.size.height, 1, bytes, bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: replaceRegion of %lux%lu of layer %lu of a 2D array: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)slice, hakios_metal_error());
		}
		return;
	}
	/* a 3D texture's slices, each image BYTES_PER_IMAGE further on in the caller's memory (ignored for one image) */
	if (hakios_metal_texture_type(_texture) == MTLTextureType3D) {
		if (hakios_metal_texture_replace_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)region.origin.z,
						    (unsigned)region.size.width, (unsigned)region.size.height, (unsigned)region.size.depth, bytes,
						    bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: replaceRegion of %lux%lux%lu of a 3D texture: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)region.size.depth, hakios_metal_error());
		}
		return;
	}
	/* BYTES_PER_ROW is the CALLER's stride for the caller's memory; the texture's rows are hakios-metal's pitch apart, and
	 * the core copies row by row between the two (a region outside the texture, or a stride shorter than its rows, is
	 * its refusal, with the numbers) */
	const BOOL hmwbOk = hakios_metal_texture_replace_level(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y,
					       (unsigned)region.size.width, (unsigned)region.size.height, bytes, bytesPerRow) == 0;
	if (hmwbOk) [self hmwbPutRegion:region level:level bytes:bytes bytesPerRow:bytesPerRow];   /* (ws-hm-alib) HM_BLIT_WB */
	if (!hmwbOk) {
		hm_print("refused: replaceRegion of %lux%lu at (%lu, %lu), the caller's rows %lu bytes apart: %s; nothing is copied\n",
			 (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.origin.x,
			 (unsigned long)region.origin.y, (unsigned long)bytesPerRow, hakios_metal_error());
	}
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
{
	[self getBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
	if (![self hakiosRegion:region level:level slice:slice bytes:bytes isFor:"getBytes"]) {
		return;
	}
	if (hm_layered(hakios_metal_texture_type(_texture))) {
		if (hakios_metal_texture_read_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)slice, (unsigned)region.size.width,
						 (unsigned)region.size.height, 1, bytes, bytesPerRow, bytesPerImage) != 0) {
			hm_print("refused: getBytes of %lux%lu of layer %lu of a 2D array: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)slice, hakios_metal_error());
		}
		return;
	}
	if (hakios_metal_texture_type(_texture) == MTLTextureType3D) {
		if (hakios_metal_texture_read_3d(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y, (unsigned)region.origin.z,
						 (unsigned)region.size.width, (unsigned)region.size.height, (unsigned)region.size.depth, bytes, bytesPerRow,
						 bytesPerImage) != 0) {
			hm_print("refused: getBytes of %lux%lux%lu of a 3D texture: %s; nothing is copied\n", (unsigned long)region.size.width,
				 (unsigned long)region.size.height, (unsigned long)region.size.depth, hakios_metal_error());
		}
		return;
	}
	if (hakios_metal_texture_read_level(_texture, (unsigned)level, (unsigned)region.origin.x, (unsigned)region.origin.y,
					    (unsigned)region.size.width, (unsigned)region.size.height, bytes, bytesPerRow) != 0) {
		hm_print("refused: getBytes of %lux%lu at (%lu, %lu), the caller's rows %lu bytes apart: %s; nothing is copied\n",
			 (unsigned long)region.size.width, (unsigned long)region.size.height, (unsigned long)region.origin.x,
			 (unsigned long)region.origin.y, (unsigned long)bytesPerRow, hakios_metal_error());
	}
}

/* --- <MTLTextureSPI> --- */

- (BOOL)isCompressed                      { return NO; }   /* linear rows; no lossless compression on this GPU's path */
- (NSInteger)compressionFeedback          { return 0; }
- (BOOL)isDrawable                        { return NO; }   /* no CAMetalLayer hands these out */
- (unsigned)swizzleKey                    { return 0; }    /* the identity swizzle's key */
- (NSUInteger)numFaces                    { return 1; }    /* a cube has six; this is not one */
- (NSUInteger)rotation                    { return 0; }
- (uint64_t)uniqueIdentifier              { return _uniqueIdentifier; }
- (uint64_t)gpuHandle                     { return _uniqueIdentifier; }
- (uint64_t)gpuAddress                    { return hakios_metal_texture_gpu_address(_texture); }   /* real: the Bo's */
- (uint64_t)sparseSurfaceDefaultValue     { return 0; }    /* nothing is sparse, so nothing is unmapped */

/* the index in a resource table, for argument buffers: there is no table here (the dispatch binds by descriptor), so the
 * answer is 0 and the line is what makes a caller that writes it somewhere readable in the log */
- (NSUInteger)resourceIndex
{
	HM_ONCE("a texture's resourceIndex was asked for; this plug-in has no resource table (no argument buffers), and answers 0\n");
	return 0;
}

/* --- <MTLTextureImplementation> --- */

/* what Metal's diagnostics print for this texture; the argument is Apple's indent level */
- (NSString *)formattedDescription:(NSUInteger)level
{
	(void)level;
	return [NSString stringWithFormat:@"<%s %p \"%@\": %lux%lu, pixel format %lu, usage %#lx, rows %lu bytes apart (the GPU's "
					  "pitch), GPU address %#llx, id %llu>", class_getName(object_getClass(self)), self, [self label],
					  (unsigned long)[self width], (unsigned long)[self height], (unsigned long)[self pixelFormat],
					  (unsigned long)_usage, (unsigned long)[self bufferBytesPerRow],
					  (unsigned long long)hakios_metal_texture_gpu_address(_texture), (unsigned long long)_uniqueIdentifier];
}

@end

@implementation HakiosMetalTexture (HMBlitWB)

/* the SHADOW texture whose copy this is: itself, or the one a view (of a view) is of; nil for any other */
- (HakiosMetalTexture *)hmwbRoot
{
	if (_parent != nil) return [_parent hmwbRoot];
	return _shadow && _iosurface != NULL ? self : nil;
}

/* a blit reads this texture: the copy as the surface is now (the seed moved), as for a sampled texture */
- (void)hmwbBlitRead:(id)cb
{
	if (!hm_blit_wb() || [self hmwbRoot] == nil) return;
	[self hakiosRefreshShadow];
	[self hakiosShadowUse:cb writer:NO];
	__sync_fetch_and_add(&hm_wb_blit_reads, 1);
}

/* a blit writes this texture at LEVEL: the copy made current first (a blit into part of it keeps the rest), a base kept
 * (what the write-back tells the blit's bytes from), and the copy written back when CB completes -- listed once a buffer */
- (BOOL)hmwbBlitWrite:(id)cb level:(NSUInteger)level
{
	HakiosMetalTexture *root = hm_blit_wb() ? [self hmwbRoot] : nil;

	if (root == nil || cb == nil || ![cb isKindOfClass:[HakiosMetalCommandBuffer class]]) return NO;
	if (level + (_parent != nil ? _parentLevel : 0) != 0 || root->_ycbcr != 0 || root->_ycbcrNative || root->_hmPlaneShadow) {   /* (ws-hm-photos) */
		__sync_fetch_and_add(&hm_wb_blit_skipped, 1);
		HM_ONCE("blit wb: a blit into level %lu of a surface's copy (or a YCbCr copy) is not written back: a surface has level 0 only\n",
				(unsigned long)level);
		return NO;
	}
	root->_blitWritten = YES;
	[root hakiosRefreshShadow];
	if (root->_shadowBase == NULL) {
		const size_t bytes = IOSurfaceGetBytesPerRow(root->_iosurface) * IOSurfaceGetHeight(root->_iosurface);

		if (IOSurfaceLock(root->_iosurface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
			uint8_t *b = malloc(bytes);

			if (b != NULL) memcpy(b, IOSurfaceGetBaseAddress(root->_iosurface), bytes);
			IOSurfaceUnlock(root->_iosurface, kIOSurfaceLockReadOnly, NULL);
			root->_shadowBase = b;
		}
	}
	if ([(HakiosMetalCommandBuffer *)cb hakiosAddWriteBack:root blit:YES]) {
		[root hakiosShadowUse:cb writer:YES];   /* HM_SHADOW_WAIT: a writer until its write-back has run */
	}
	return YES;
}

/* replaceRegion on a SHADOW copy: the caller's rows into the surface too (and the copy's base, so a later write-back
 * does not take them for GPU drawing); 2D level 0 of an uncompressed format of the copy's own pixel size */
- (void)hmwbPutRegion:(MTLRegion)region level:(NSUInteger)level bytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow
{
	HakiosMetalTexture *root = hm_blit_wb() ? [self hmwbRoot] : nil;

	if (root == nil || bytes == NULL || level + (_parent != nil ? _parentLevel : 0) != 0 || root->_ycbcr != 0 || root->_ycbcrNative ||
	    root->_hmPlaneShadow) {   /* (ws-hm-photos) */
		if (root != nil && root->_hmPlaneShadow) HM_ONCE("HM_PLANE_SHADOW: replaceRegion into a plane's copy is not written into the surface\n");
		return;
	}
	IOSurfaceRef s = root->_iosurface;
	const unsigned bpp = hakios_metal_texture_bytes_per_pixel(root->_texture), fmt = hakios_metal_texture_format(root->_texture);
	const size_t bpr = IOSurfaceGetBytesPerRow(s);

	if (bpp == 0 || (fmt >= 130 && fmt <= 236) || hakios_metal_texture_bytes_per_pixel(_texture) != bpp ||
		region.origin.x + region.size.width > IOSurfaceGetWidth(s) || region.origin.y + region.size.height > IOSurfaceGetHeight(s) ||
		(region.origin.x + region.size.width) * bpp > bpr || bytesPerRow < region.size.width * bpp) {
		HM_ONCE("replaceRegion wb: a region of a surface's copy is not written into the surface (format %u, %u bytes a pixel)\n", fmt, bpp);
		return;
	}
	if (IOSurfaceLock(s, 0, NULL) != kIOReturnSuccess) return;
	uint8_t *surface = IOSurfaceGetBaseAddress(s);

	for (NSUInteger y = 0; y < region.size.height; y++) {
		const size_t at = (region.origin.y + y) * bpr + region.origin.x * bpp;
		const uint8_t *row = (const uint8_t *)bytes + y * bytesPerRow;

		memcpy(surface + at, row, region.size.width * bpp);
		if (root->_shadowBase != NULL) memcpy(root->_shadowBase + at, row, region.size.width * bpp);
	}
	IOSurfaceUnlock(s, 0, NULL);
	root->_shadowSeed = IOSurfaceGetSeed(s);
	__sync_fetch_and_add(&hm_wb_put, 1);
}

/* a blit target's write-back has run (or was deferred to a later writer's, which carries it): counted, and with HM_DD
 * one line, the surface's own memory probed after it */
- (void)hmwbNoteBlitWriteBack:(id)cb deferred:(BOOL)deferred seed:(uint32_t)seed ms:(double)ms
{

	__sync_fetch_and_add(deferred ? &hm_wb_blit_deferred : &hm_wb_blit, 1);
	(void)cb; (void)deferred; (void)seed; (void)ms;
}
@end

@implementation HakiosMetalDepthStencilState

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLDepthStencilDescriptor *)descriptor
{
	self = [super init];
	if (self == nil) {
		return nil;
	}
	_device = [device retain];
	_label = [[descriptor label] copy];
	_compare = (unsigned)[descriptor depthCompareFunction];
	_write = [descriptor isDepthWriteEnabled];
	/* a face Metal leaves nil is its default, Always / Keep / Keep / Keep with all-ones masks; the test is on only when
	 * some face can change a pixel's fate or the stencil, so that a state with the default faces costs no stencil
	 * registers and binds on a pass with no stencil attachment as Metal lets it */
	{
		MTLStencilDescriptor *faces[2] = { [descriptor frontFaceStencil], [descriptor backFaceStencil] };
		struct hakios_metal_stencil_face *out[2] = { &_front, &_back };

		for (int i = 0; i < 2; i++) {
			MTLStencilDescriptor *f = faces[i];
			struct hakios_metal_stencil_face *o = out[i];

			o->compare = f != nil ? (unsigned)[f stencilCompareFunction] : (unsigned)MTLCompareFunctionAlways;
			o->stencil_fail = f != nil ? (unsigned)[f stencilFailureOperation] : (unsigned)MTLStencilOperationKeep;
			o->depth_fail = f != nil ? (unsigned)[f depthFailureOperation] : (unsigned)MTLStencilOperationKeep;
			o->pass = f != nil ? (unsigned)[f depthStencilPassOperation] : (unsigned)MTLStencilOperationKeep;
			o->read_mask = f != nil ? (unsigned)[f readMask] & 0xff : 0xff;
			o->write_mask = f != nil ? (unsigned)[f writeMask] & 0xff : 0xff;
			if (o->compare != (unsigned)MTLCompareFunctionAlways || o->stencil_fail != (unsigned)MTLStencilOperationKeep ||
			    o->depth_fail != (unsigned)MTLStencilOperationKeep || o->pass != (unsigned)MTLStencilOperationKeep) {
				_stencil = YES;
			}
		}
	}
	return self;
}

- (void)dealloc
{
	[_device release];
	[_label release];
	[super dealloc];
}

- (NSString *)label { return _label; }
- (id<MTLDevice>)device { return _device; }
- (MTLResourceID)gpuResourceID { MTLResourceID r = { 0 }; return r; }   /* argument buffers are not served */
- (unsigned)hakiosDepthCompare { return _compare; }
- (BOOL)hakiosDepthWrite { return _write; }
- (BOOL)hakiosStencil { return _stencil; }
- (const struct hakios_metal_stencil_face *)hakiosStencilFront { return &_front; }
- (const struct hakios_metal_stencil_face *)hakiosStencilBack { return &_back; }

@end

@implementation HakiosMetalSamplerState

/* the base declares <MTLSamplerStateSPI>, which adopts the public protocol; declared again here so that a
 * conformsToProtocol: on the public name is a static yes whatever the SPI's adoption list says in this Metal */
+ (void)load
{
	hm_adopt(self, @protocol(MTLSamplerState), "MTLSamplerState");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device sampler:(hakios_metal_sampler *)sampler descriptor:(MTLSamplerDescriptor *)descriptor
{
	/* the designated initialiser, given only what -newSamplerStateWithDescriptor: has already checked it accepts: it
	 * keeps the device (retained), the label (copied) and the pixel format, and answers <MTLSamplerState> from them */
	self = [super initWithDevice:device samplerDescriptor:descriptor];
	if (self == nil) {
		hakios_metal_sampler_free(sampler);
		return nil;
	}
	_hakiosSampler = sampler;
	_hakiosUniqueIdentifier = hm_next_resource_id();
	return self;
}

- (void)dealloc
{
	if (_hakiosSampler != NULL) {
		hakios_metal_sampler_free(_hakiosSampler);   /* a dispatch copied its four words; nothing in flight points at it */
	}
	[super dealloc];
}

- (hakios_metal_sampler *)hakiosSampler { return _hakiosSampler; }

/* The base's -gpuResourceID is -gpuHandle is -uniqueIdentifier, and the last is a nil-stub: a sampler would have
 * gpuResourceID 0, which an argument-buffer encoder would write as a handle. uniqueIdentifier is answered from the
 * textures' counter (never 0, never an address); gpuResourceID is the core's id, what an argument buffer holds for the
 * sampler and a draw or dispatch reading it finds the sampler by. */
- (uint64_t)uniqueIdentifier { return _hakiosUniqueIdentifier; }
- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { hakios_metal_sampler_resource_id(_hakiosSampler) };

	return rid;
}

@end

/* ============================================================================================================
 * The compute pipeline state: one compiled kernel
 * ============================================================================================================ */

@implementation HakiosMetalComputePipelineState

+ (void)load
{
	hm_adopt(self, @protocol(MTLComputePipelineState), "MTLComputePipelineState");
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device kernel:(hakios_metal_kernel *)kernel descriptor:(id)descriptor
{
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		hakios_metal_kernel_free(kernel);
		return nil;
	}
	_device = [device retain];
	_kernel = kernel;
	_label = [[descriptor label] copy];
	return self;
}

- (void)dealloc
{
	if (_kernel != NULL) {
		hakios_metal_kernel_free(_kernel);   /* a dispatch in flight keeps its own reference */
	}
	[_device release];
	[_label release];
	[super dealloc];
}

- (hakios_metal_kernel *)hakiosKernel { return _kernel; }

/* the three numbers the base class answers with nothing: they come from whoever compiled the kernel */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return hakios_metal_kernel_max_threads(_kernel); }
- (NSUInteger)threadExecutionWidth          { return hakios_metal_kernel_execution_width(_kernel); }
- (NSUInteger)staticThreadgroupMemoryLength { return hakios_metal_kernel_threadgroup_memory(_kernel); }
- (id)device                                { return _device; }
- (NSString *)label                         { return _label; }
- (BOOL)supportIndirectCommandBuffers       { return NO; }   /* a dispatch's grid is read here, not by the GPU */

@end

/* ============================================================================================================
 * The render pipeline state: one linked vertex + fragment program
 * ============================================================================================================ */

@implementation HakiosMetalRenderPipelineState

/* the base declares the public protocol itself; declared again so that a conformsToProtocol: is a static yes whatever
 * this Metal's adoption list says, as the sampler does */
+ (void)load
{
	hm_adopt(self, @protocol(MTLRenderPipelineState), "MTLRenderPipelineState");
}

/* boot-arg metal_trace_release (a diagnostic): the release that frees a render pipeline state says so, with its label
 * and who called -- each frame as its image and the offset in it, for the host to name (ipsw dyld a2s). A state freed
 * while a client still draws with it is otherwise seen only as some other object at its address. */
- (oneway void)release
{
	static int traced = -1;

	if (traced < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;
		traced = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_trace_release") != NULL;
	}
	if (traced && [self retainCount] == 1) {
		char what[128];
		NSString *label = [(id<MTLRenderPipelineState>)self label];
		snprintf(what, sizeof(what), "trace: freeing render pipeline state %p \"%s\":", (void *)self,
			 label != nil ? [label UTF8String] : "-");
		hm_print_callers(what);
	}
	[super release];
}

HM_REFUSES_OUT_LOUD

- (instancetype)initWithHakiosDevice:(HakiosMetalDevice *)device program:(hakios_metal_program *)program
			  descriptor:(MTLRenderPipelineDescriptor *)descriptor
{
	/* the designated initialiser, given a descriptor -newRenderPipelineStateWithDescriptor:error: has already checked
	 * (non-nil, the right class, no tessellation-with-ICB): it keeps the label (copied) and the device, reads
	 * supportIndirectCommandBuffers, textureWriteRoundingMode and meshFunction (nil here), and answers <MTLRenderPipelineState> from them */
	self = [super initWithDevice:device pipelineStateDescriptor:descriptor];
	if (self == nil) {
		hakios_metal_program_free(program);
		return nil;
	}
	_hakiosDevice = [device retain];
	_program = program;
	_hakiosUniqueIdentifier = hm_next_resource_id();
	return self;
}

- (void)dealloc
{
	for (id v in [_specialised objectEnumerator]) {
		if ([v isKindOfClass:[NSValue class]]) hakios_metal_program_free((hakios_metal_program *)[v pointerValue]);
	}
	[_specialised release];
	[_fsAir release];
	if (_program != NULL) {
		hakios_metal_program_free(_program);   /* a draw in flight keeps its own reference */
	}
	[_hakiosDevice release];
	[super dealloc];
}

- (hakios_metal_program *)hakiosProgram { return _program; }

/* (ws-hm-plugcpu) HM_PLUG_FAST=1: the draw path's CPU cut (bench/plugin.py HM_PLUGCPU_EDITS); 0 (default) as before */
int
hm_plug_fast(void)
{
	static int on = -1;

	if (on < 0) {
		const char *e = getenv("HM_PLUG_FAST");

		on = e == NULL || e[0] == '\0' || e[0] != '0';
		if (on) hm_print("plug fast: on (HM_PLUG_FAST=1): specialisation cache, bound handles, hooks read once an encoder\n");
	}
	return on;
}

/* boot-arg metal_nospec: every draw with the pipeline's own program, no uber shader specialised */
static BOOL
hm_spec_off(void)
{
	static int off = -1;

	if (off < 0) {
		char args[1024] = {0};
		size_t size = sizeof(args) - 1;

		off = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "metal_nospec") != NULL;
		{   /* (redfin hmv5) HM_SPEC: 0 (default) off, 1 on */
			const char *e = getenv("HM_SPEC");

			if (e == NULL || e[0] == 0 || atoi(e) == 0) off = 1;
			hm_print("uber-shader specialisation %s (HM_SPEC=%s)\n", off ? "off" : "on", e != NULL ? e : "unset");
		}
	}
	return off != 0;
}

/* An uber shader -- a fragment stage of thousands of instructions that reads a small constant buffer -- takes its path
 * through them by that buffer's bytes in every fragment: CoreAnimation's fixed_frag_lph_cpf is 15 000 instructions and
 * one of its draws took 9.6 ms over 1.2 million pixels with its textures' reads gone or not, when the path its
 * configuration takes is 16 to 48 instructions. Such a pipeline keeps its fragment function so that a program can be
 * compiled for each content of the buffer (hakios_metal_program_specialize). */
- (void)hakiosKeepFragment:(NSData *)air constants:(const hakios_metal_constant *)constants count:(unsigned)count
{
	_specBinding = -1;
	if (hakios_metal_program_stage_words(_program, 1) < 4096) return;   /* (redfin hmv7) kept with HM_SPEC=0 too */
	for (unsigned i = 0; i < hakios_metal_program_resource_count(_program, 1); i++) {
		unsigned kind, index, size;

		if (hakios_metal_program_resource(_program, 1, i, &kind, &index, &size) == 0 && kind == HAKIOS_METAL_RESOURCE_CONSTANT_BUFFER &&
		    size != 0 && size <= 256 && (_specBinding < 0 || (unsigned)index < (unsigned)_specBinding)) {
			_specBinding = (int)index;
			_specLength = size;
		}
	}
	if (_specBinding < 0) return;
	_fsAir = [air retain];
	_fsConstantCount = count < 64 ? count : 64;
	memcpy(_fsConstants, constants, _fsConstantCount * sizeof(*constants));
	_specialised = [[NSMutableDictionary alloc] init];
	_specMaskRead = -1;
	_specSeen = 0;
	int hmMaskDone = 0;

	if (hm_spec_mask_on() && _specLength <= sizeof(_specMask)) {   /* (redfin hm-trace) HM_SPEC_MASK_DISK=1: filed by an earlier process */
		unsigned char mask[256];
		const int64_t t0 = hmt_now();
		const int r = hakios_metal_known_control_mask_cached([_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
							       (unsigned)_specBinding, mask, _specLength);

		if (r >= 0) {
			if ((unsigned)r < _specLength) {
				memcpy(_specMask, mask, _specLength);
				__atomic_store_n(&_specMaskRead, r, __ATOMIC_RELEASE);
			}
			hmMaskDone = 1;
			hm_print("spec mask: %s reads %d of %u bytes of its buffer %d: from the disk cache in %.2f ms (HM_SPEC_MASK_DISK)\n",
				 hakios_metal_program_name(_program), r, _specLength, _specBinding, (hmt_now() - t0) / 1e6);
		}
	}
	if (!hmMaskDone && hm_spec_mask_on() && _specLength <= sizeof(_specMask)) {   /* (redfin hm-int4) HM_SPEC_MASK, on a utility queue */
		[self retain];
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			unsigned char mask[256];
			char m[256 + 1] = "";

			hakios_metal_compile_background(1);
			const int r = hakios_metal_known_control_mask([_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
								   (unsigned)_specBinding, mask, _specLength);
			hakios_metal_compile_background(0);
			for (unsigned i = 0; r >= 0 && i < _specLength; i++) m[i] = mask[i] ? 'r' : '.';
			if (r >= 0 && (unsigned)r < _specLength) {   /* (all read: nothing to leave out) */
				memcpy(_specMask, mask, _specLength);
				__atomic_store_n(&_specMaskRead, r, __ATOMIC_RELEASE);
			}
			hm_print("spec mask: %s reads %d of %u bytes of its buffer %d: %s%s\n", hakios_metal_program_name(_program), r, _specLength,
				 _specBinding, r >= 0 ? m : "no mask: ", r >= 0 ? "" : hakios_metal_error());
			[self release];
		});
	}
}

/* (redfin hm-int4) the configurations a pipeline was specialised for, against KEY: the nearest one (fewest bytes
 * apart) and the bytes it differs in, into OUT */
static void
hm_spec_nearest(NSDictionary *seen, NSData *key, char *out, size_t size)
{
	const unsigned char *k = [key bytes];
	NSData *best = nil;
	unsigned bestN = ~0u;

	for (NSData *o in seen) {
		const unsigned char *b = [o bytes];
		unsigned n = 0;

		if (o == key || [o isEqual:key] || [o length] != [key length]) continue;
		for (NSUInteger i = 0; i < [key length]; i++) n += b[i] != k[i];
		if (n < bestN) bestN = n, best = o;
	}
	if (best == nil) {
		snprintf(out, size, "the first");
		return;
	}
	int at = snprintf(out, size, "nearest earlier one differs in %u byte(s):", bestN);
	const unsigned char *b = [best bytes];

	for (NSUInteger i = 0; i < [key length] && at > 0 && (size_t)at + 8 < size; i++) {
		if (b[i] != k[i]) at += snprintf(out + at, size - at, " %u(%02x>%02x)", (unsigned)i, b[i], k[i]);
	}
}

/* the program for a draw whose fragment buffers are BUFFERS: the one compiled for what the deciding buffer holds, or
 * the pipeline's own while that one compiles (on a queue of its own: a compilation is 0.4 s on the host, and a frame
 * must not wait for it). 64 contents at most a pipeline; past them the pipeline's own. */
#define HM_SPEC_QUEUES 3
- (hakios_metal_program *)hakiosProgramFor:(hakios_metal_buffer *const *)buffers offsets:(const uint64_t *)offsets count:(unsigned)count
{
	static dispatch_queue_t compiling[HM_SPEC_QUEUES];
	static unsigned turn;
	static dispatch_once_t once;

	/* (redfin hmv7) the fragment is kept whatever HM_SPEC says (hakiosKeepFragment), so that a blamed or denied uber
	 * shader can still be specialised; HM_SPEC=0 alone draws the pipeline's own program, as before */
	if (_specialised == nil) return _program;
	int wait;
	if (!hm_plug_fast()) {
		wait = hm_v7_wait(_program);
	} else if (_hmFastWait == 1) {   /* (ws-hm-plugcpu) yes stays yes */
		wait = 1;
	} else if (_hmFastWait == 0) {
		wait = hm_v7_wait(_program);
		_hmFastWait = wait ? 1 : 2;
	} else {   /* no: what can turn it is the program's hangs (HM_HANG_BLAME); the rest is the environment, read once */
		const int after = hm_v7_blame_after();

		wait = after && hakios_metal_program_hangs(_program) >= (unsigned)after ? hm_v7_wait(_program) : 0;
		if (wait) _hmFastWait = 1;
	}
	if (!wait && hm_spec_off()) return _program;
	if (_specBinding < 0 || (unsigned)_specBinding >= count || buffers[_specBinding] == NULL) {
		if (wait) hm_v7_left_out(_program, "no configuration buffer bound to fold");
		return wait ? NULL : _program;
	}
	const uint8_t *bytes = (const uint8_t *)hakios_metal_buffer_contents(buffers[_specBinding]);
	const uint64_t length = hakios_metal_buffer_length(buffers[_specBinding]), at = offsets[_specBinding];
	if (bytes == NULL || at > length || length - at < _specLength) {
		if (wait) hm_v7_left_out(_program, "its configuration buffer is shorter than the program reads");
		return wait ? NULL : _program;
	}
	unsigned char hmNoucKey[256];   /* (ws-hm-int12) HM_NOUC: the configuration read once, into cacheable memory */
	if (hakios_metal_nouc() && _specLength <= sizeof(hmNoucKey)) {
		const uint8_t *k = (const uint8_t *)hakios_metal_buffer_read(buffers[_specBinding], at, _specLength, hmNoucKey);

		if (k != NULL) bytes = (const uint8_t *)((uintptr_t)k - (uintptr_t)at);   /* (bytes[at + i] below: K[i]) */
	}
	const int hmMasked = __atomic_load_n(&_specMaskRead, __ATOMIC_ACQUIRE) >= 0;   /* (ws-hm-plugcpu) read once for both */
	unsigned char hmMaskBuf[256];
	const unsigned char *hmKeyPtr = bytes + at;
	if (hmMasked) {
		for (unsigned i = 0; i < _specLength; i++) hmMaskBuf[i] = _specMask[i] ? bytes[at + i] : 0;
		hmKeyPtr = hmMaskBuf;
	}
	const uint32_t hmFastSlot = hm_plug_fast() ? hm_fast_prog_slot(hmKeyPtr, _specLength, hmMasked) : 0;
	if (hm_plug_fast() && _specLength <= sizeof(_hmFastTbl[0].key)) {   /* (GPU-36) 16-entry inline direct-mapped lookup */
		hakios_metal_program *hit = NULL;
		os_unfair_lock_lock(&_hmFastLock);
		struct hm_fast_prog *e = &_hmFastTbl[hmFastSlot];
		if (e->valid && e->masked == (uint8_t)hmMasked && e->len == (uint16_t)_specLength && memcmp(e->key, hmKeyPtr, _specLength) == 0) hit = e->prog;
		os_unfair_lock_unlock(&_hmFastLock);
		if (hit != NULL) return hit;
	}
	NSData *key = [NSData dataWithBytes:hmKeyPtr length:_specLength];
	hakios_metal_program *found = wait ? NULL : _program;
	BOOL start = NO, mine = NO;

	@synchronized(self) {
		id have = [_specialised objectForKey:key];

		if ([have isKindOfClass:[NSValue class]]) {   /* (a failed one is a string, never an NSValue) */
			found = (hakios_metal_program *)[have pointerValue];
			if (hm_plug_fast() && found != NULL && _specLength <= sizeof(_hmFastTbl[0].key)) {
				os_unfair_lock_lock(&_hmFastLock);
				struct hm_fast_prog *e = &_hmFastTbl[hmFastSlot];
				memcpy(e->key, hmKeyPtr, _specLength);
				e->masked = (uint8_t)hmMasked;
				e->len = (uint16_t)_specLength;
				e->prog = found;
				e->valid = 1;
				os_unfair_lock_unlock(&_hmFastLock);
			}
		} else if (have == nil && wait) {
			[_specialised setObject:[NSNull null] forKey:key];   /* (no limit: each one is a configuration CA draws) */
			mine = YES;
		} else if (have == nil && [_specialised count] < 64) {
			[_specialised setObject:(hm_spec_steal_on() ? hm_spec_queued() : [NSNull null]) forKey:key];
			start = YES;
		} else if (wait && have == hm_spec_queued()) {   /* (redfin hm-int5) HM_SPEC_STEAL: queued, not started: this thread compiles it */
			[_specialised setObject:[NSNull null] forKey:key];
			mine = YES;
		} else if (wait && [have isKindOfClass:[NSString class]]) {
			found = NULL;   /* its specialisation failed before */
		}
	}
	if (mine && hm_spec_async()) {   /* (redfin hm-cache / GPU-34) HM_SPEC_ASYNC=1: warm cache sync, cold miss async */
		struct timespec t0, t1;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		hakios_metal_program *cp = hakios_metal_program_specialize_cached(_program, [_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
		                                                                  (unsigned)_specBinding, [key bytes], [key length]);
		if (cp != NULL) {
			clock_gettime(CLOCK_MONOTONIC, &t1);
			@synchronized(self) {
				[_specialised setObject:[NSValue valueWithPointer:cp] forKey:key];
			}
			if (hm_plug_fast() && _specLength <= sizeof(_hmFastTbl[0].key)) {
				os_unfair_lock_lock(&_hmFastLock);
				struct hm_fast_prog *e = &_hmFastTbl[hmFastSlot];
				memcpy(e->key, hmKeyPtr, _specLength);
				e->masked = (uint8_t)hmMasked;
				e->len = (uint16_t)_specLength;
				e->prog = cp;
				e->valid = 1;
				os_unfair_lock_unlock(&_hmFastLock);
			}
			hm_print("specialise (cached, HM_SPEC_ASYNC): %s for %u bytes of its buffer %d: %u instruction words, not %u, in %.2f ms\n",
			         hakios_metal_program_name(_program), _specLength, _specBinding, hakios_metal_program_stage_words(cp, 1),
			         hakios_metal_program_stage_words(_program, 1), (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
			return cp;
		}
		mine = NO;
		start = YES;
		hm_v7_left_out(_program, "its specialisation for this configuration is being compiled (HM_SPEC_ASYNC)");
	} else if (wait && found == NULL && !mine && hm_spec_async()) {
		hm_v7_left_out(_program, "its specialisation for this configuration is being compiled or failed (HM_SPEC_ASYNC)");
		return NULL;
	}
	if (wait && found == NULL && !mine && !start) {
		/* being specialised on the queue (asked for before the blame): wait for it, up to 5 s */
		for (int i = 0; i < 2500 && found == NULL; i++) {
			id have;

			@synchronized(self) {
				have = [_specialised objectForKey:key];
			}
			if ([have isKindOfClass:[NSValue class]]) found = (hakios_metal_program *)[have pointerValue];
			else if (![have isKindOfClass:[NSNull class]]) break;
			else usleep(2000);
		}
		if (found == NULL) hm_v7_left_out(_program, "its specialisation for this configuration failed or is not done in 5 s");
		return found;
	}
	if (mine) {
		struct timespec t0, t1;
		double ca[9], cb[9];

		hm_compile_snap(ca);
		clock_gettime(CLOCK_MONOTONIC, &t0);
		hakios_metal_program *p = hakios_metal_program_specialize(_program, [_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
									 (unsigned)_specBinding, [key bytes], [key length]);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		hm_compile_snap(cb);
		hm_tr_event("specialise (waited for) %s: %.0f ms", hakios_metal_program_name(_program),
			    (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);   /* (redfin hmv8) */
		{   /* (redfin hm-cache) where the stage came from, the CPU time, and the configuration's bytes */
			char hex[2 * 256 + 1] = "";
			const unsigned char *kb = [key bytes];

			char near[400] = "";

			for (NSUInteger i = 0; i < [key length] && i < 256; i++) snprintf(hex + 2 * i, 3, "%02x", kb[i]);
			@synchronized(self) {   /* (redfin hm-int4) which configuration this is, and how it differs */
				_specSeen++;
				hm_spec_nearest(_specialised, key, near, sizeof(near));
			}
			hm_print("specialise (waited for, hmv7): %s for %u bytes of its buffer %d: %s%u instruction words, not %u, in %.0f ms "
				 "(%s; CPU %.0f ms, front end %.0f, folding %.0f); configuration %s (#%u, %s%s)\n",
				 hakios_metal_program_name(_program), _specLength, _specBinding, p != NULL ? "" : "FAILED: ",
				 p != NULL ? hakios_metal_program_stage_words(p, 1) : 0, hakios_metal_program_stage_words(_program, 1),
				 (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6, hm_compile_source(ca, cb), cb[4] - ca[4],
				 cb[5] - ca[5], cb[6] - ca[6], hex, _specSeen, near, _specMaskRead >= 0 ? "; never-read bytes masked" : "");
		}
		if (p == NULL) hm_print("specialise: %s\n", hakios_metal_error());
		@synchronized(self) {
			[_specialised setObject:p != NULL ? (id)[NSValue valueWithPointer:p] : (id)@"failed" forKey:key];
		}
		if (p == NULL) hm_v7_left_out(_program, "its specialisation for this configuration failed");
		return p;
	}
	if (start) {
		dispatch_once(&once, ^{
			dispatch_queue_attr_t attr = hm_spec_qos_on() ?   /* (redfin hm-cache) HM_SPEC_QOS */
				dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0) : DISPATCH_QUEUE_SERIAL;
			for (unsigned qi = 0; qi < HM_SPEC_QUEUES; qi++) compiling[qi] = dispatch_queue_create("hakios.metal.specialise", attr);
		});
		[self retain];
		dispatch_async(compiling[__atomic_fetch_add(&turn, 1, __ATOMIC_RELAXED) % HM_SPEC_QUEUES], ^{
			struct timespec t0, t1;

			if (hm_spec_steal_on() && !wait) {   /* (redfin hm-int5) taken over by a waiting thread (not wait==1 HM_SPEC_ASYNC which stores NSNull) */
				BOOL taken;

				@synchronized(self) {
					taken = [_specialised objectForKey:key] != hm_spec_queued();
					if (!taken) [_specialised setObject:[NSNull null] forKey:key];
				}
				if (taken) {
					if (hm_fps_on()) hm_print("specialise: %s: a waiting draw compiled it first (HM_SPEC_STEAL)\n", hakios_metal_program_name(_program));
					[self release];
					return;
				}
			}
			clock_gettime(CLOCK_MONOTONIC, &t0);
			if (hm_spec_qos_on()) hakios_metal_compile_background(1);   /* (redfin hm-cache) the background compiler */
			hakios_metal_program *p = hakios_metal_program_specialize(_program, [_fsAir bytes], [_fsAir length], _fsConstants, _fsConstantCount,
										 (unsigned)_specBinding, [key bytes], [key length]);
			hakios_metal_compile_background(0);   /* (a GCD worker: nothing kept for its next block) */
			clock_gettime(CLOCK_MONOTONIC, &t1);
			if (p == NULL) {
				hm_print("specialise: %s for its buffer %d: %s; its own program goes on\n", hakios_metal_program_name(_program), _specBinding,
					 hakios_metal_error());
			} else if (hm_fps_on() || hm_spec_async()) {
				hm_print("specialise: %s for %u bytes of its buffer %d: %u instruction words, not %u, in %.0f ms\n", hakios_metal_program_name(_program),
					 _specLength, _specBinding, hakios_metal_program_stage_words(p, 1), hakios_metal_program_stage_words(_program, 1),
					 (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
			}
			@synchronized(self) {
				[_specialised setObject:p != NULL ? (id)[NSValue valueWithPointer:p] : (id)@"failed" forKey:key];
			}
			[self release];
		});
	}
	return found;
}

/* The base's uniqueIdentifier is a nil-stub and its gpuResourceID is the resourceIndex ivar (0): a pipeline would be
 * told apart from every other by nothing. Answered from the textures' counter, for the same reason (never 0, never an
 * address). Matters only to argument buffers and indirect command buffers, neither of which is here. */
- (uint64_t)uniqueIdentifier { return _hakiosUniqueIdentifier; }

- (MTLResourceID)gpuResourceID
{
	MTLResourceID rid = { _hakiosUniqueIdentifier };

	return rid;
}

@end
