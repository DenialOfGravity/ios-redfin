/*
 * Built-in iOS battery bring-up service. Default: 100%, AC, not charging.
 * sweetbattery=1: read-only PM7250B polling; SOC is our own estimate, not
 * the Linux QG algorithm.
 * See report.md for binary evidence, register provenance and integration.
 *
 * redfin (0966): every 5 s; capacity 4000 mAh (redfin's cell, DT
 * google,chg-battery-capacity); SOC seeded from the QG SDAM (0xb146 valid,
 * 0xb147 the last SOC Android's QG stored) when it is within 15 % of the
 * voltage estimate, else from the voltage estimate, then coulomb-counted from
 * the QG current (last sample 0x48c2; the burst average 0x48c6 is logged) with a slow
 * pull toward the voltage estimate while the current is small; the shown %
 * still moves at most 1 % per poll. IsCharging = measured current > +50 mA.
 * Temperature: the JEITA zone of CHGR_STATUS_7 (0x100d) instead of a fixed
 * 25 C (normal 25, soft cold 10 / hot 45, hard cold 0 / hot 50).
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <device/device_types.h> /* io_buf_ptr_t for private OSKext headers */
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
/* redfin: QG fuel gauge (0x4800) and charger (0x1000) are on PM7250B, SID 2
 * (pm7250b.dtsi qcom,qgauge@4800); sunfish had them on PM6150 SID 0. */
#define BATT_SID 2

/* redfin (0966): 4000 mAh cell, poll every 5 s */
static const unsigned kCapacityMah = 4000;
static const unsigned kPollMs = 5000;

/* bsd/dev/sweet_spmi.c & sweet_charger.c */
extern "C" int sweet_spmi_init(void);
extern "C" int sweet_spmi_read(unsigned sid, unsigned addr, uint8_t *out);
extern "C" int sweet_charger_get_adapter(unsigned *icl_ma, unsigned *vbus_mv, const char **desc);

class SweetBattery : public IOPMPowerSource {
	OSDeclareDefaultStructors(SweetBattery);
public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
private:
	IOWorkLoop *fLoop;
	IOTimerEventSource *fTimer;
	bool fTimerAdded, fRunning, fReal;
	int fLastMode;
	int fShown;		/* sunfish: smoothed % shown to iOS, -1 until the first reading */
	unsigned fEmaMv, fPolls;
	int64_t fCharge;	/* 0966: coulomb count, uAh; -1 until seeded */
	uint64_t fLastAbs;	/* time of the last counted sample */
	unsigned fTempC10;	/* 0966/PWR-04: published temperature, centi-degC */
	bool fTempReal;		/* PWR-04: true when fTempC10 came from QG SDAM thermistor */
	unsigned fNominalCapMah;	/* PWR-08: QG SDAM learned capacity (mAh) or kCapacityMah */
	unsigned fCycleCount;	/* PWR-08: QG SDAM cycle count (8-bucket average) */
	unsigned fSdamRbatMohm;	/* PWR-08: QG SDAM measured ESR (mOhm), 0 if unavailable */
	unsigned fRbatMohm;	/* PWR-08: active internal resistance used for IR comp (mOhm) */
	void putNumber(const char *key, UInt32 value);
	void putBool(const char *key, bool value);
	void publish(unsigned percent, unsigned mv, int ma, bool external,
	    bool capable, bool charging, bool full, bool measured, bool currentValid);
	void poll(void);
	void readSdamHealth(bool sdamValid);
	static void timerFired(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn stopPolling(OSObject *owner, void *, void *, void *, void *);
	static bool readWord(unsigned address, uint16_t *value);
	static unsigned estimateRbatMohm(unsigned tempC10);
	static unsigned estimatePercent(unsigned mv, unsigned tempC10);
};
OSDefineMetaClassAndStructors(SweetBattery, IOPMPowerSource);

bool
SweetBattery::init(OSDictionary *dictionary)
{
	/* IOCatalogue calls init(dictionary). This XNU's IOPMPowerSource only
	 * overrides init(void): explicitly run it to allocate its PS dictionary
	 * and symbols, then copy the matching personality into the registry. */
	if (!IOPMPowerSource::init()) {
		return false;
	}
	fLoop = NULL;
	fTimer = NULL;
	fTimerAdded = fRunning = fReal = false;
	if (dictionary) {
		OSCollectionIterator *it = OSCollectionIterator::withCollection(dictionary);
		if (!it) {
			return false;
		}
		OSObject *object;
		bool ok = true;
		while ((object = it->getNextObject())) {
			const OSSymbol *key = OSDynamicCast(OSSymbol, object);
			if (!key || !setProperty(key, dictionary->getObject(key))) {
				ok = false;
				break;
			}
		}
		it->release();
		if (!ok) {
			return false;
		}
	}
	fLastMode = -1;
	fShown = -1;
	fEmaMv = 0;
	fPolls = 0;
	fCharge = -1;
	fLastAbs = 0;
	fTempC10 = 2500;
	fTempReal = false;
	fNominalCapMah = kCapacityMah;
	fCycleCount = 0;
	fSdamRbatMohm = 0;
	fRbatMohm = 122;
	return true;
}

void
SweetBattery::putNumber(const char *key, UInt32 value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	OSNumber *number = OSNumber::withNumber(value, 32);
	if (symbol && number) {
		setPSProperty(symbol, number);
	}
	OSSafeReleaseNULL(number);
	OSSafeReleaseNULL(symbol);
}

void
SweetBattery::putBool(const char *key, bool value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	if (symbol) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
		symbol->release();
	}
}

void
SweetBattery::publish(unsigned percent, unsigned mv, int ma, bool external,
    bool capable, bool charging, bool full, bool measured, bool currentValid)
{
	/* Use consistent mAh units (redfin 4000, 0966). powerd computes C*100/M. */
	const unsigned capacity = (kCapacityMah * percent + 50u) / 100u;
	setBatteryInstalled(true);
	setCurrentCapacity(capacity);
	setMaxCapacity(kCapacityMah);
	setExternalConnected(external);
	setExternalChargeCapable(capable);
	setIsCharging(charging);
	setAtWarnLevel(false);
	/* An uncalibrated voltage curve must not assert a critical shutdown. */
	setAtCriticalLevel(false);
	setVoltage(mv);
	setAmperage(ma);
	setTimeRemaining(-1); /* Unknown; never publish zero minutes on error. */
	setCycleCount(fCycleCount);
	putBool("FullyCharged", full);
	putBool("AppleRawExternalConnected", external);
	putNumber("AppleRawCurrentCapacity", (fNominalCapMah * percent + 50u) / 100u);
	putNumber("AppleRawMaxCapacity", fNominalCapMah);
	putNumber("NominalChargeCapacity", fNominalCapMah);
	putNumber("DesignCapacity", kCapacityMah);
	putNumber("InstantAmperage", (UInt32)ma);
	/* iOS battery convention: centidegrees C (PWR-04: QG SDAM thermistor, JEITA fallback). */
	putNumber("Temperature", fTempC10);
	putBool("SweetBatteryHardwareSampleValid", measured);
	putBool("SweetBatteryCurrentValid", currentValid);
	putBool("SweetBatterySOCEstimated", false);
	putBool("SweetBatteryCalibrated", measured);
	putNumber("SweetBatteryRbatMohm", fRbatMohm);
	putBool("SweetBatteryTemperatureEstimated", !fTempReal);
	putBool("SweetBatteryFallback", !measured);
	putNumber("SweetBatteryPercent", percent);

	/* PWR-04: AdapterDetails for iOS Settings -> Battery & IOPSCopyExternalPowerAdapterDetails. */
	const OSSymbol *adKey = OSSymbol::withCString("AdapterDetails");
	if (adKey) {
		if (external && measured) {
			unsigned iclMa = 500, vbusMv = 5000;
			const char *desc = "USB";
			if (sweet_charger_get_adapter(&iclMa, &vbusMv, &desc) == 1 && iclMa > 0) {
				unsigned watts = (vbusMv * iclMa + 500000u) / 1000000u;
				if (watts == 0) {
					watts = 1;
				}
				OSDictionary *ad = OSDictionary::withCapacity(6);
				if (ad) {
					OSNumber *nWatts = OSNumber::withNumber((UInt32)watts, 32);
					OSNumber *nCur = OSNumber::withNumber((UInt32)iclMa, 32);
					OSNumber *nVolt = OSNumber::withNumber((UInt32)vbusMv, 32);
					OSNumber *nFam = OSNumber::withNumber((UInt32)0xe000400aU, 32); /* kIOPSPowerAdapterFamilyUSB */
					OSString *sDesc = OSString::withCString(desc ? desc : "USB");
					if (nWatts) { ad->setObject("Watts", nWatts); nWatts->release(); }
					if (nCur) { ad->setObject("Current", nCur); nCur->release(); }
					if (nVolt) { ad->setObject("Voltage", nVolt); nVolt->release(); }
					if (nFam) { ad->setObject("FamilyCode", nFam); nFam->release(); }
					if (sDesc) { ad->setObject("Description", sDesc); sDesc->release(); }
					ad->setObject("IsWireless", kOSBooleanFalse);
					setPSProperty(adKey, ad);
					ad->release();
				}
			}
		} else {
			OSDictionary *empty = OSDictionary::withCapacity(1);
			if (empty) {
				setPSProperty(adKey, empty);
				empty->release();
			}
		}
		adKey->release();
	}

	/* IOPMCopyBatteryInfo's per-source compatibility dictionary. */
	OSDictionary *legacy = OSDictionary::withCapacity(7);
	if (legacy) {
		const char *keys[] = {kIOBatteryCurrentChargeKey, kIOBatteryCapacityKey,
		    kIOBatteryVoltageKey, kIOBatteryAmperageKey, kIOBatteryCycleCountKey,
		    kIOBatteryFlagsKey};
		UInt32 values[] = {capacity, kCapacityMah, mv, (UInt32)ma, fCycleCount,
		    (UInt32)(kIOBatteryInstalled | (external ? kIOBatteryChargerConnect : 0) |
		    (charging ? kIOBatteryCharge : 0))};
		for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
			OSNumber *number = OSNumber::withNumber(values[i], 32);
			if (number) {
				legacy->setObject(keys[i], number);
				number->release();
			}
		}
		setLegacyIOBatteryInfo(legacy);
		legacy->release();
	}
	updateStatus(); /* Flush PS properties and send 0xe0024100 on change. */
	int mode = measured ? 1 : 0;
	if (mode != fLastMode) {
		IOLog("SWEET BATTERY: %s, %u%% %umV external=%d charging=%d\n",
		    measured ? "PM7250B / counted SOC" : "static fallback",
		    percent, mv, external, charging);
		fLastMode = mode;
	}
}

/* Keep the proven single-byte observer command. Read two matching whole
 * words to reject most torn ADC samples without writing the QG HOLD bit.
 * This is a bounded consistency check, not a hardware snapshot guarantee. */
bool
SweetBattery::readWord(unsigned address, uint16_t *value)
{
	uint16_t previous = 0;
	for (unsigned attempt = 0; attempt < 4; ++attempt) {
		uint8_t lo, hi;
		if (sweet_spmi_read(BATT_SID, address, &lo) ||
		    sweet_spmi_read(BATT_SID, address + 1, &hi)) {
			return false;
		}
		uint16_t next = (uint16_t)((unsigned)lo | ((unsigned)hi << 8));
		if (attempt && next == previous) {
			*value = next;
			return true;
		}
		previous = next;
	}
	return false;
}

unsigned
SweetBattery::estimateRbatMohm(unsigned tempC10)
{
	/* PWR-08: Pixel 5 cell+board impedance from AOSP COS/LSN-4000 pc-temp-z1-lut
	 * (10 uOhm units -> mOhm): 140 mOhm at 0 C, 130 at 10 C, 122 at 25 C, 119 at 40 C, 118 at 50 C. */
	static const unsigned kTempC10[5] = { 0, 1000, 2500, 4000, 5000 };
	static const unsigned kRbat[5] = { 140, 130, 122, 119, 118 };
	if (tempC10 <= kTempC10[0]) {
		return kRbat[0];
	}
	for (unsigned i = 1; i < 5; ++i) {
		if (tempC10 <= kTempC10[i]) {
			unsigned span = kTempC10[i] - kTempC10[i - 1];
			unsigned dt = tempC10 - kTempC10[i - 1];
			return kRbat[i - 1] - (kRbat[i - 1] - kRbat[i]) * dt / span;
		}
	}
	return kRbat[4];
}

unsigned
SweetBattery::estimatePercent(unsigned mv, unsigned tempC10)
{
	/* PWR-08: Pixel 5 4000 mAh 4.45 V OCV curve averaged from AOSP
	 * batterydata-qcom-r3-COS-4000.dtsi & batterydata-qcom-r3-LSN-4000.dtsi
	 * (qcom,pc-temp-v1-lut; COS & LSN agree within 8 mV across 0..100%). */
	static const uint8_t kSocPct[56] = {
		  0,   1,   2,   3,   4,   5,   6,   7,   8,   9,  10,  12,  14,  16,
		 18,  20,  22,  24,  26,  28,  30,  32,  34,  36,  38,  40,  42,  44,
		 46,  48,  50,  52,  54,  56,  58,  60,  62,  64,  66,  68,  70,  72,
		 74,  76,  78,  80,  82,  84,  86,  88,  90,  92,  94,  96,  98, 100,
	};
	static const int kTempC[5] = { 0, 10, 25, 40, 50 };
	static const uint16_t kOcvMv[56][5] = {
		{ 3000, 3000, 3000, 3000, 3000 }, /*   0% */
		{ 3383, 3376, 3384, 3378, 3368 }, /*   1% */
		{ 3514, 3505, 3502, 3495, 3486 }, /*   2% */
		{ 3593, 3584, 3580, 3571, 3562 }, /*   3% */
		{ 3650, 3642, 3636, 3628, 3619 }, /*   4% */
		{ 3691, 3684, 3678, 3670, 3662 }, /*   5% */
		{ 3707, 3702, 3698, 3691, 3685 }, /*   6% */
		{ 3712, 3707, 3702, 3696, 3690 }, /*   7% */
		{ 3716, 3710, 3704, 3697, 3691 }, /*   8% */
		{ 3720, 3712, 3706, 3699, 3693 }, /*   9% */
		{ 3725, 3716, 3708, 3701, 3696 }, /*  10% */
		{ 3737, 3726, 3718, 3711, 3704 }, /*  12% */
		{ 3751, 3741, 3734, 3726, 3719 }, /*  14% */
		{ 3766, 3757, 3749, 3741, 3735 }, /*  16% */
		{ 3780, 3771, 3763, 3755, 3748 }, /*  18% */
		{ 3792, 3782, 3775, 3766, 3759 }, /*  20% */
		{ 3800, 3793, 3786, 3777, 3769 }, /*  22% */
		{ 3807, 3802, 3794, 3785, 3778 }, /*  24% */
		{ 3812, 3807, 3800, 3791, 3785 }, /*  26% */
		{ 3816, 3811, 3804, 3797, 3792 }, /*  28% */
		{ 3820, 3815, 3809, 3802, 3798 }, /*  30% */
		{ 3824, 3818, 3813, 3807, 3804 }, /*  32% */
		{ 3828, 3821, 3817, 3813, 3811 }, /*  34% */
		{ 3833, 3825, 3823, 3819, 3817 }, /*  36% */
		{ 3839, 3829, 3829, 3826, 3824 }, /*  38% */
		{ 3845, 3834, 3836, 3833, 3832 }, /*  40% */
		{ 3852, 3839, 3843, 3842, 3841 }, /*  42% */
		{ 3860, 3846, 3851, 3851, 3850 }, /*  44% */
		{ 3868, 3856, 3859, 3861, 3861 }, /*  46% */
		{ 3877, 3870, 3868, 3872, 3872 }, /*  48% */
		{ 3887, 3885, 3878, 3883, 3884 }, /*  50% */
		{ 3898, 3903, 3890, 3897, 3899 }, /*  52% */
		{ 3909, 3920, 3910, 3919, 3921 }, /*  54% */
		{ 3921, 3936, 3938, 3944, 3945 }, /*  56% */
		{ 3934, 3951, 3961, 3964, 3964 }, /*  58% */
		{ 3947, 3966, 3978, 3981, 3982 }, /*  60% */
		{ 3961, 3982, 3994, 3998, 3999 }, /*  62% */
		{ 3976, 3999, 4011, 4016, 4018 }, /*  64% */
		{ 3991, 4016, 4030, 4035, 4036 }, /*  66% */
		{ 4008, 4035, 4049, 4055, 4056 }, /*  68% */
		{ 4026, 4054, 4069, 4075, 4076 }, /*  70% */
		{ 4044, 4074, 4089, 4096, 4098 }, /*  72% */
		{ 4064, 4094, 4111, 4118, 4120 }, /*  74% */
		{ 4083, 4116, 4133, 4141, 4143 }, /*  76% */
		{ 4104, 4138, 4156, 4164, 4166 }, /*  78% */
		{ 4125, 4160, 4179, 4188, 4190 }, /*  80% */
		{ 4146, 4183, 4203, 4212, 4215 }, /*  82% */
		{ 4168, 4207, 4228, 4237, 4239 }, /*  84% */
		{ 4190, 4231, 4253, 4261, 4264 }, /*  86% */
		{ 4214, 4256, 4277, 4286, 4288 }, /*  88% */
		{ 4237, 4280, 4302, 4310, 4312 }, /*  90% */
		{ 4261, 4305, 4326, 4333, 4335 }, /*  92% */
		{ 4285, 4329, 4349, 4356, 4357 }, /*  94% */
		{ 4310, 4352, 4372, 4378, 4379 }, /*  96% */
		{ 4336, 4375, 4394, 4401, 4402 }, /*  98% */
		{ 4360, 4400, 4419, 4427, 4428 }, /* 100% */
	};

	/* Locate temperature bracket in centi-degC (0..5000). */
	unsigned tLo = 0, tHi = 0, tNum = 0, tDen = 1;
	if (tempC10 <= (unsigned)(kTempC[0] * 100)) {
		tLo = tHi = 0;
	} else if (tempC10 >= (unsigned)(kTempC[4] * 100)) {
		tLo = tHi = 4;
	} else {
		for (unsigned c = 1; c < 5; ++c) {
			unsigned hiC10 = (unsigned)(kTempC[c] * 100);
			if (tempC10 <= hiC10) {
				unsigned loC10 = (unsigned)(kTempC[c - 1] * 100);
				tLo = c - 1;
				tHi = c;
				tNum = tempC10 - loC10;
				tDen = hiC10 - loC10;
				break;
			}
		}
	}
	auto ocvAt = [&](unsigned row) -> unsigned {
		int v0 = (int)kOcvMv[row][tLo];
		if (tLo == tHi) {
			return (unsigned)v0;
		}
		int v1 = (int)kOcvMv[row][tHi];
		return (unsigned)(v0 + (v1 - v0) * (int)tNum / (int)tDen);
	};
	/* Clamp floor at 1% so voltage sag never synthesizes 0% / critical shutdown. */
	unsigned vPrev = ocvAt(1);
	if (mv <= vPrev) {
		return 1;
	}
	for (unsigned i = 2; i < 56; ++i) {
		unsigned vCur = ocvAt(i);
		if (mv < vCur) {
			unsigned dv = vCur - vPrev;
			unsigned ds = (unsigned)kSocPct[i] - (unsigned)kSocPct[i - 1];
			unsigned pct = (unsigned)kSocPct[i - 1] + ((mv - vPrev) * ds + dv / 2u) / dv;
			return pct < 1 ? 1 : (pct > 100 ? 100 : pct);
		}
		vPrev = vCur;
	}
	return 100;
}

void
SweetBattery::readSdamHealth(bool sdamValid)
{
	if (!sdamValid) {
		return;
	}
	/* QG_SDAM_RBAT_OFFSET (0xb14a-0xb14b): measured cell ESR in mOhm. */
	uint8_t lo = 0, hi = 0;
	if (!sweet_spmi_read(BATT_SID, 0xb14a, &lo) && !sweet_spmi_read(BATT_SID, 0xb14b, &hi)) {
		unsigned rbat = (unsigned)lo | ((unsigned)hi << 8);
		if (rbat >= 50 && rbat <= 500) {
			fSdamRbatMohm = rbat;
		}
	}
	/* QG_SDAM_LEARNED_CAPACITY_OFFSET (0xb168-0xb169): learned FCC in mAh. */
	if (!sweet_spmi_read(BATT_SID, 0xb168, &lo) && !sweet_spmi_read(BATT_SID, 0xb169, &hi)) {
		unsigned learned = (unsigned)lo | ((unsigned)hi << 8);
		if (learned >= 2000 && learned <= 4500) {
			fNominalCapMah = learned;
		}
	}
	/* QG_SDAM_CYCLE_COUNT_OFFSET (0xb158-0xb167): 8 x uint16_t LE SOC buckets. */
	unsigned sum = 0;
	bool ok = true;
	for (unsigned b = 0; b < 8; ++b) {
		unsigned off = 0xb158u + b * 2u;
		if (sweet_spmi_read(BATT_SID, off, &lo) || sweet_spmi_read(BATT_SID, off + 1u, &hi)) {
			ok = false;
			break;
		}
		unsigned v = (unsigned)lo | ((unsigned)hi << 8);
		if (v >= 5000) {
			ok = false;
			break;
		}
		sum += v;
	}
	if (ok) {
		fCycleCount = (sum + 4u) / 8u;
	}
}

void
SweetBattery::poll(void)
{
	uint8_t type, present, usb, path, charger, error, temperature;
	uint16_t rawVoltage;
	bool valid = fReal &&
	    !sweet_spmi_read(BATT_SID, 0x4804, &type) && type == 0x0d &&
	    !sweet_spmi_read(BATT_SID, 0x4808, &present) && (present & 1u) &&
	    readWord(0x48c0, &rawVoltage) && rawVoltage != 0x8000 &&
	    !sweet_spmi_read(BATT_SID, 0x1310, &usb) &&
	    !sweet_spmi_read(BATT_SID, 0x110b, &path) &&
	    !sweet_spmi_read(BATT_SID, 0x1006, &charger) &&
	    !sweet_spmi_read(BATT_SID, 0x1007, &error) &&
	    !sweet_spmi_read(BATT_SID, 0x100d, &temperature);
	unsigned mv = valid ? (unsigned)(((uint64_t)rawVoltage * 194637u) / 1000000u) : 0;
	/* Zero, reset, floating, or implausible data cannot become 0% battery. */
	valid = valid && mv >= 2800 && mv <= 4600;
	if (!valid) {
		/* sunfish: one bad read used to flash 100%; keep the last value. */
		if (fShown >= 0) {
			return;
		}
		publish(100, 4200, 0, true, true, false, true, false, false);
		return;
	}
	bool external = (usb & 0x10u) != 0;
	bool capable = external && (path & 0x10u) && (path & 1u) && !(path & 0x40u);
	unsigned state = charger & 7u;
	bool hwCharging = capable && state >= 1 && state <= 4 &&
	    !(error & 2u) && !(temperature & 0x0cu);
	/* Inhibit (0) does not by itself establish full capacity. */
	bool full = external && state == 5 && !(error & 2u);
	/* PWR-04: real battery temperature from QG SDAM (0xb148/0xb149, 0.1 C), JEITA fallback. */
	uint8_t tlo = 0, thi = 0;
	int sdt = 0;
	if (!sweet_spmi_read(BATT_SID, 0xb148, &tlo) && !sweet_spmi_read(BATT_SID, 0xb149, &thi)) {
		sdt = (int)(int16_t)((unsigned)tlo | ((unsigned)thi << 8));
	}
	if (sdt >= -200 && sdt <= 800 && (tlo != 0 || thi != 0)) {
		fTempC10 = (unsigned)(sdt > 0 ? sdt * 10 : 0);
		fTempReal = true;
	} else {
		/* JEITA zone (smb5-reg.h BAT_TEMP_STATUS_*): hard 3:2, soft 5:4 */
		fTempC10 = (temperature & 0x08u) ? 5000 : (temperature & 0x04u) ? 0 :
		    (temperature & 0x20u) ? 4500 : (temperature & 0x10u) ? 1000 : 2500;
		fTempReal = false;
	}
	int ma = 0;
	uint8_t subtype;
	uint16_t rawCurrent;
	bool currentValid = !sweet_spmi_read(BATT_SID, 0x4805, &subtype) &&
	    (subtype == 3 || subtype == 4) && readWord(0x48c2, &rawCurrent) && rawCurrent != 0x8000;
	if (currentValid) {
		int signedRaw = (rawCurrent & 0x8000u) ? (int)rawCurrent - 65536 : (int)rawCurrent;
		/* Linux: negative=charging; IOPMPowerSource: positive=charging, mA. */
		ma = (int)(-((int64_t)signedRaw * (subtype == 3 ? 152588 : 305176)) / 1000000);
	}
	/* 0966: the bolt only when the battery really gains charge (a weak port can drain it while "charging"). */
	bool charging = currentValid ? (external && ma > 50) : hwCharging;

	/* PWR-08: seed QG SDAM health (ESR, learned cap, cycles) on first valid sample. */
	uint8_t sdamValid = 0, sdamSoc = 0xff;
	bool sdam = false;
	if (fCharge < 0) {
		sdam = !sweet_spmi_read(BATT_SID, 0xb146, &sdamValid) &&
		    !sweet_spmi_read(BATT_SID, 0xb147, &sdamSoc) && sdamValid == 1 && sdamSoc <= 100;
		readSdamHealth(sdamValid == 1);
	}
	/* Voltage estimate: IR-corrected using SDAM ESR or Pixel 5 Z1(T) curve, averaged. */
	fRbatMohm = fSdamRbatMohm ? fSdamRbatMohm : estimateRbatMohm(fTempC10);
	unsigned ocv = mv;
	if (currentValid) {
		int adj = -(ma * (int)fRbatMohm) / 1000;	/* ma > 0 charging: the terminal reads high */
		int v = (int)mv + adj;
		ocv = (unsigned)(v > 2500 ? v : 2500);
	}
	fEmaMv = fEmaMv ? (fEmaMv * 3u + ocv) / 4u : ocv;
	int estimate = full ? 100 : (int)estimatePercent(fEmaMv, fTempC10);
	const int64_t cap = (int64_t)fNominalCapMah * 1000;
	uint64_t now = mach_absolute_time();
	if (fCharge < 0) {
		int diff = sdam ? (int)sdamSoc - estimate : 0;
		bool useSdam = sdam && diff <= 15 && diff >= -15;
		int seed = useSdam ? (int)sdamSoc : estimate;
		fCharge = cap * seed / 100;
		IOLog("SWEET BATTERY: SOC seeded %d%% from %s (SDAM valid %u soc %u, ocv %d%% at %u mV, rbat %u mOhm%s, nom %u mAh, cyc %u)\n",
		    seed, useSdam ? "SDAM" : "voltage", sdamValid, sdamSoc, estimate, fEmaMv,
		    fRbatMohm, fSdamRbatMohm ? " sdam" : " z1", fNominalCapMah, fCycleCount);
	} else if (currentValid) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(now - fLastAbs, &ns);
		uint64_t ms = ns / 1000000;
		if (ms > 4 * kPollMs) {
			ms = 4 * kPollMs;	/* a stalled poll must not integrate a stale current */
		}
		fCharge += (int64_t)ma * (int64_t)ms / 3600;	/* mA * ms -> uAh */
	}
	fLastAbs = now;
	int counted = (int)((fCharge * 100 + cap / 2) / cap);
	/* Pull toward the voltage estimate at rest only (no load/charge sag): 0.2 % per poll. */
	if (full) {
		fCharge = cap;
	} else if (currentValid && ma > -100 && ma < 100 && (counted - estimate > 10 || estimate - counted > 10)) {
		fCharge += (estimate > counted ? 1 : -1) * cap / 500;
	}
	if (fCharge < 0) {
		fCharge = 0;
	} else if (fCharge > cap) {
		fCharge = cap;
	}
	int target = (int)((fCharge * 100 + cap / 2) / cap);
	if (fShown < 0) {
		fShown = target;
	} else {
		/* Direction from the measured current; at rest either way toward the count. */
		bool gaining = full || (currentValid ? ma > -50 : charging);
		bool losing = currentValid ? ma < 50 : !external;
		if (target > fShown && gaining) {
			fShown++;
		} else if (target < fShown && losing) {
			fShown--;
		}
	}
	if ((fPolls++ % 12u) == 0) {
		/* the QG burst average (0x48c6) only logged, for comparison with the last sample we count */
		uint16_t rawBurst = 0;
		int burst = 0;
		if (currentValid && readWord(0x48c6, &rawBurst)) {
			int b = (rawBurst & 0x8000u) ? (int)rawBurst - 65536 : (int)rawBurst;
			burst = (int)(-((int64_t)b * (subtype == 3 ? 152588 : 305176)) / 1000000);
		}
		IOLog("SWEET BATTERY: %umV %dmA (burst %d) ocv %u est %d%% count %d%% (%lld mAh) shown %d%% ext=%d chg=%d "
		    "hw=%u temp %u\n", mv, ma, burst, fEmaMv, estimate, target, fCharge / 1000, fShown, external, charging,
		    state, fTempC10);
	}
	publish((unsigned)fShown, mv, ma, external, capable,
	    charging, full, true, currentValid);
}

void
SweetBattery::timerFired(OSObject *owner, IOTimerEventSource *sender)
{
	SweetBattery *self = OSDynamicCast(SweetBattery, owner);
	if (self && self->fRunning) {
		self->poll();
		sender->setTimeoutMS(kPollMs);
	}
}

bool
SweetBattery::start(IOService *provider)
{
	if (!IOPMPowerSource::start(provider)) {
		return false;
	}
	int real = 0;
	(void)PE_parse_boot_argn("sweetbattery", &real, sizeof(real));
	fReal = real == 1 && sweet_spmi_init() == 0;
	/* Publish a complete source BEFORE registerService wakes powerd. */
	poll();
	if (fReal) {
		fLoop = IOWorkLoop::workLoop();
		fTimer = IOTimerEventSource::timerEventSource(this, &SweetBattery::timerFired);
		if (fLoop && fTimer && fLoop->addEventSource(fTimer) == kIOReturnSuccess) {
			fTimerAdded = true;
			fRunning = true;
			fTimer->setTimeoutMS(kPollMs);
		} else {
			fReal = false;
			poll();
			IOLog("SWEET BATTERY: timer unavailable; static fallback\n");
		}
	}
	registerService();
	return true;
}

void
SweetBattery::stop(IOService *provider)
{
	if (fLoop && fTimerAdded) {
		/* Serialize against a running timer callback, including rearming. */
		(void)fLoop->runAction(&SweetBattery::stopPolling, this);
		fLoop->removeEventSource(fTimer);
		fTimerAdded = false;
	}
	IOPMPowerSource::stop(provider);
}

IOReturn
SweetBattery::stopPolling(OSObject *owner, void *, void *, void *, void *)
{
	SweetBattery *self = OSDynamicCast(SweetBattery, owner);
	if (!self) {
		return kIOReturnBadArgument;
	}
	self->fRunning = false;
	self->fTimer->cancelTimeout();
	self->fTimer->disable();
	return kIOReturnSuccess;
}

void
SweetBattery::free(void)
{
	OSSafeReleaseNULL(fTimer);
	OSSafeReleaseNULL(fLoop);
	IOPMPowerSource::free();
}
#endif /* ARM64_BOARD_CONFIG_SWEET */
