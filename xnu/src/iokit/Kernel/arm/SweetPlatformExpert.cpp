/*
 * Minimal device-tree platform expert for Redmi Note 10 Pro (sweet).
 * Uses XNU's normal platform, power-domain and nub initialization. Hardware
 * interrupt and power-management services are supplied by separate drivers.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <kern/clock.h>

extern "C" void sweet_syssleep_set_alarm_rel(uint32_t secs);
extern "C" void sweet_syssleep_set_alarm_delta(uint32_t delta_s);
extern "C" void sweet_syssleep_clear_alarm(void);

class SweetPlatformExpert : public IODTPlatformExpert {
	OSDeclareDefaultStructors(SweetPlatformExpert);
	OSObject *pmSettingHandle = NULL;

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
	const char *deleteList(void) APPLE_KEXT_OVERRIDE;
	const char *excludeList(void) APPLE_KEXT_OVERRIDE;
	long getGMTTimeOfDay(void) APPLE_KEXT_OVERRIDE;
	void setGMTTimeOfDay(long secs) APPLE_KEXT_OVERRIDE;
	IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
	    void *param1, void *param2, void *param3, void *param4) APPLE_KEXT_OVERRIDE;
	static IOReturn handlePMSetting(OSObject *target, const OSSymbol *type,
	    OSObject *val, uintptr_t refcon);
};

OSDefineMetaClassAndStructors(SweetPlatformExpert, IODTPlatformExpert);

/*
 * flame: the shim arms the APSS watchdog (qcom,wdt@17c10000, ~30 s bite)
 * and sets the PON reason to bootloader, so a kernel that hangs or panics
 * resets the phone into fastboot. Pet it while threads run. flamewdt=0
 * turns it off; flamereboot=N stops petting after about N seconds, which
 * bounds an unattended test run.
 */
extern "C" vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#include "../../../bsd/dev/sweet_stall.h"      /* 1311 */
#define FLAME_WDT_PA    0x17c10000
#define FLAME_WDT_RST   0x04
#define FLAME_WDT_EN    0x08
#define FLAME_WDT_PET_S 5

static void
flame_wdt_thread(void *arg)
{
	volatile uint32_t *wdt = (volatile uint32_t *)arg;
	int reboot_s = 0;
	PE_parse_boot_argn("flamereboot", &reboot_s, sizeof(reboot_s));
	for (int t = 0; reboot_s <= 0 || t < reboot_s; t += FLAME_WDT_PET_S) {
		wdt[FLAME_WDT_RST / 4] = 1;
		if (t == 0) {
			sweet_stall_wdt_setup(wdt);     /* 1311: bark at 20 s -> SWEET STALL dump (bite unchanged) */
		}
		IOSleep(FLAME_WDT_PET_S * 1000);
	}
	IOLog("FLAME WDT: flamereboot=%d reached, no more pets: reset follows\n", reboot_s);
	for (;;) {
		IOSleep(1000000);
	}
}

static volatile uint32_t *sweet_wdt_va;

/* PWR-09: pause APSS WDT across system sleep (as Linux qcom-wdt.c) and restore+pet on wake. */
extern "C" uint32_t sweet_wdt_suspend(void);
extern "C" uint32_t
sweet_wdt_suspend(void)
{
	volatile uint32_t *wdt = sweet_wdt_va;
	if (wdt == NULL) {
		return 0;
	}
	uint32_t en = wdt[FLAME_WDT_EN / 4];
	if (en & 1u) {
		wdt[FLAME_WDT_RST / 4] = 1;
		wdt[FLAME_WDT_EN / 4] = 0;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
	return en;
}

extern "C" void sweet_wdt_resume(uint32_t saved_en);
extern "C" void
sweet_wdt_resume(uint32_t saved_en)
{
	volatile uint32_t *wdt = sweet_wdt_va;
	if (wdt == NULL || !(saved_en & 1u)) {
		return;
	}
	wdt[FLAME_WDT_RST / 4] = 1;
	wdt[FLAME_WDT_EN / 4] = saved_en;
	__asm__ volatile ("dsb sy" ::: "memory");
}

extern "C" void sweet_wdt_pet_nosleep(void);
extern "C" void
sweet_wdt_pet_nosleep(void)
{
	volatile uint32_t *wdt = sweet_wdt_va;
	if (wdt != NULL) {
		wdt[FLAME_WDT_RST / 4] = 1;
		__asm__ volatile ("dsb sy" ::: "memory");
	}
}

static void
flame_wdt_start(void)
{
	int enabled = 1;
	PE_parse_boot_argn("flamewdt", &enabled, sizeof(enabled));
	volatile uint32_t *wdt = (volatile uint32_t *)ml_io_map(FLAME_WDT_PA, 0x1000);
	if (wdt == NULL) {
		IOLog("FLAME WDT: mapping failed\n");
		return;
	}
	if (!(wdt[FLAME_WDT_EN / 4] & 1)) {
		IOLog("FLAME WDT: not armed by the shim\n");
		return;
	}
	wdt[FLAME_WDT_RST / 4] = 1;
	if (!enabled) {
		wdt[FLAME_WDT_EN / 4] = 0;
		IOLog("FLAME WDT: disabled (flamewdt=0)\n");
		return;
	}
	sweet_wdt_va = wdt;
	IOCreateThread(flame_wdt_thread, (void *)wdt);
	IOLog("FLAME WDT: petting every %d s\n", FLAME_WDT_PET_S);
}

/*
 * Time of day: the PM8150 RTC (SPMI SID 0, peripheral 0x6000) counts seconds
 * from whenever it was last set; Android cannot write it either
 * (qcom,qpnp-rtc-write = 0) and keeps an offset. Here the offset is boot-arg
 * sweetrtcoff (tools/flame-run.sh computes it from the Mac's clock). The
 * RTC is published as the IORTC resource: IOKitInitializeTime waits up to
 * 30 s for it (every boot did) before reading the calendar.
 */
#include "../../../bsd/dev/sweet_spmi.h"

#define PM8150_RTC_CTRL         0x6046
#define PM8150_RTC_RDATA0       0x6048

static int
sweet_rtc_read(uint32_t *secs)
{
	uint8_t b[4], again;
	if (sweet_spmi_init() != 0) {
		return -1;
	}
	for (int tries = 0; tries < 3; tries++) {
		for (unsigned i = 0; i < 4; i++) {
			if (sweet_spmi_read(0, PM8150_RTC_RDATA0 + i, &b[i]) != 0) {
				return -1;
			}
		}
		/* The low byte rolled over between the reads: read again (rtc-pm8xxx does the same). */
		if (sweet_spmi_read(0, PM8150_RTC_RDATA0, &again) != 0) {
			return -1;
		}
		if (again >= b[0]) {
			*secs = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
			return 0;
		}
	}
	return -1;
}

/* For the USB command server's "rtc" (bsd/dev/sweet_usb.c): offset calibration from the Mac. */
extern "C" int
sweet_rtc_seconds(uint32_t *secs)
{
	return sweet_rtc_read(secs);
}

long
SweetPlatformExpert::getGMTTimeOfDay(void)
{
	uint32_t rtc = 0;
	uint64_t off = 0;
	if (sweet_rtc_read(&rtc) != 0) {
		return 0;
	}
	(void)PE_parse_boot_argn("sweetrtcoff", &off, sizeof(off));
	return (long)((uint64_t)rtc + off);
}

void
SweetPlatformExpert::setGMTTimeOfDay(long secs)
{
	uint32_t rtc = 0;
	if (sweet_rtc_read(&rtc) == 0) {
		IOLog("SWEET RTC: time set to %ld (RTC %u, offset %ld); the RTC is read-only, not kept\n",
		    secs, rtc, secs - (long)rtc);
	}
}

extern "C" void sweet_log_mirror_start(void);
extern "C" void sweet_poke_start(void);
extern "C" void sweet_stall_start(void);        /* 1313: osfmk/arm64/sweet_stall.c */
extern "C" int sweet_reboot_fastboot;
extern "C" int sweet_pon_set_reboot_reason(uint8_t reason);
extern "C" int sweet_pon_set_ps_hold_shutdown(void);

#define SWEET_PSCI_SYSTEM_OFF   0x84000008ULL
#define SWEET_PSCI_SYSTEM_RESET 0x84000009ULL
#define SWEET_PS_HOLD_PA        0x0c264000ULL
#define SWEET_IMEM_REASON_PA    0x146ab65cULL
#define SWEET_RESTART_BOOTLDR   0x77665500U

static volatile uint32_t *sweet_ps_hold_va;
static volatile uint32_t *sweet_imem_reason_va;

static int
sweet_halt_restart(unsigned int type)
{
	if (type == kPEHaltCPU || type == kPEUPSDelayHaltCPU) {
		/* Program PM8150 PS_HOLD = SHUTDOWN (0x4) and clear bootloader cookie BEFORE PSCI_SYSTEM_OFF:
		 * Qualcomm TZ drops PS_HOLD directly and shim.c leaves PON_PS_HOLD_RESET_CTL = HARD_RESET (0x7). */
		(void)sweet_pon_set_reboot_reason(0x00u);
		if (sweet_imem_reason_va != NULL) {
			*sweet_imem_reason_va = 0;
		}
		(void)sweet_pon_set_ps_hold_shutdown();
		IOLog("SWEET POWER: kPEHaltCPU -> PMIC SHUTDOWN + PSCI SYSTEM_OFF\n");
		__asm__ volatile ("dsb sy" ::: "memory");
		{
			register uint64_t x0 __asm__("x0") = SWEET_PSCI_SYSTEM_OFF;
			__asm__ volatile ("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
		}
		if (sweet_ps_hold_va != NULL) {
			*sweet_ps_hold_va = 0;
			__asm__ volatile ("dsb sy" ::: "memory");
		}
		for (;;) {
			__asm__ volatile ("wfe");
		}
	}
	if (type == kPERestartCPU || type == kPEPanicRestartCPU || type == kPEPanicRestartCPUNoCallouts) {
		bool to_fb = (type != kPERestartCPU) || (sweet_reboot_fastboot != 0);
		if (to_fb) {
			(void)sweet_pon_set_reboot_reason(0x02u); /* PON_REASON_BOOTLOADER */
			if (sweet_imem_reason_va != NULL) {
				*sweet_imem_reason_va = SWEET_RESTART_BOOTLDR;
			}
		} else {
			(void)sweet_pon_set_reboot_reason(0x00u); /* normal reboot into boot_a */
			if (sweet_imem_reason_va != NULL) {
				*sweet_imem_reason_va = 0;
			}
		}
		IOLog("SWEET POWER: %s -> PSCI SYSTEM_RESET (%s)\n",
		    type == kPERestartCPU ? "kPERestartCPU" : "kPEPanicRestartCPU",
		    to_fb ? "fastboot" : "normal");
		__asm__ volatile ("dsb sy" ::: "memory");
		{
			register uint64_t x0 __asm__("x0") = SWEET_PSCI_SYSTEM_RESET;
			__asm__ volatile ("smc #0" : "+r"(x0) :: "x1", "x2", "x3", "memory");
		}
		if (sweet_ps_hold_va != NULL) {
			*sweet_ps_hold_va = 0;
			__asm__ volatile ("dsb sy" ::: "memory");
		}
		for (;;) {
			__asm__ volatile ("wfe");
		}
	}
	return 0;
}

bool
SweetPlatformExpert::start(IOService *provider)
{
	sweet_log_mirror_start();       /* crash rescue: bsd/dev/sweet_ufs.c */
	sweet_stall_start();            /* 1313: the stall detector from here (was: sweet_cpufreq_init + 15 s) */
	IOLog("SWEET: starting device-tree platform expert\n");
	if (!IODTPlatformExpert::start(provider)) {
		return false;
	}
	flame_wdt_start();
	sweet_ps_hold_va = (volatile uint32_t *)ml_io_map(SWEET_PS_HOLD_PA, 0x1000);
	sweet_imem_reason_va = (volatile uint32_t *)ml_io_map(SWEET_IMEM_REASON_PA & ~0xfffULL, 0x1000);
	if (sweet_imem_reason_va != NULL) {
		sweet_imem_reason_va = (volatile uint32_t *)((uintptr_t)sweet_imem_reason_va + (SWEET_IMEM_REASON_PA & 0xfffULL));
	}
	PE_parse_boot_argn("sweetrebootfb", &sweet_reboot_fastboot, sizeof(sweet_reboot_fastboot));
	PE_halt_restart = sweet_halt_restart;
	sweet_poke_start();             /* register scripts: bsd/dev/sweet_poke.c */
	uint32_t rtc = 0;
	uint8_t ctrl = 0;
	if (sweet_rtc_read(&rtc) == 0 && sweet_spmi_read(0, PM8150_RTC_CTRL, &ctrl) == 0) {
		IOLog("SWEET RTC: PM8150 RTC %u s (ctrl %02x), time of day %ld\n", rtc, ctrl, getGMTTimeOfDay());
		publishResource("IORTC", this);
	} else {
		IOLog("SWEET RTC: PM8150 RTC not readable; no time of day\n");
	}
	IOPMrootDomain *rd = IOService::getPMRootDomain();
	if (rd != NULL) {
		const OSSymbol *settings[] = {
			OSSymbol::withCString(kIOPMSettingAutoWakeSecondsKey),
			OSSymbol::withCString(kIOPMSettingAutoWakeCalendarKey),
			OSSymbol::withCString(kIOPMSettingDebugWakeRelativeKey),
			OSSymbol::withCString(kIOPMSettingMaintenanceWakeCalendarKey),
			OSSymbol::withCString(kIOPMSettingSleepServiceWakeCalendarKey),
			NULL
		};
		IOReturn sret = rd->registerPMSettingController(settings,
		    &SweetPlatformExpert::handlePMSetting, this, 0, &pmSettingHandle);
		IOLog("SWEET POWER: registered PMSettingController for wake alarms rc=0x%x\n", sret);
		for (unsigned i = 0; settings[i] != NULL; i++) {
			settings[i]->release();
		}
	}
	registerService();
	IOLog("SWEET: platform expert registered\n");
	return true;
}

static uint64_t
sweet_cal_to_utc_secs(const IOPMCalendarStruct *cs)
{
	/* Civil date (year, month 1..12, day 1..31, hour, min, sec) -> Unix UTC seconds. */
	if (cs == NULL || cs->year < 1970 || cs->month < 1 || cs->month > 12 || cs->day < 1 || cs->day > 31) {
		return 0;
	}
	int64_t y = (int64_t)cs->year - (cs->month <= 2 ? 1 : 0);
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	uint64_t yoe = (uint64_t)(y - era * 400);
	uint64_t m = cs->month;
	uint64_t doy = (153 * (m + (m > 2 ? (uint64_t)-3 : 9)) + 2) / 5 + cs->day - 1;
	uint64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	int64_t days = era * 146097 + (int64_t)doe - 719468;
	if (days < 0) {
		return 0;
	}
	return (uint64_t)days * 86400ULL + (uint64_t)cs->hour * 3600ULL +
	    (uint64_t)cs->minute * 60ULL + (uint64_t)cs->second;
}

IOReturn
SweetPlatformExpert::handlePMSetting(OSObject *target __unused, const OSSymbol *type,
    OSObject *val, uintptr_t refcon __unused)
{
	if (type == NULL || val == NULL) {
		return kIOReturnSuccess;
	}
	const char *name = type->getCStringNoCopy();
	if (type->isEqualTo(kIOPMSettingDebugWakeRelativeKey) ||
	    type->isEqualTo(kIOPMSettingAutoWakeSecondsKey)) {
		OSNumber *n = OSDynamicCast(OSNumber, val);
		if (n != NULL) {
			uint32_t secs = n->unsigned32BitValue();
			if (secs == 0) {
				sweet_syssleep_clear_alarm();
			} else if (type->isEqualTo(kIOPMSettingDebugWakeRelativeKey)) {
				sweet_syssleep_set_alarm_rel(secs);
			} else {
				sweet_syssleep_set_alarm_delta(secs);
			}
			IOLog("SWEET POWER: PMSetting %s = %u s\n", name ? name : "?", secs);
		}
		return kIOReturnSuccess;
	}
	OSData *data = OSDynamicCast(OSData, val);
	if (data != NULL && data->getLength() == sizeof(IOPMCalendarStruct)) {
		const IOPMCalendarStruct *cs = (const IOPMCalendarStruct *)data->getBytesNoCopy();
		if (cs->year == 0) {
			sweet_syssleep_clear_alarm();
			IOLog("SWEET POWER: PMSetting %s cleared\n", name ? name : "?");
		} else {
			uint64_t target_utc = sweet_cal_to_utc_secs(cs);
			clock_sec_t now_s = 0;
			clock_nsec_t now_ns = 0;
			clock_get_calendar_nanotime(&now_s, &now_ns);
			uint32_t delta = (target_utc > (uint64_t)now_s) ? (uint32_t)(target_utc - (uint64_t)now_s) : 1u;
			sweet_syssleep_set_alarm_delta(delta);
			IOLog("SWEET POWER: PMSetting %s %04u-%02u-%02u %02u:%02u:%02u UTC (in %u s)\n",
			    name ? name : "?", cs->year, cs->month, cs->day, cs->hour, cs->minute, cs->second, delta);
		}
	}
	return kIOReturnSuccess;
}

IOReturn
SweetPlatformExpert::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
    void *param1, void *param2, void *param3, void *param4)
{
	if (functionName != NULL && functionName->isEqualTo("IOPMSetSleepSupported")) {
		return kIOReturnSuccess;
	}
	return IODTPlatformExpert::callPlatformFunction(functionName, waitForFunction,
	    param1, param2, param3, param4);
}

const char *
SweetPlatformExpert::deleteList(void)
{
	return "()";
}

const char *
SweetPlatformExpert::excludeList(void)
{
	return "('chosen', 'defaults', 'cpus', 'options', 'baseband')";
}

void
SweetPlatformExpert::processTopLevel(IORegistryEntry *root)
{
	/*
	 * The stock implementation requires an Apple NVRAM /options node.
	 * SWEET has no NVRAM controller; publish real CPU/device nodes without
	 * inventing one. createNubs adds the topology's logical CPU/cluster IDs.
	 */
	IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
	if (cpus != NULL) {
		createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, NULL));
		cpus->release();
	}
	createNubs(this, IODTFindMatchingEntries(root, kIODTExclusive, excludeList()));

	/*
	 * No AppleARMIO driver publishes the /arm-io children: do it here so
	 * built-in drivers (the display, AppleCLCD) can match them. The GIC is
	 * driven by the platform code and gets no nub. The nubs hang off this
	 * platform expert: IOPlatformDevice::compareName asks its provider.
	 */
	IORegistryEntry *armio = root->childFromPath("arm-io", gIODTPlane);
	if (armio != NULL) {
		createNubs(this, IODTFindMatchingEntries(armio, kIODTExclusive, "('gic')"));
		armio->release();
	}
}

/*
 * hw.target / hw.product come from IODTPlatformExpert: the first root
 * "compatible" string and "model" (D22AP / iPhone10,3 in the ADT), which
 * is what the iPhone userland (MobileGestalt) expects.
 */
#endif /* SWEET */
