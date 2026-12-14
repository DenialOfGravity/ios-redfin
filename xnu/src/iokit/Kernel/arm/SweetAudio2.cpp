/*
 * KMV-09: Native kernel IOAudio2Device driver for redfin (Pixel 5).
 *
 * Replaces userland CoreAudio AudioServerPlugIn (phone/audio/audio_plugin.c)
 * by publishing Apple-native IOAudio2Device services directly in IORegistry:
 *   - "Speaker"        (48 kHz 2ch out -> sweet_sound, 2ch silent in, volume control)
 *   - "Hawking"        (48 kHz 1ch silent in; mandatory VirtualAudio companion)
 *   - "Actuator"       (48 kHz 1ch out -> haptic decoupling -> sweet_haptic_drive)
 *   - "Codec"          (48 kHz 1ch in <- sweet_mic, 2ch out -> Receiver, 'imic' + Receiver mute elem 3)
 *   - "Baseband Voice" (8/16 kHz 1ch in/out <-> sweet_voicedev, 'bb2w' clock; replaces SweetABP bbv stub)
 *
 * ABI verified against iOS 16.7 CoreAudio.framework (AMCP::IOAudio2 + HALS_IOA2*):
 *   - Properties: "device UID", "device name", "model UID", "device manufacturer",
 *     "transport type", "clock domain", "sample rate" (signed 32.32 fixed-point),
 *     "io buffer frame size", "input/output latency", "input/output safety offset",
 *     "wants input trap", "wants output trap", "input streams", "output streams", "controls".
 *   - External methods: 0 StartIO, 1 StopIO, 2 SetControlValue, 3 PerformConfigChange,
 *     4 SetNominalSampleRate (8B 32.32 fixed), 5 SetStreamCurrentFormat (scalar streamID + 40B desc),
 *     6 SetStreamActive, 10 StartIOWithFlags, 11 StopIOWithFlags.
 *   - Trap 0 (DoIO): IOConnectTrap6(conn, 0, isInput, numFrames, sampleTime_hi, sampleTime_lo,
 *     hostTime_hi, hostTime_lo).
 *   - clientMemoryForType: 0 -> IOAudio2EngineStatus (>= 40B); 0x10000000 + streamID -> ring buffer.
 *   - Notification port (type 0): mach_msg_header_t + pad(4) + count(4) + IOAudio2Notification[N] (32B each).
 *
 * Controlled by kern.sweet_ioaudio2 (boot-arg ioaudio2=0|1 or runtime sysctl).
 */
#include <pexpert/arm64/board_config.h>
#if defined(ARM64_BOARD_CONFIG_SWEET)

#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSAtomic.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/message.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

extern "C" {
#include "../../../bsd/dev/sweet_audio_abi.h"
extern kern_return_t mach_msg_send_from_kernel_with_options(
    mach_msg_header_t *msg, mach_msg_size_t send_size,
    mach_msg_option_t option, mach_msg_timeout_t timeout_val);
}

#define SA2_LOG(...)  IOLog("SWEET IOAUDIO2: " __VA_ARGS__)
#define SA2_DBG(...)  do { if (sweet_ioaudio2_debug) IOLog("SWEET IOAUDIO2: " __VA_ARGS__); } while (0)

/* ---- FourCC constants matching CoreAudio / AudioHardwareBase.h ---- */
#define FOURCC(a, b, c, d) \
	(((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
	 ((uint32_t)(uint8_t)(c) << 8)  | ((uint32_t)(uint8_t)(d)))

enum {
	kSA2TransportBuiltIn   = FOURCC('b', 'l', 't', 'n'),
	kSA2FormatLPCM         = FOURCC('l', 'p', 'c', 'm'),
	kSA2FormatFlagsS16     = 0x0000000Cu, /* kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked */
	kSA2TerminalSpeaker    = FOURCC('s', 'p', 'k', 'r'),
	kSA2TerminalMic        = FOURCC('m', 'i', 'c', 'r'),

	kSA2ScopeGlobal        = FOURCC('g', 'l', 'o', 'b'),
	kSA2ScopeInput         = FOURCC('i', 'n', 'p', 't'),
	kSA2ScopeOutput        = FOURCC('o', 'u', 't', 'p'),

	kSA2ClassLevel         = FOURCC('l', 'e', 'v', 'l'),
	kSA2ClassVolume        = FOURCC('v', 'l', 'm', 'e'),
	kSA2ClassBoolean       = FOURCC('t', 'o', 'g', 'l'),
	kSA2ClassMute          = FOURCC('m', 'u', 't', 'e'),
	kSA2ClassSelector      = FOURCC('s', 'l', 'c', 't'),
	kSA2ClassDataSource    = FOURCC('d', 's', 'r', 'c'),
	kSA2ClassClockSource   = FOURCC('c', 'l', 'c', 'k'),

	kSA2MicBottom          = FOURCC('i', 'm', 'i', 'c'),
	kSA2ClockBaseband      = FOURCC('b', 'b', '2', 'w'),
	kSA2NotifConfigChange  = FOURCC('c', 'o', 'n', 'f'),
};

/* ---- IOAudio2 ABI structs ---- */
struct IOAudio2EngineStatus {
	uint64_t sampleTime;           /* +0x00 (read via ldr q0 with hostTime) */
	uint64_t hostTime;             /* +0x08 */
	uint64_t timeStampSeed;        /* +0x10 */
	uint64_t clientInputPosition;  /* +0x18 */
	uint64_t clientOutputPosition; /* +0x20 */
	uint64_t engineRunning;        /* +0x28 */
} __attribute__((aligned(16)));

struct IOAudio2StreamDescription {
	int64_t  sampleRateFixed32_32; /* +0x00 */
	uint32_t formatID;             /* +0x08 */
	uint32_t formatFlags;          /* +0x0c */
	uint32_t bytesPerPacket;       /* +0x10 */
	uint32_t framesPerPacket;      /* +0x14 */
	uint32_t bytesPerFrame;        /* +0x18 */
	uint32_t channelsPerFrame;     /* +0x1c */
	uint32_t bitsPerChannel;       /* +0x20 */
	uint32_t reserved;             /* +0x24 */
};
static_assert(sizeof(IOAudio2StreamDescription) == 40, "IOAudio2StreamDescription must be 40 bytes");

struct IOAudio2Notification {
	uint32_t objectID;             /* +0x00 */
	uint32_t type;                 /* +0x04 ('conf' etc.) */
	uint64_t data[3];              /* +0x08..+0x1f */
};
static_assert(sizeof(IOAudio2Notification) == 32, "IOAudio2Notification must be 32 bytes");

struct IOAudio2NotificationMsg {
	mach_msg_header_t    hdr;      /* +0x00 (24 bytes) */
	uint32_t             pad;      /* +0x18 */
	uint32_t             count;    /* +0x1c */
	IOAudio2Notification notif;    /* +0x20 (32 bytes) */
};
static_assert(sizeof(IOAudio2NotificationMsg) == sizeof(mach_msg_header_t) + 40, "IOAudio2NotificationMsg payload must be 40 bytes");

enum {
	kIOA2SelStartIO                = 0,
	kIOA2SelStopIO                 = 1,
	kIOA2SelSetControlValue        = 2,
	kIOA2SelPerformConfigChange    = 3,
	kIOA2SelSetNominalSampleRate   = 4,
	kIOA2SelSetStreamCurrentFormat = 5,
	kIOA2SelSetStreamActive        = 6,
	kIOA2SelMoveDataExchange       = 7,
	kIOA2SelSetMultiControlValue   = 8,
	kIOA2SelMoveBlockControlData   = 9,
	kIOA2SelStartIOWithFlags       = 10,
	kIOA2SelStopIOWithFlags        = 11,
};

enum {
	kIOA2MemEngineStatus = 0,
	kIOA2MemStreamBase   = 0x10000000u,
};

enum SA2Role {
	kRoleSpeaker = 0,
	kRoleHawking,
	kRoleActuator,
	kRoleCodec,
	kRoleBasebandVoice,
	kRoleCount
};

/* ---- Shared cross-device state (Speaker <-> Actuator haptic decoupling, Codec Receiver <-> Speaker yield) ---- */
static uint64_t gTicksPerSec;

#define SA2_SPK_BLOCKS    64u
#define SA2_SPK_AUDIBLE   64
#define SA2_HAP_ACTIVE    1000
#define SA2_HAP_BURST_END_MS 30u
#define SA2_HAP_NEAR_MS      30u
#define SA2_HAP_DECIDE_MS    12u
#define SA2_HAP_PAIRED_MS    60u
#define SA2_HAP_RECHECK_MS   100u

static struct {
	uint64_t start;
	uint64_t end;
	uint32_t seq;
	int      peak;
} gSpkBlocks[SA2_SPK_BLOCKS];
static uint32_t gSpkNext;

static volatile uint32_t gReceiverMuted = 1;
static volatile uint64_t gRxLastHost = 0;

static inline uint64_t
sa2_ms_to_ticks(uint32_t ms)
{
	return (gTicksPerSec * (uint64_t)ms) / 1000ULL;
}

static inline uint64_t
sa2_frames_to_ticks(uint64_t frames, uint32_t rate)
{
	if (rate == 0) {
		rate = 48000u;
	}
	if ((gTicksPerSec % (uint64_t)rate) == 0) {
		return frames * (gTicksPerSec / (uint64_t)rate);
	}
	uint64_t secs = frames / (uint64_t)rate;
	uint64_t rem  = frames % (uint64_t)rate;
	return secs * gTicksPerSec + (rem * gTicksPerSec) / (uint64_t)rate;
}

static void
sa2_speaker_note(const int16_t *samples, uint32_t frames, uint64_t when)
{
	int peak = 0;
	for (uint32_t i = 0; i < frames * 2u; i++) {
		int v = samples[i] < 0 ? -(int)samples[i] : (int)samples[i];
		if (v > peak) {
			peak = v;
		}
	}
	uint32_t idx = __atomic_fetch_add(&gSpkNext, 1u, __ATOMIC_RELAXED) % SA2_SPK_BLOCKS;
	uint32_t s = __atomic_load_n(&gSpkBlocks[idx].seq, __ATOMIC_RELAXED);
	__atomic_store_n(&gSpkBlocks[idx].seq, s + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	__atomic_store_n(&gSpkBlocks[idx].start, when, __ATOMIC_RELAXED);
	__atomic_store_n(&gSpkBlocks[idx].peak, peak, __ATOMIC_RELAXED);
	__atomic_store_n(&gSpkBlocks[idx].end, when + sa2_frames_to_ticks(frames, 48000u), __ATOMIC_RELAXED);
	__atomic_store_n(&gSpkBlocks[idx].seq, s + 2u, __ATOMIC_RELEASE);
}

static bool
sa2_speaker_audible(uint64_t from, uint64_t to)
{
	for (uint32_t i = 0; i < SA2_SPK_BLOCKS; i++) {
		for (uint32_t tries = 0; tries < 4; tries++) {
			uint32_t s1 = __atomic_load_n(&gSpkBlocks[i].seq, __ATOMIC_ACQUIRE);
			if (s1 & 1u) {
				continue;
			}
			uint64_t start = __atomic_load_n(&gSpkBlocks[i].start, __ATOMIC_RELAXED);
			uint64_t end   = __atomic_load_n(&gSpkBlocks[i].end, __ATOMIC_RELAXED);
			int peak       = __atomic_load_n(&gSpkBlocks[i].peak, __ATOMIC_RELAXED);
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			uint32_t s2 = __atomic_load_n(&gSpkBlocks[i].seq, __ATOMIC_RELAXED);
			if (s1 != s2) {
				continue;
			}
			if (end != 0 && peak > SA2_SPK_AUDIBLE && start <= to && end >= from) {
				return true;
			}
			break;
		}
	}
	return false;
}

/* ---- Haptic decoupling state (Actuator I/O thread) ---- */
struct SA2HapticState {
	bool     in_burst, decided, with_sound, rechecked;
	uint64_t onset, last_active;
	uint32_t bursts, haptic_bursts, sound_bursts;
	uint64_t felt, muted, frames;
	int      peak;
};

static bool
sa2_actuator_felt(SA2HapticState *hr, int peak, uint64_t when, uint32_t frames)
{
	uint64_t near = sa2_ms_to_ticks(SA2_HAP_NEAR_MS);
	uint64_t end  = when + sa2_frames_to_ticks(frames, 48000u);
	int mode = sweet_haptic_mode;

	if (peak >= SA2_HAP_ACTIVE) {
		if (!hr->in_burst || when > hr->last_active + sa2_ms_to_ticks(SA2_HAP_BURST_END_MS)) {
			hr->in_burst = true;
			hr->decided = hr->with_sound = hr->rechecked = false;
			hr->onset = when;
			hr->bursts++;
		}
		hr->last_active = end;
	}
	if (mode == 1) {
		return true;
	}
	uint64_t w_lo = when > near ? when - near : 0;
	if (mode == 2) {
		return !sa2_speaker_audible(w_lo, end + near);
	}
	if (!hr->in_burst) {
		return true;
	}
	if (!hr->decided && end >= hr->onset + sa2_ms_to_ticks(SA2_HAP_DECIDE_MS)) {
		hr->decided = true;
		uint64_t o_lo = hr->onset > near ? hr->onset - near : 0;
		hr->with_sound = sa2_speaker_audible(o_lo, hr->onset + near);
		if (hr->with_sound) {
			hr->sound_bursts++;
		} else {
			hr->haptic_bursts++;
		}
	}
	if (hr->decided && !hr->with_sound && !hr->rechecked &&
	    end >= hr->onset + sa2_ms_to_ticks(SA2_HAP_RECHECK_MS)) {
		hr->rechecked = true;
		uint64_t o_lo = hr->onset > near ? hr->onset - near : 0;
		if (sa2_speaker_audible(o_lo, hr->onset + near)) {
			hr->with_sound = true;
			hr->haptic_bursts--;
			hr->sound_bursts++;
		}
	}
	if (!hr->decided || !hr->with_sound) {
		return true;
	}
	if (when < hr->onset + sa2_ms_to_ticks(SA2_HAP_PAIRED_MS)) {
		return true;
	}
	return !sa2_speaker_audible(w_lo, end + near);
}

/* ---- Baseband Voice FIFO (mirrors phone/audio/audio_plugin.c stage 4) ---- */
#define SA2_BB_FIFO 4096u /* power of two, 256 ms @ 16 kHz */
struct SA2BBState {
	int16_t  fifo[SA2_BB_FIFO];
	uint32_t head, tail;
	bool     primed;
	bool     open;
	int16_t  dl_prev;
	uint32_t call_seen;
	uint64_t dl_frames, ul_frames, dl_under, dl_trim, ul_trim;
	int      dl_peak, ul_peak;
};

static void
sa2_bb_fifo_push(SA2BBState *bb, int16_t v)
{
	if (bb->head - bb->tail >= SA2_BB_FIFO) {
		bb->tail++;
		bb->dl_trim++;
	}
	bb->fifo[bb->head++ & (SA2_BB_FIFO - 1u)] = v;
}

static void
sa2_bb_fifo_put(SA2BBState *bb, const int16_t *s, uint32_t n, uint32_t krate, uint32_t drate)
{
	for (uint32_t i = 0; i < n; i++) {
		int v = s[i] < 0 ? -(int)s[i] : (int)s[i];
		if (v > bb->dl_peak) {
			bb->dl_peak = v;
		}
	}
	if (krate == drate || (krate != 2u * drate && drate != 2u * krate)) {
		for (uint32_t i = 0; i < n; i++) {
			sa2_bb_fifo_push(bb, s[i]);
		}
	} else if (krate == 2u * drate) {
		for (uint32_t i = 0; i + 1u < n; i += 2u) {
			sa2_bb_fifo_push(bb, (int16_t)(((int32_t)s[i] + s[i + 1u]) / 2));
		}
	} else {
		for (uint32_t i = 0; i < n; i++) {
			sa2_bb_fifo_push(bb, (int16_t)(((int32_t)bb->dl_prev + s[i]) / 2));
			sa2_bb_fifo_push(bb, s[i]);
			bb->dl_prev = s[i];
		}
	}
	if (n > 0) {
		bb->dl_prev = s[n - 1u];
	}
}

/* ---- Forward declarations ---- */
class IOAudio2DeviceUserClient;

/* ---- IOAudio2Device (IOService) ---- */
class IOAudio2Device : public IOService {
	OSDeclareDefaultStructors(IOAudio2Device);

public:
	SA2Role  fRole;
	const char *fUID;
	const char *fManufacturer;
	IOLock  *fLock;

	/* Stream geometry */
	uint32_t fRingFrames;
	volatile uint32_t fSampleRate;
	uint32_t fPendingRate;

	uint32_t fOutStreamID;     /* 0 = none */
	uint32_t fOutChannels;
	uint32_t fInStreamID;      /* 0 = none */
	uint32_t fInChannels;
	volatile uint32_t fOutActive;
	volatile uint32_t fInActive;

	/* Shared memory buffers (allocated once in initRole, freed in free()) */
	IOBufferMemoryDescriptor *fStatusMD;
	IOAudio2EngineStatus     *fStatus;
	IOBufferMemoryDescriptor *fOutMD;
	int16_t                  *fOutBuf;
	IOBufferMemoryDescriptor *fInMD;
	int16_t                  *fInBuf;

	/* Clock & timer */
	volatile uint32_t fRunning;
	uint64_t fAnchor;
	uint64_t fPeriods;
	thread_call_t fClockCall;

	/* Controls */
	uint32_t fSpeakerVolRaw;   /* 0..384 (0 = -48 dB, 384 = 0 dB) */

	/* Role-specific RT state */
	SA2HapticState fHaptic;
	SA2BBState     fBB;
	uint64_t       fRxFrames, fRxPlayed, fRxDropped, fSpkYielded;
	uint64_t       fMicFrames, fMicHeard;
	int            fMicPeak;

	/* Active user client for notifications */
	IOAudio2DeviceUserClient *fClient;

	bool initRole(SA2Role role);
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE;

	/* Property builders */
	OSDictionary *makeFormatDict(uint32_t rate, uint32_t channels, bool isRange);
	OSDictionary *makeStreamDict(uint32_t streamID, uint32_t channels, uint32_t terminalType, bool multiRate);
	void rebuildProperties(void);

	/* Lifecycle / control / IO */
	IOReturn startIO(void);
	IOReturn stopIO(void);
	void     updateClockLocked(uint64_t now);
	static void clockTimerCb(thread_call_param_t p0, thread_call_param_t p1);

	IOReturn setControlValue(uint32_t ctrlID, uint32_t val, uint32_t *actualOut);
	IOReturn setStreamActive(uint32_t streamID, bool active);
	IOReturn requestSampleRate(uint32_t newRate);
	IOReturn performConfigChange(const IOAudio2Notification *notif);
	IOReturn doIO(bool isInput, uint32_t numFrames, uint64_t sampleTime, uint64_t hostTime);

	IOMemoryDescriptor *memoryForType(uint32_t type);
};
OSDefineMetaClassAndStructors(IOAudio2Device, IOService);

/* ---- IOAudio2DeviceUserClient ---- */
class IOAudio2DeviceUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOAudio2DeviceUserClient);

	IOAudio2Device *fDev;
	task_t          fTask;
	IOLock         *fNotifLock;
	mach_port_t     fNotifPort;
	uint32_t        fClientIOStarts;

public:
	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;

	IOReturn registerNotificationPort(mach_port_t port, UInt32 type, UInt32 refCon) APPLE_KEXT_OVERRIDE;
	IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	IOExternalTrap *getTargetAndTrapForIndex(IOService **targetP, UInt32 index) APPLE_KEXT_OVERRIDE;

	IOReturn trapDoIO(uintptr_t p1, uintptr_t p2, uintptr_t p3, uintptr_t p4, uintptr_t p5, uintptr_t p6);
	bool     sendConfigChangeNotif(uint64_t data0);
};
OSDefineMetaClassAndStructors(IOAudio2DeviceUserClient, IOUserClient);

/* ---- Property helpers ---- */
static void
dictSetU32(OSDictionary *d, const char *k, uint32_t v)
{
	OSNumber *n = OSNumber::withNumber((unsigned long long)(v), 32);
	if (n) {
		d->setObject(k, n);
		n->release();
	}
}

static void
dictSetS32(OSDictionary *d, const char *k, int32_t v)
{
	OSNumber *n = OSNumber::withNumber((unsigned long long)((uint64_t)(uint32_t)v), 32);
	if (n) {
		d->setObject(k, n);
		n->release();
	}
}

static void
dictSetU64(OSDictionary *d, const char *k, uint64_t v)
{
	OSNumber *n = OSNumber::withNumber((unsigned long long)(v), 64);
	if (n) {
		d->setObject(k, n);
		n->release();
	}
}

static void
dictSetStr(OSDictionary *d, const char *k, const char *s)
{
	OSString *str = OSString::withCString(s);
	if (str) {
		d->setObject(k, str);
		str->release();
	}
}

OSDictionary *
IOAudio2Device::makeFormatDict(uint32_t rate, uint32_t channels, bool isRange)
{
	OSDictionary *fmt = OSDictionary::withCapacity(10);
	if (!fmt) {
		return NULL;
	}
	uint64_t rateFixed = ((uint64_t)rate) << 32;
	if (isRange) {
		dictSetU64(fmt, "min sample rate", rateFixed);
		dictSetU64(fmt, "max sample rate", rateFixed);
	} else {
		dictSetU64(fmt, "sample rate", rateFixed);
	}
	uint32_t bpf = channels * 2u;
	dictSetU32(fmt, "format ID", kSA2FormatLPCM);
	dictSetU32(fmt, "format flags", kSA2FormatFlagsS16);
	dictSetU32(fmt, "bytes per packet", bpf);
	dictSetU32(fmt, "frames per packet", 1u);
	dictSetU32(fmt, "bytes per frame", bpf);
	dictSetU32(fmt, "channels per frame", channels);
	dictSetU32(fmt, "bits per channel", 16u);
	return fmt;
}

OSDictionary *
IOAudio2Device::makeStreamDict(uint32_t streamID, uint32_t channels, uint32_t terminalType, bool multiRate)
{
	OSDictionary *sd = OSDictionary::withCapacity(8);
	if (!sd) {
		return NULL;
	}
	dictSetU32(sd, "stream ID", streamID);
	dictSetU32(sd, "starting channel", 1u);
	dictSetU32(sd, "terminal type", terminalType);
	dictSetU32(sd, "buffer mapping options", kIOMapAnywhere);

	OSDictionary *cur = makeFormatDict(fSampleRate, channels, false);
	if (cur) {
		sd->setObject("current format", cur);
		cur->release();
	}

	OSArray *avail = OSArray::withCapacity(multiRate ? 2 : 1);
	if (avail) {
		if (multiRate) {
			OSDictionary *f8  = makeFormatDict(8000u, channels, true);
			OSDictionary *f16 = makeFormatDict(16000u, channels, true);
			if (f8)  { avail->setObject(f8);  f8->release(); }
			if (f16) { avail->setObject(f16); f16->release(); }
		} else {
			OSDictionary *f48 = makeFormatDict(fSampleRate, channels, true);
			if (f48) { avail->setObject(f48); f48->release(); }
		}
		sd->setObject("available formats", avail);
		avail->release();
	}
	return sd;
}

void
IOAudio2Device::rebuildProperties(void)
{
	setProperty(kIOUserClientClassKey, "IOAudio2DeviceUserClient");
	setProperty("device UID", fUID);
	setProperty("device name", fUID);
	setProperty("model UID", fUID);
	setProperty("device manufacturer", fManufacturer);

	OSNumber *n;
	n = OSNumber::withNumber((unsigned long long)((uint32_t)kSA2TransportBuiltIn), 32);
	if (n) { setProperty("transport type", n); n->release(); }

	n = OSNumber::withNumber((unsigned long long)(0u), 32);
	if (n) {
		setProperty("clock domain", n);
		setProperty("input latency", n);
		setProperty("output latency", n);
		setProperty("input safety offset", n);
		setProperty("output safety offset", n);
		n->release();
	}

	n = OSNumber::withNumber((unsigned long long)(((uint64_t)fSampleRate) << 32), 64);
	if (n) { setProperty("sample rate", n); n->release(); }

	n = OSNumber::withNumber((unsigned long long)(fRingFrames), 32);
	if (n) { setProperty("io buffer frame size", n); n->release(); }

	bool wantsIn  = (fRole == kRoleCodec || fRole == kRoleBasebandVoice);
	bool wantsOut = (fRole == kRoleSpeaker || fRole == kRoleActuator || fRole == kRoleCodec || fRole == kRoleBasebandVoice);
	setProperty("wants input trap", wantsIn ? kOSBooleanTrue : kOSBooleanFalse);
	setProperty("wants output trap", wantsOut ? kOSBooleanTrue : kOSBooleanFalse);
	setProperty("supports prewarming", kOSBooleanFalse);
	setProperty("is running", fRunning ? kOSBooleanTrue : kOSBooleanFalse);

	bool multiRate = (fRole == kRoleBasebandVoice);

	OSArray *inStreams = OSArray::withCapacity(1);
	if (inStreams) {
		if (fInStreamID != 0) {
			OSDictionary *sd = makeStreamDict(fInStreamID, fInChannels, kSA2TerminalMic, multiRate);
			if (sd) { inStreams->setObject(sd); sd->release(); }
		}
		setProperty("input streams", inStreams);
		inStreams->release();
	}

	OSArray *outStreams = OSArray::withCapacity(1);
	if (outStreams) {
		if (fOutStreamID != 0) {
			OSDictionary *sd = makeStreamDict(fOutStreamID, fOutChannels, kSA2TerminalSpeaker, multiRate);
			if (sd) { outStreams->setObject(sd); sd->release(); }
		}
		setProperty("output streams", outStreams);
		outStreams->release();
	}

	OSArray *controls = OSArray::withCapacity(2);
	if (controls) {
		if (fRole == kRoleSpeaker) {
			/* Speaker output volume: 0..384 -> -48.0..0.0 dB in 0.125 dB steps */
			OSDictionary *c = OSDictionary::withCapacity(12);
			if (c) {
				dictSetU32(c, "control ID", 1u);
				dictSetU32(c, "base class", kSA2ClassLevel);
				dictSetU32(c, "class", kSA2ClassVolume);
				dictSetU32(c, "scope", kSA2ScopeOutput);
				dictSetU32(c, "element", 0u);
				c->setObject("read only", kOSBooleanFalse);
				dictSetU32(c, "value", fSpeakerVolRaw);
				dictSetU32(c, "minimum value", 0u);
				dictSetU32(c, "maximum value", 384u);
				dictSetU32(c, "transfer function", 0u);

				OSArray *rm = OSArray::withCapacity(1);
				OSDictionary *seg = OSDictionary::withCapacity(4);
				if (rm && seg) {
					dictSetS32(seg, "start int value", 0);
					dictSetU64(seg, "start db value", (uint64_t)((int64_t)(-48) << 32));
					dictSetU32(seg, "integer steps", 384u);
					dictSetU64(seg, "db per step", (uint64_t)(1ULL << 29)); /* 0.125 dB */
					rm->setObject(seg);
					c->setObject("range map", rm);
				}
				OSSafeReleaseNULL(seg);
				OSSafeReleaseNULL(rm);
				controls->setObject(c);
				c->release();
			}
		} else if (fRole == kRoleCodec) {
			/* Control 1: Input DataSource ('imic' = Bottom microphone) */
			OSDictionary *src = OSDictionary::withCapacity(10);
			if (src) {
				dictSetU32(src, "control ID", 1u);
				dictSetU32(src, "base class", kSA2ClassSelector);
				dictSetU32(src, "class", kSA2ClassDataSource);
				dictSetU32(src, "scope", kSA2ScopeInput);
				dictSetU32(src, "element", 0u);
				src->setObject("read only", kOSBooleanFalse);
				src->setObject("multi-selector", kOSBooleanFalse);
				dictSetU32(src, "value", kSA2MicBottom);

				OSArray *sels = OSArray::withCapacity(1);
				OSDictionary *item = OSDictionary::withCapacity(2);
				if (sels && item) {
					dictSetU32(item, "value", kSA2MicBottom);
					dictSetStr(item, "name", "Bottom");
					sels->setObject(item);
					src->setObject("selectors", sels);
				}
				OSSafeReleaseNULL(item);
				OSSafeReleaseNULL(sels);
				controls->setObject(src);
				src->release();
			}
			/* Control 2: Output Mute on element 3 (Receiver route switch for VirtualAudio) */
			OSDictionary *mute = OSDictionary::withCapacity(8);
			if (mute) {
				dictSetU32(mute, "control ID", 2u);
				dictSetU32(mute, "base class", kSA2ClassBoolean);
				dictSetU32(mute, "class", kSA2ClassMute);
				dictSetU32(mute, "scope", kSA2ScopeOutput);
				dictSetU32(mute, "element", 3u);
				mute->setObject("read only", kOSBooleanFalse);
				dictSetU32(mute, "value", gReceiverMuted ? 1u : 0u);
				controls->setObject(mute);
				mute->release();
			}
		} else if (fRole == kRoleBasebandVoice) {
			/* Control 1: Clock Source ('bb2w' = Baseband) */
			OSDictionary *clk = OSDictionary::withCapacity(10);
			if (clk) {
				dictSetU32(clk, "control ID", 1u);
				dictSetU32(clk, "base class", kSA2ClassSelector);
				dictSetU32(clk, "class", kSA2ClassClockSource);
				dictSetU32(clk, "scope", kSA2ScopeGlobal);
				dictSetU32(clk, "element", 0u);
				clk->setObject("read only", kOSBooleanFalse);
				clk->setObject("multi-selector", kOSBooleanFalse);
				dictSetU32(clk, "value", kSA2ClockBaseband);

				OSArray *sels = OSArray::withCapacity(1);
				OSDictionary *item = OSDictionary::withCapacity(2);
				if (sels && item) {
					dictSetU32(item, "value", kSA2ClockBaseband);
					dictSetStr(item, "name", "Baseband");
					sels->setObject(item);
					clk->setObject("selectors", sels);
				}
				OSSafeReleaseNULL(item);
				OSSafeReleaseNULL(sels);
				controls->setObject(clk);
				clk->release();
			}
		}
		setProperty("controls", controls);
		controls->release();
	}
}

bool
IOAudio2Device::initRole(SA2Role role)
{
	if (!IOService::init()) {
		return false;
	}
	fRole = role;
	fManufacturer = "redwood";
	fLock = IOLockAlloc();
	if (!fLock) {
		return false;
	}
	fRunning = 0;
	fSpeakerVolRaw = 384u;
	fOutActive = 1u;
	fInActive = 1u;
	fClient = NULL;
	fStatusMD = fOutMD = fInMD = NULL;
	fStatus = NULL;
	fOutBuf = fInBuf = NULL;

	switch (role) {
	case kRoleSpeaker:
		fUID = "Speaker";
		fSampleRate = 48000u;
		fRingFrames = 16384u;
		fOutStreamID = 1u; fOutChannels = 2u;
		fInStreamID  = 2u; fInChannels  = 2u;
		break;
	case kRoleHawking:
		fUID = "Hawking";
		fSampleRate = 48000u;
		fRingFrames = 16384u;
		fOutStreamID = 0u; fOutChannels = 0u;
		fInStreamID  = 1u; fInChannels  = 1u;
		break;
	case kRoleActuator:
		fUID = "Actuator";
		fSampleRate = 48000u;
		fRingFrames = 16384u;
		fOutStreamID = 1u; fOutChannels = 1u;
		fInStreamID  = 0u; fInChannels  = 0u;
		break;
	case kRoleCodec:
		fUID = "Codec";
		fSampleRate = 48000u;
		fRingFrames = 16384u;
		fInStreamID  = 1u; fInChannels  = 1u;
		fOutStreamID = 2u; fOutChannels = 2u;
		break;
	case kRoleBasebandVoice:
		fUID = "Baseband Voice";
		fManufacturer = "Apple Inc.";
		fSampleRate = 16000u;
		fRingFrames = 8192u; /* 8192 * 2 = 16384 B = 1 page */
		fInStreamID  = 1u; fInChannels  = 1u;
		fOutStreamID = 2u; fOutChannels = 1u;
		break;
	default:
		return false;
	}
	fPendingRate = fSampleRate;

	/* Shared EngineStatus page */
	fStatusMD = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	    kIODirectionInOut | kIOMemoryKernelUserShared, page_size, page_size);
	if (!fStatusMD) {
		return false;
	}
	fStatus = (IOAudio2EngineStatus *)fStatusMD->getBytesNoCopy();
	bzero(fStatus, page_size);
	fStatus->timeStampSeed = 1;

	/* Shared Output stream ring buffer */
	if (fOutStreamID != 0) {
		vm_size_t sz = (vm_size_t)fRingFrames * fOutChannels * sizeof(int16_t);
		sz = (sz + page_size - 1) & ~(page_size - 1);
		fOutMD = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared, sz, page_size);
		if (!fOutMD) {
			return false;
		}
		fOutBuf = (int16_t *)fOutMD->getBytesNoCopy();
		bzero(fOutBuf, sz);
	}

	/* Shared Input stream ring buffer */
	if (fInStreamID != 0) {
		vm_size_t sz = (vm_size_t)fRingFrames * fInChannels * sizeof(int16_t);
		sz = (sz + page_size - 1) & ~(page_size - 1);
		fInMD = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
		    kIODirectionInOut | kIOMemoryKernelUserShared, sz, page_size);
		if (!fInMD) {
			return false;
		}
		fInBuf = (int16_t *)fInMD->getBytesNoCopy();
		bzero(fInBuf, sz);
	}

	fClockCall = thread_call_allocate_with_options(&IOAudio2Device::clockTimerCb, (thread_call_param_t)this,
	    THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
	if (!fClockCall) {
		return false;
	}

	return true;
}

bool
IOAudio2Device::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	OSNumber *hog = OSNumber::withNumber((unsigned long long)(uint32_t)(-1), 32);
	if (hog) {
		setProperty("exclusive access owner", hog);
		hog->release();
	}
	rebuildProperties();
	registerService();
	return true;
}

IOReturn
IOAudio2Device::setProperties(OSObject *properties)
{
	OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
	if (!dict) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fLock);
	OSCollectionIterator *it = OSCollectionIterator::withCollection(dict);
	if (it) {
		OSSymbol *key;
		while ((key = OSDynamicCast(OSSymbol, it->getNextObject())) != NULL) {
			OSObject *val = dict->getObject(key);
			if (val) {
				setProperty(key, val);
				SA2_DBG("%s: setProperties(%s)\n", fUID, key->getCStringNoCopy());
			}
		}
		it->release();
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

void
IOAudio2Device::stop(IOService *provider)
{
	IOLockLock(fLock);
	if (fRunning > 0) {
		fRunning = 1;
		IOLockUnlock(fLock);
		stopIO();
	} else {
		IOLockUnlock(fLock);
	}
	if (fClockCall) {
		thread_call_cancel_wait(fClockCall);
	}
	IOService::stop(provider);
}

void
IOAudio2Device::free(void)
{
	if (fClockCall) {
		thread_call_cancel_wait(fClockCall);
		thread_call_free(fClockCall);
		fClockCall = NULL;
	}
	OSSafeReleaseNULL(fStatusMD);
	OSSafeReleaseNULL(fOutMD);
	OSSafeReleaseNULL(fInMD);
	if (fLock) {
		IOLockFree(fLock);
		fLock = NULL;
	}
	IOService::free();
}

void
IOAudio2Device::updateClockLocked(uint64_t now)
{
	if (fRunning == 0 || fStatus == NULL) {
		return;
	}
	uint32_t rate = fSampleRate ? fSampleRate : 48000u;
	uint64_t nextPeriod = fPeriods + 1ULL;
	uint64_t nextHost = fAnchor + sa2_frames_to_ticks(nextPeriod * (uint64_t)fRingFrames, rate);
	bool advanced = false;
	while (now >= nextHost) {
		fPeriods = nextPeriod;
		nextPeriod = fPeriods + 1ULL;
		nextHost = fAnchor + sa2_frames_to_ticks(nextPeriod * (uint64_t)fRingFrames, rate);
		advanced = true;
	}
	if (advanced) {
		uint64_t st = fPeriods * (uint64_t)fRingFrames;
		uint64_t ht = fAnchor + sa2_frames_to_ticks(fPeriods * (uint64_t)fRingFrames, rate);
		/* Write sampleTime and hostTime with barrier for lock-free CoreAudio reader */
		fStatus->sampleTime = st;
		fStatus->hostTime   = ht;
		__asm__ volatile ("dmb ishst" ::: "memory");
	}
	if (fClockCall) {
		/* Wake slightly after the next timestamp boundary */
		thread_call_enter_delayed(fClockCall, nextHost + sa2_ms_to_ticks(1));
	}
}

void
IOAudio2Device::clockTimerCb(thread_call_param_t p0, __unused thread_call_param_t p1)
{
	IOAudio2Device *self = (IOAudio2Device *)p0;
	if (!self || !self->fLock) {
		return;
	}
	IOLockLock(self->fLock);
	if (self->fRunning > 0) {
		self->updateClockLocked(mach_absolute_time());
	}
	IOLockUnlock(self->fLock);
}

IOReturn
IOAudio2Device::startIO(void)
{
	IOLockLock(fLock);
	if (fRunning++ == 0) {
		uint64_t now = mach_absolute_time();
		fAnchor = now;
		fPeriods = 0;
		if (fStatus) {
			fStatus->sampleTime = 0;
			fStatus->hostTime = now;
			fStatus->timeStampSeed = 1;
			fStatus->clientInputPosition = 0;
			fStatus->clientOutputPosition = 0;
			fStatus->engineRunning = 1;
			__asm__ volatile ("dmb ishst" ::: "memory");
		}
		if (fInBuf) {
			bzero(fInBuf, (size_t)fRingFrames * fInChannels * sizeof(int16_t));
		}
		setProperty("is running", kOSBooleanTrue);

		if (fRole == kRoleActuator) {
			bzero(&fHaptic, sizeof(fHaptic));
		} else if (fRole == kRoleCodec) {
			fMicFrames = fMicHeard = 0;
			fMicPeak = 0;
			fRxFrames = fRxPlayed = fRxDropped = 0;
			sweet_mic_kernel_start();
		} else if (fRole == kRoleSpeaker) {
			fSpkYielded = 0;
		} else if (fRole == kRoleBasebandVoice) {
			bzero(&fBB, sizeof(fBB));
			if (sweet_voicedev_kernel_open() == 0) {
				fBB.open = true;
				(void)sweet_voicedev_kernel_set_rate(fSampleRate);
			}
		}

		uint32_t rate = fSampleRate ? fSampleRate : 48000u;
		uint64_t nextHost = fAnchor + sa2_frames_to_ticks((uint64_t)fRingFrames, rate);
		if (fClockCall) {
			thread_call_enter_delayed(fClockCall, nextHost + sa2_ms_to_ticks(1));
		}
		SA2_LOG("%s: StartIO (%u Hz, ring %u)\n", fUID, fSampleRate, fRingFrames);
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOAudio2Device::stopIO(void)
{
	IOLockLock(fLock);
	if (fRunning > 0 && --fRunning == 0) {
		if (fStatus) {
			fStatus->engineRunning = 0;
			__asm__ volatile ("dmb ishst" ::: "memory");
		}
		if (fClockCall) {
			thread_call_cancel(fClockCall);
		}
		setProperty("is running", kOSBooleanFalse);

		if (fRole == kRoleActuator) {
			if (fHaptic.bursts > 0 || fHaptic.peak > 0) {
				SA2_LOG("Actuator stop: %llu.%02llu s, mode %d: %u bursts (%u hap, %u snd), felt %llu ms, muted %llu ms, peak %d\n",
				    fHaptic.frames / 48000ULL, (fHaptic.frames % 48000ULL) * 100ULL / 48000ULL,
				    sweet_haptic_mode, fHaptic.bursts, fHaptic.haptic_bursts, fHaptic.sound_bursts,
				    fHaptic.felt * 1000ULL / 48000ULL, fHaptic.muted * 1000ULL / 48000ULL, fHaptic.peak);
			}
		} else if (fRole == kRoleCodec) {
			sweet_mic_kernel_stop();
			SA2_LOG("Codec stop: mic %llu/%llu frames (peak %d), rx %llu frames (%llu played, %llu muted)\n",
			    fMicHeard, fMicFrames, fMicPeak, fRxFrames, fRxPlayed, fRxDropped);
		} else if (fRole == kRoleBasebandVoice) {
			if (fBB.open) {
				sweet_voicedev_kernel_close();
				fBB.open = false;
			}
			SA2_LOG("Baseband Voice stop (%u Hz): dl %llu (under %llu, peak %d), ul %llu (peak %d)\n",
			    fSampleRate, fBB.dl_frames, fBB.dl_under, fBB.dl_peak, fBB.ul_frames, fBB.ul_peak);
		} else {
			SA2_LOG("%s: StopIO\n", fUID);
		}
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOReturn
IOAudio2Device::setControlValue(uint32_t ctrlID, uint32_t val, uint32_t *actualOut)
{
	IOLockLock(fLock);
	IOReturn ret = kIOReturnSuccess;
	uint32_t actual = val;
	SA2_DBG("%s: SetControlValue(id=%u, val=0x%x)\n", fUID, ctrlID, val);

	if (fRole == kRoleSpeaker && ctrlID == 1u) {
		if (actual > 384u) {
			actual = 384u;
		}
		fSpeakerVolRaw = actual;
		sweet_audio_set_volume(384u - actual, actual == 0u);
		rebuildProperties();
	} else if (fRole == kRoleCodec && ctrlID == 1u) {
		if (val != kSA2MicBottom) {
			ret = kIOReturnBadArgument;
		} else {
			actual = kSA2MicBottom;
		}
	} else if (fRole == kRoleCodec && ctrlID == 2u) {
		uint32_t muted = val != 0u ? 1u : 0u;
		actual = muted;
		uint32_t prev = __atomic_exchange_n(&gReceiverMuted, muted, __ATOMIC_ACQ_REL);
		if (prev != muted) {
			int route = muted ? 2 : 1; /* 1 = Receiver, 2 = Speaker */
			(void)sweet_audio_set_call_route(route);
			SA2_LOG("Codec: receiver mute -> %u (call route %s)\n", muted, route == 1 ? "Receiver" : "Speaker");
		}
		rebuildProperties();
	} else if (fRole == kRoleBasebandVoice && ctrlID == 1u) {
		if (val != kSA2ClockBaseband) {
			ret = kIOReturnBadArgument;
		} else {
			actual = kSA2ClockBaseband;
		}
	} else {
		ret = kIOReturnBadArgument;
	}

	if (actualOut) {
		*actualOut = actual;
	}
	IOLockUnlock(fLock);
	return ret;
}

IOReturn
IOAudio2Device::setStreamActive(uint32_t streamID, bool active)
{
	if (streamID == fOutStreamID && fOutStreamID != 0) {
		__atomic_store_n(&fOutActive, active ? 1u : 0u, __ATOMIC_RELEASE);
		SA2_DBG("%s: output stream %u active=%d\n", fUID, streamID, active);
		return kIOReturnSuccess;
	}
	if (streamID == fInStreamID && fInStreamID != 0) {
		__atomic_store_n(&fInActive, active ? 1u : 0u, __ATOMIC_RELEASE);
		SA2_DBG("%s: input stream %u active=%d\n", fUID, streamID, active);
		return kIOReturnSuccess;
	}
	return kIOReturnBadArgument;
}

IOReturn
IOAudio2Device::requestSampleRate(uint32_t newRate)
{
	IOLockLock(fLock);
	if (fRole != kRoleBasebandVoice) {
		IOReturn r = (newRate == 48000u) ? kIOReturnSuccess : kIOReturnUnsupported;
		IOLockUnlock(fLock);
		return r;
	}
	if (newRate != 8000u && newRate != 16000u) {
		IOLockUnlock(fLock);
		return kIOReturnUnsupported;
	}
	if (newRate == fSampleRate) {
		IOLockUnlock(fLock);
		return kIOReturnSuccess;
	}
	fPendingRate = newRate;
	IOAudio2DeviceUserClient *uc = fClient;
	if (uc) {
		uc->retain();
	}
	IOLockUnlock(fLock);

	/* Notify CoreAudio to perform config change (stops IO, calls sel 3, reloads properties) */
	bool sent = uc ? uc->sendConfigChangeNotif(newRate) : false;
	if (uc) {
		uc->release();
	}
	if (!sent) {
		/* No notification port registered yet: apply immediately */
		IOAudio2Notification n;
		bzero(&n, sizeof(n));
		n.type = kSA2NotifConfigChange;
		n.data[0] = newRate;
		(void)performConfigChange(&n);
	}
	return kIOReturnSuccess;
}

IOReturn
IOAudio2Device::performConfigChange(const IOAudio2Notification *notif)
{
	IOLockLock(fLock);
	if (fRole == kRoleBasebandVoice) {
		uint32_t newRate = (notif && (notif->data[0] == 8000u || notif->data[0] == 16000u))
		    ? (uint32_t)notif->data[0] : fPendingRate;
		if (newRate == 8000u || newRate == 16000u) {
			SA2_LOG("Baseband Voice: config change rate %u -> %u Hz\n", fSampleRate, newRate);
			fSampleRate = newRate;
			fAnchor = mach_absolute_time();
			fPeriods = 0;
			fBB.head = fBB.tail = 0;
			fBB.primed = false;
			rebuildProperties();
			(void)sweet_voicedev_kernel_set_rate(newRate);
		}
	}
	IOLockUnlock(fLock);
	return kIOReturnSuccess;
}

IOMemoryDescriptor *
IOAudio2Device::memoryForType(uint32_t type)
{
	if (type == kIOA2MemEngineStatus) {
		return fStatusMD;
	}
	if (fOutStreamID != 0 && type == kIOA2MemStreamBase + fOutStreamID) {
		return fOutMD;
	}
	if (fInStreamID != 0 && type == kIOA2MemStreamBase + fInStreamID) {
		return fInMD;
	}
	return NULL;
}

/* Real-time IO trap handler: must NEVER sleep or allocate. */
IOReturn
IOAudio2Device::doIO(bool isInput, uint32_t numFrames, uint64_t sampleTime, uint64_t hostTime)
{
	if (numFrames == 0 || numFrames > fRingFrames) {
		return kIOReturnSuccess;
	}
	uint64_t now = hostTime ? hostTime : mach_absolute_time();
	uint32_t ring = fRingFrames;
	uint32_t startFrame = (uint32_t)(sampleTime % (uint64_t)ring);
	uint32_t first = ring - startFrame;
	if (first > numFrames) {
		first = numFrames;
	}
	uint32_t second = numFrames - first;

	/* Keep EngineStatus clock fresh in case timer callback was delayed */
	if (fStatus && fRunning) {
		uint32_t rate = fSampleRate ? fSampleRate : 48000u;
		uint64_t curNow = mach_absolute_time();
		uint64_t nextP = fPeriods + 1ULL;
		uint64_t nextH = fAnchor + sa2_frames_to_ticks(nextP * (uint64_t)ring, rate);
		if (curNow >= nextH && IOLockTryLock(fLock)) {
			updateClockLocked(curNow);
			IOLockUnlock(fLock);
		}
	}

	if (!isInput) {
		/* OUTPUT: CoreAudio finished writing numFrames into fOutBuf at startFrame */
		if (!fOutBuf || !__atomic_load_n(&fOutActive, __ATOMIC_ACQUIRE)) {
			return kIOReturnSuccess;
		}
		if (fRole == kRoleSpeaker) {
			/* Yield to Codec Receiver if Receiver is actively playing unmuted */
			uint64_t rxLast = __atomic_load_n(&gRxLastHost, __ATOMIC_ACQUIRE);
			bool rxActive = !__atomic_load_n(&gReceiverMuted, __ATOMIC_ACQUIRE) &&
			    rxLast != 0 && now < rxLast + sa2_ms_to_ticks(100);
			if (rxActive) {
				fSpkYielded += numFrames;
				return kIOReturnSuccess;
			}
			const int16_t *p1 = fOutBuf + (size_t)startFrame * 2u;
			sa2_speaker_note(p1, first, now);
			(void)sweet_audio_write_speaker(p1, first);
			if (second > 0) {
				const int16_t *p2 = fOutBuf;
				uint64_t t2 = now + sa2_frames_to_ticks(first, 48000u);
				sa2_speaker_note(p2, second, t2);
				(void)sweet_audio_write_speaker(p2, second);
			}
		} else if (fRole == kRoleActuator) {
			/* Process mono waveform through haptic decoupling */
			int16_t tmp[1024];
			uint32_t done = 0;
			while (done < numFrames) {
				uint32_t chunk = numFrames - done;
				if (chunk > 1024u) {
					chunk = 1024u;
				}
				uint32_t pos = (startFrame + done) % ring;
				uint32_t c1 = ring - pos;
				if (c1 > chunk) {
					c1 = chunk;
				}
				memcpy(tmp, fOutBuf + pos, (size_t)c1 * sizeof(int16_t));
				if (chunk > c1) {
					memcpy(tmp + c1, fOutBuf, (size_t)(chunk - c1) * sizeof(int16_t));
				}
				int peak = 0;
				for (uint32_t i = 0; i < chunk; i++) {
					int v = tmp[i] < 0 ? -(int)tmp[i] : (int)tmp[i];
					if (v > peak) {
						peak = v;
					}
				}
				uint64_t when = now + sa2_frames_to_ticks(done, 48000u);
				fHaptic.frames += chunk;
				if (peak > fHaptic.peak) {
					fHaptic.peak = peak;
				}
				if (!sa2_actuator_felt(&fHaptic, peak, when, chunk)) {
					bzero(tmp, (size_t)chunk * sizeof(int16_t));
					fHaptic.muted += chunk;
				} else if (peak >= SA2_HAP_ACTIVE) {
					fHaptic.felt += chunk;
				}
				sweet_audio_write_haptic(tmp, chunk);
				done += chunk;
			}
		} else if (fRole == kRoleCodec) {
			/* Codec Receiver stereo output: play to speaker sink while unmuted */
			fRxFrames += numFrames;
			if (!__atomic_load_n(&gReceiverMuted, __ATOMIC_ACQUIRE)) {
				const int16_t *p1 = fOutBuf + (size_t)startFrame * 2u;
				(void)sweet_audio_write_speaker(p1, first);
				if (second > 0) {
					(void)sweet_audio_write_speaker(fOutBuf, second);
				}
				__atomic_store_n(&gRxLastHost, now, __ATOMIC_RELEASE);
				fRxPlayed += numFrames;
			} else {
				fRxDropped += numFrames;
			}
		} else if (fRole == kRoleBasebandVoice) {
			/* Baseband Voice uplink -> sweet_voicedev */
			struct sweet_voice_kstate st;
			sweet_voicedev_kernel_state(&st);
			uint32_t drate = fSampleRate ? fSampleRate : 16000u;
			uint32_t krate = st.rate ? st.rate : drate;
			uint32_t kfs = krate / 100u;
			uint32_t skip = 0;
			if (st.call_up && st.ul_queued > 8u * kfs) {
				skip = st.ul_queued - 3u * kfs;
			}
			int16_t inbuf[512], kbuf[1024];
			uint32_t done = 0;
			while (done < numFrames) {
				uint32_t chunk = numFrames - done;
				if (chunk > 512u) {
					chunk = 512u;
				}
				uint32_t pos = (startFrame + done) % ring;
				uint32_t c1 = ring - pos;
				if (c1 > chunk) {
					c1 = chunk;
				}
				memcpy(inbuf, fOutBuf + pos, (size_t)c1 * sizeof(int16_t));
				if (chunk > c1) {
					memcpy(inbuf + c1, fOutBuf, (size_t)(chunk - c1) * sizeof(int16_t));
				}
				for (uint32_t i = 0; i < chunk; i++) {
					int v = inbuf[i] < 0 ? -(int)inbuf[i] : (int)inbuf[i];
					if (v > fBB.ul_peak) {
						fBB.ul_peak = v;
					}
				}
				done += chunk;
				if (!st.call_up || !fBB.open) {
					continue;
				}
				uint32_t m = 0;
				if (krate == drate || (krate != 2u * drate && drate != 2u * krate)) {
					memcpy(kbuf, inbuf, (size_t)chunk * sizeof(int16_t));
					m = chunk;
				} else if (krate == 2u * drate) {
					for (uint32_t i = 0; i < chunk; i++) {
						kbuf[m++] = inbuf[i];
						kbuf[m++] = inbuf[i];
					}
				} else {
					for (uint32_t i = 0; i + 1u < chunk; i += 2u) {
						kbuf[m++] = (int16_t)(((int32_t)inbuf[i] + inbuf[i + 1u]) / 2);
					}
				}
				if (skip >= m) {
					skip -= m;
					fBB.ul_trim += m;
					continue;
				}
				(void)sweet_voicedev_kernel_ul_write(kbuf + skip, m - skip);
				fBB.ul_trim += skip;
				skip = 0;
			}
			fBB.ul_frames += numFrames;
		}
	} else {
		/* INPUT: CoreAudio is about to read numFrames from fInBuf at startFrame */
		if (!fInBuf || !__atomic_load_n(&fInActive, __ATOMIC_ACQUIRE)) {
			return kIOReturnSuccess;
		}
		if (fRole == kRoleCodec) {
			int16_t *p1 = fInBuf + startFrame;
			uint32_t got1 = sweet_mic_kernel_read(p1, first);
			if (got1 < first) {
				bzero(p1 + got1, (size_t)(first - got1) * sizeof(int16_t));
			}
			for (uint32_t i = 0; i < got1; i++) {
				int v = p1[i] < 0 ? -(int)p1[i] : (int)p1[i];
				if (v > fMicPeak) {
					fMicPeak = v;
				}
			}
			uint32_t got2 = 0;
			if (second > 0) {
				int16_t *p2 = fInBuf;
				got2 = sweet_mic_kernel_read(p2, second);
				if (got2 < second) {
					bzero(p2 + got2, (size_t)(second - got2) * sizeof(int16_t));
				}
				for (uint32_t i = 0; i < got2; i++) {
					int v = p2[i] < 0 ? -(int)p2[i] : (int)p2[i];
					if (v > fMicPeak) {
						fMicPeak = v;
					}
				}
			}
			fMicFrames += numFrames;
			fMicHeard += got1 + got2;
		} else if (fRole == kRoleBasebandVoice) {
			struct sweet_voice_kstate st;
			sweet_voicedev_kernel_state(&st);
			uint32_t drate = fSampleRate ? fSampleRate : 16000u;
			uint32_t dfs = drate / 100u;

			if (st.call_up && st.call_count != fBB.call_seen) {
				fBB.call_seen = st.call_count;
				fBB.head = fBB.tail = 0;
				fBB.primed = false;
			}
			if (fBB.open && st.call_up) {
				int16_t kbuf[640];
				for (int iter = 0; iter < 4; iter++) {
					uint32_t got = sweet_voicedev_kernel_dl_read(kbuf, 640u);
					if (got == 0) {
						break;
					}
					sa2_bb_fifo_put(&fBB, kbuf, got, st.rate ? st.rate : drate, drate);
					if (got < 640u) {
						break;
					}
				}
			}
			uint32_t avail = fBB.head - fBB.tail;
			if (!fBB.primed && avail >= numFrames + dfs) {
				fBB.primed = true;
			}
			uint32_t give = 0;
			if (fBB.primed) {
				give = avail < numFrames ? avail : numFrames;
				for (uint32_t i = 0; i < give; i++) {
					uint32_t pos = (startFrame + i) % ring;
					fInBuf[pos] = fBB.fifo[fBB.tail++ & (SA2_BB_FIFO - 1u)];
				}
				if (give < numFrames) {
					fBB.dl_under += numFrames - give;
					fBB.primed = false;
				}
				avail = fBB.head - fBB.tail;
				if (avail > numFrames + 5u * dfs) {
					uint32_t drop = avail - (numFrames + 3u * dfs);
					fBB.tail += drop;
					fBB.dl_trim += drop;
				}
			}
			for (uint32_t i = give; i < numFrames; i++) {
				fInBuf[(startFrame + i) % ring] = 0;
			}
			fBB.dl_frames += numFrames;
		}
	}
	return kIOReturnSuccess;
}

/* ---- IOAudio2DeviceUserClient implementation ---- */
bool
IOAudio2DeviceUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	fDev = NULL;
	fNotifPort = MACH_PORT_NULL;
	fClientIOStarts = 0;
	fNotifLock = IOLockAlloc();
	if (!fNotifLock) {
		return false;
	}
	return true;
}

bool
IOAudio2DeviceUserClient::start(IOService *provider)
{
	if (!IOUserClient::start(provider)) {
		return false;
	}
	fDev = OSDynamicCast(IOAudio2Device, provider);
	if (!fDev) {
		return false;
	}
	IOLockLock(fDev->fLock);
	fDev->fClient = this;
	IOLockUnlock(fDev->fLock);
	SA2_DBG("%s: user client opened\n", fDev->fUID);
	return true;
}

void
IOAudio2DeviceUserClient::stop(IOService *provider)
{
	if (fDev) {
		IOLockLock(fDev->fLock);
		if (fDev->fClient == this) {
			fDev->fClient = NULL;
		}
		IOLockUnlock(fDev->fLock);
	}
	IOUserClient::stop(provider);
}

void
IOAudio2DeviceUserClient::free(void)
{
	if (fNotifPort != MACH_PORT_NULL) {
		releaseNotificationPort(fNotifPort);
		fNotifPort = MACH_PORT_NULL;
	}
	if (fNotifLock) {
		IOLockFree(fNotifLock);
		fNotifLock = NULL;
	}
	IOUserClient::free();
}

IOReturn
IOAudio2DeviceUserClient::clientClose(void)
{
	if (fDev) {
		while (fClientIOStarts > 0) {
			fClientIOStarts--;
			(void)fDev->stopIO();
		}
		IOLockLock(fDev->fLock);
		if (fDev->fClient == this) {
			fDev->fClient = NULL;
		}
		IOLockUnlock(fDev->fLock);
	}
	if (fNotifLock) {
		IOLockLock(fNotifLock);
		if (fNotifPort != MACH_PORT_NULL) {
			releaseNotificationPort(fNotifPort);
			fNotifPort = MACH_PORT_NULL;
		}
		IOLockUnlock(fNotifLock);
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOAudio2DeviceUserClient::registerNotificationPort(mach_port_t port, UInt32 type, __unused UInt32 refCon)
{
	if (type != 0) {
		return kIOReturnBadArgument;
	}
	IOLockLock(fNotifLock);
	if (fNotifPort != MACH_PORT_NULL) {
		releaseNotificationPort(fNotifPort);
	}
	fNotifPort = port;
	IOLockUnlock(fNotifLock);
	return kIOReturnSuccess;
}

bool
IOAudio2DeviceUserClient::sendConfigChangeNotif(uint64_t data0)
{
	IOLockLock(fNotifLock);
	mach_port_t port = fNotifPort;
	if (port == MACH_PORT_NULL) {
		IOLockUnlock(fNotifLock);
		return false;
	}
	IOAudio2NotificationMsg msg;
	bzero(&msg, sizeof(msg));
	msg.hdr.msgh_bits        = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
	msg.hdr.msgh_size        = sizeof(msg);
	msg.hdr.msgh_remote_port = port;
	msg.count                = 1u;
	msg.notif.objectID       = 0u;
	msg.notif.type           = kSA2NotifConfigChange;
	msg.notif.data[0]        = data0;
	kern_return_t kr = mach_msg_send_from_kernel_with_options(&msg.hdr, sizeof(msg),
	    MACH_SEND_TIMEOUT, MACH_MSG_TIMEOUT_NONE);
	IOLockUnlock(fNotifLock);
	return kr == MACH_MSG_SUCCESS;
}

IOReturn
IOAudio2DeviceUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	if (!fDev || !memory) {
		return kIOReturnNotOpen;
	}
	IOMemoryDescriptor *md = fDev->memoryForType(type);
	if (!md) {
		SA2_LOG("%s: clientMemoryForType(0x%x): not found\n", fDev->fUID, (unsigned)type);
		return kIOReturnBadArgument;
	}
	md->retain();
	if (options) {
		*options = (*options & ~kIOMapCacheMask) | kIOMapDefaultCache;
	}
	*memory = md;
	return kIOReturnSuccess;
}

IOReturn
IOAudio2DeviceUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target, __unused void *reference)
{
	if (!fDev) {
		return kIOReturnNotOpen;
	}
	switch (selector) {
	case kIOA2SelStartIO:
		fClientIOStarts++;
		return fDev->startIO();

	case kIOA2SelStopIO:
		if (fClientIOStarts > 0) {
			fClientIOStarts--;
		}
		return fDev->stopIO();

	case kIOA2SelStartIOWithFlags:
		fClientIOStarts++;
		if (args->scalarOutput && args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = 0;
			args->scalarOutputCount = 1;
		}
		return fDev->startIO();

	case kIOA2SelStopIOWithFlags:
		if (fClientIOStarts > 0) {
			fClientIOStarts--;
		}
		if (args->scalarOutput && args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = 0;
			args->scalarOutputCount = 1;
		}
		return fDev->stopIO();

	case kIOA2SelSetControlValue: {
		if (!args->scalarInput || args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		uint32_t cid = (uint32_t)args->scalarInput[0];
		uint32_t val = (uint32_t)args->scalarInput[1];
		uint32_t actual = val;
		IOReturn r = fDev->setControlValue(cid, val, &actual);
		if (r == kIOReturnSuccess && args->scalarOutput && args->scalarOutputCount >= 1) {
			args->scalarOutput[0] = actual;
			args->scalarOutputCount = 1;
		}
		return r;
	}

	case kIOA2SelPerformConfigChange: {
		const IOAudio2Notification *n = (args->structureInput &&
		    args->structureInputSize >= sizeof(IOAudio2Notification))
		    ? (const IOAudio2Notification *)args->structureInput : NULL;
		return fDev->performConfigChange(n);
	}

	case kIOA2SelSetNominalSampleRate: {
		if (!args->structureInput || args->structureInputSize < sizeof(int64_t)) {
			return kIOReturnBadArgument;
		}
		int64_t rateFixed = *(const int64_t *)args->structureInput;
		uint32_t rate = (uint32_t)(rateFixed >> 32);
		return fDev->requestSampleRate(rate);
	}

	case kIOA2SelSetStreamCurrentFormat: {
		if (!args->scalarInput || args->scalarInputCount < 1 ||
		    !args->structureInput || args->structureInputSize < sizeof(IOAudio2StreamDescription)) {
			return kIOReturnBadArgument;
		}
		const IOAudio2StreamDescription *d = (const IOAudio2StreamDescription *)args->structureInput;
		uint32_t rate = (uint32_t)(d->sampleRateFixed32_32 >> 32);
		if (d->formatID != kSA2FormatLPCM || d->bitsPerChannel != 16u ||
		    !(d->formatFlags & 0x4u)) {
			return kIOReturnUnsupported;
		}
		return fDev->requestSampleRate(rate);
	}

	case kIOA2SelSetStreamActive: {
		if (!args->scalarInput || args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		return fDev->setStreamActive((uint32_t)args->scalarInput[0], args->scalarInput[1] != 0);
	}

	case kIOA2SelMoveDataExchange:
	case kIOA2SelSetMultiControlValue:
	case kIOA2SelMoveBlockControlData:
		return kIOReturnUnsupported;

	default:
		SA2_LOG("%s: unknown externalMethod sel %u\n", fDev->fUID, selector);
		return kIOReturnUnsupported;
	}
}

IOReturn
IOAudio2DeviceUserClient::trapDoIO(uintptr_t p1, uintptr_t p2, uintptr_t p3, uintptr_t p4, uintptr_t p5, uintptr_t p6)
{
	if (!fDev) {
		return kIOReturnNotOpen;
	}
	bool isInput = (p1 != 0);
	uint32_t numFrames = (uint32_t)p2;
	uint64_t sampleTime = ((uint64_t)(uint32_t)p3 << 32) | (uint64_t)(uint32_t)p4;
	uint64_t hostTime   = ((uint64_t)(uint32_t)p5 << 32) | (uint64_t)(uint32_t)p6;
	return fDev->doIO(isInput, numFrames, sampleTime, hostTime);
}

static IOExternalTrap gIOAudio2Traps[] = {
	[0] = { NULL, (IOTrap)&IOAudio2DeviceUserClient::trapDoIO },
};

IOExternalTrap *
IOAudio2DeviceUserClient::getTargetAndTrapForIndex(IOService **targetP, UInt32 index)
{
	if (index >= sizeof(gIOAudio2Traps) / sizeof(gIOAudio2Traps[0])) {
		return NULL;
	}
	*targetP = this;
	return &gIOAudio2Traps[index];
}

/* ---- Global lifecycle & kern.sweet_ioaudio2 switch ---- */
static IOLock         *gSA2Lock;
static IOAudio2Device *gSA2Devs[kRoleCount];
static bool            gSA2Enabled;
static bool            gSA2Inited;

extern "C" int
SweetIOAudio2IsEnabled(void)
{
	return gSA2Enabled ? 1 : 0;
}

extern "C" int
SweetIOAudio2SetEnabled(bool on, const char *why)
{
	if (!gSA2Inited || !gSA2Lock) {
		return ENXIO;
	}
	IOLockLock(gSA2Lock);
	if (on == gSA2Enabled) {
		IOLockUnlock(gSA2Lock);
		return EALREADY;
	}
	if (!on) {
		IOAudio2Device *old[kRoleCount];
		for (int i = 0; i < kRoleCount; i++) {
			old[i] = gSA2Devs[i];
			gSA2Devs[i] = NULL;
		}
		gSA2Enabled = false;
		IOLockUnlock(gSA2Lock);
		for (int i = 0; i < kRoleCount; i++) {
			if (old[i]) {
				old[i]->terminate();
				old[i]->release();
			}
		}
		SA2_LOG("unpublished 5 IOAudio2Device services (%s)\n", why ? why : "?");
		return 0;
	}

	IOService *parent = IOService::getPlatform();
	if (!parent) {
		parent = IOService::getResourceService();
	}
	if (!parent) {
		IOLockUnlock(gSA2Lock);
		return ENXIO;
	}

	for (int i = 0; i < kRoleCount; i++) {
		IOAudio2Device *dev = OSTypeAlloc(IOAudio2Device);
		if (!dev || !dev->initRole((SA2Role)i)) {
			OSSafeReleaseNULL(dev);
			goto fail;
		}
		if (!dev->attach(parent)) {
			dev->release();
			goto fail;
		}
		dev->setName(dev->fUID);
		if (!dev->start(parent)) {
			dev->detach(parent);
			dev->release();
			goto fail;
		}
		gSA2Devs[i] = dev;
	}
	gSA2Enabled = true;
	IOLockUnlock(gSA2Lock);
	SA2_LOG("published 5 IOAudio2Device services: Speaker, Hawking, Actuator, Codec, Baseband Voice (%s)\n",
	    why ? why : "?");
	return 0;

fail:
	for (int i = 0; i < kRoleCount; i++) {
		if (gSA2Devs[i]) {
			gSA2Devs[i]->terminate();
			gSA2Devs[i]->release();
			gSA2Devs[i] = NULL;
		}
	}
	IOLockUnlock(gSA2Lock);
	SA2_LOG("failed to publish IOAudio2Device services (%s)\n", why ? why : "?");
	return ENOMEM;
}

extern "C" int SweetBBVPublish(bool on, const char *why);
extern "C" int SweetBBVPublished(void);

extern "C" void
SweetIOAudio2Init(void)
{
	if (gSA2Inited) {
		return;
	}
	nanoseconds_to_absolutetime(1000000000ULL, &gTicksPerSec);
	if (gTicksPerSec == 0) {
		gTicksPerSec = 19200000ULL;
	}
	gSA2Lock = IOLockAlloc();
	if (!gSA2Lock) {
		return;
	}
	gSA2Inited = true;

	uint32_t on = 1; /* KMV-09: native kernel IOAudio2Device default on (ioaudio2=0 to fall back) */
	PE_parse_boot_argn("ioaudio2", &on, sizeof(on));
	if (on) {
		if (SweetBBVPublished()) {
			(void)SweetBBVPublish(false, "superseded by IOAudio2");
		}
		(void)SweetIOAudio2SetEnabled(true, "default");
	} else {
		SA2_LOG("disabled by boot-arg ioaudio2=0 (set kern.sweet_ioaudio2=1 to publish)\n");
	}
}

#endif /* ARM64_BOARD_CONFIG_SWEET */
