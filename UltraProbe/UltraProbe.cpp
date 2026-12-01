// UltraProbe: read-only diagnostics for S3 sleep/wake on Intel desktops with
// a separate PCH (Arrow Lake-S / Z890), written to find why the system woke
// by itself and why a key press gave a DarkWake.
//
// It takes a snapshot on three events:
//   sleep       kIOMessageSystemWillSleep
//   dark-wake   kIOMessageSystemCapabilityChange, DidChange, from no
//               capabilities to CPU without Graphics (the S3 resume)
//   full-wake   kIOMessageSystemCapabilityChange, DidChange, Graphics gained
// (Priority sleep/wake clients get kIOMessageSystemHasPoweredOn only on the
// full wake, so it is not used to detect the resume.)
//
// A snapshot holds:
//   soc     SoC PMC: PM1 status/enable, GPE0 status/enable (base + 0x60/0x70,
//           four dwords, GPE 0x00-0x7F) and GPE1 status/enable (base +
//           0x10/0x1C, three dwords, GPE 0x80-0xDF). Base from SoCACPIBase.
//   pch     the same layout at the PCH PMC base, read through ACPI from
//           \_SB.<PCHACPIDevice>.<PCHBaseName> (\_SB.PC02.ABAS). On Z890 the
//           PCH GPE1 dwords are the PRR2 S210..S212 registers of the PchGpe
//           SSDT and GPE0 dword 3 is PRR2 S200.
//   pci     PMCS of every IOPCIDevice with PME_Status or PME_En, and Root
//           Control/Status of every PCIe root port with a PME pending.
//   scan    PMCS of every function on the ScanBuses root buses, read by
//           address through an IOPCIDevice on that bus
//           (IOPCIDevice::configRead(space, offset), the path the IOPCIFamily
//           configurator uses to probe empty slots), so functions without an
//           IOPCIDevice (hidden PCH devices) are seen too; only functions
//           with PME_Status or PME_En are listed.
//   PTS/WAK the register snapshots that SSDT-UltraSleep-Debug stores in
//           \_SB.PRR2 in _PTS and _WAK (layout WSPV = 3), if loaded.
//   typed   ACPI devices with acpi-wake-type and their acpi-wake-gpe, and
//           IOPMrootDomain "Wake Type" / "Wake Reason".
//   rtc     CMOS clock registers 0x00-0x0B and 0x0D (time, alarm, control
//           registers A, B, D) and the time they encode, compared with the
//           system calendar. Also read once when AppleRTC is published
//           ("boot"). Register C is not read: reading it clears the alarm
//           flag that AppleRTC handles.
//
// The only hardware write is the CMOS index register (port 0x70), which must
// be written to select the register that is then read from port 0x71. It is
// done the way AppleRTC does it: through IOACPIPlatformDevice::ioWrite8 /
// ioRead8 of the RTC device, holding AppleRTC's own spin lock with interrupts
// disabled, so an index write here cannot fall between an index write and a
// data write of AppleRTC (which would send AppleRTC's data to another
// register). The lock is a private field of AppleRTC; its offset comes from
// the disassembly of AppleRTC 2.0.1 (macOS 15.8.3, 24H241) and is used only
// after two neighbouring fields of the same build (the provider pointer and
// the index port) match what IOKit reports. Everything else (status registers
// are write-one-to-clear) is only read.
//
// Each line goes to IOLog (kernel message buffer, `sudo dmesg`; OpenCore-
// injected kexts do not reach the unified log) and into the last kHistoryMax
// lines of the "UltraProbeLog" property, which `ioreg -rc UltraProbe -w0 -a`
// reads without root and which a burst of wake messages cannot push out.

#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOLocks.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <architecture/i386/pio.h>

static const unsigned kHistoryMax = 160;
static const unsigned kMaxScanBuses = 4;
static const unsigned kRtcRegs = 0x0E;      // 0x00-0x0D; 0x0C (register C) is not read

class UltraProbe : public IOService
{
    OSDeclareDefaultStructors(UltraProbe)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

private:
    IONotifier *fNotifier;
    IOLock     *fLock;              // fHistory
    OSArray    *fHistory;
    UInt32      fCycle;

    UInt16      fSocBase;
    char        fPchDevice[8];
    char        fBaseName[8];
    UInt16      fPchBase;           // 0 until resolved
    UInt8       fScanBuses[kMaxScanBuses];
    unsigned    fScanBusCount;

    IONotifier *fRtcNotifier;
    char        fRtcClass[16];
    UInt32      fRtcIndexPort;
    UInt32      fRtcProviderOffset;
    UInt32      fRtcPortOffset;
    UInt32      fRtcLockOffset;

    static IOReturn powerHandler(void *target, void *refCon, UInt32 messageType,
                                 IOService *provider, void *messageArgument,
                                 vm_size_t argSize);
    static bool rtcPublished(void *target, void *refCon, IOService *newService,
                             IONotifier *notifier);
    void readConfig();
    void snapshot(const char *when);
    void dumpRtc(const char *when, IOService *rtc = nullptr);
    bool readRtc(IOService *given, UInt8 regs[kRtcRegs], char *why, size_t whySize);
    void dumpPmc(const char *when, const char *tag, UInt16 base);
    void dumpPci(const char *when);
    void scanBuses(const char *when);
    void dumpAcpiSnapshots(const char *when);
    void dumpWakeTypes(const char *when);
    bool resolvePchBase();
    void record(const char *line);
    void publish();
};

OSDefineMetaClassAndStructors(UltraProbe, IOService)

// ---------------------------------------------------------------------------
// Helpers

static void copyString(IORegistryEntry *entry, const char *key, char *buf, size_t size)
{
    OSObject *obj = entry->copyProperty(key);
    OSString *str = OSDynamicCast(OSString, obj);
    if (str && str->getLength() > 0 && str->getLength() < size) {
        strlcpy(buf, str->getCStringNoCopy(), size);
    }
    OSSafeReleaseNULL(obj);
}

// Registry properties are read with copyProperty, which returns a retained
// object: a getProperty result belongs to the entry and is released as soon
// as the property is replaced or removed by another thread.
static bool copyNumber(IORegistryEntry *entry, const char *key, UInt32 *value)
{
    OSObject *obj = entry->copyProperty(key);
    OSNumber *num = OSDynamicCast(OSNumber, obj);
    bool      ok = num != nullptr;
    if (ok) {
        *value = num->unsigned32BitValue();
    }
    OSSafeReleaseNULL(obj);
    return ok;
}

// The first registered IOACPIPlatformDevice with this name, retained.
static IOACPIPlatformDevice *findAcpiDevice(const char *name)
{
    OSDictionary *match = IOService::serviceMatching("IOACPIPlatformDevice");
    OSIterator   *iter = match ? IOService::getMatchingServices(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (!iter) {
        return nullptr;
    }
    IOACPIPlatformDevice *found = nullptr;
    OSObject *obj;
    while ((obj = iter->getNextObject())) {
        IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, obj);
        if (dev && dev->getName() && !strncmp(dev->getName(), name, 5)) {
            found = dev;
            found->retain();
            break;
        }
    }
    iter->release();
    return found;
}

// An IOPCIDevice on this bus, retained; config reads by address through it
// go to the host bridge of its segment.
static IOPCIDevice *findPciOnBus(UInt8 bus)
{
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    OSIterator   *iter = match ? IOService::getMatchingServices(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (!iter) {
        return nullptr;
    }
    IOPCIDevice *found = nullptr;
    OSObject *obj;
    while ((obj = iter->getNextObject())) {
        IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, obj);
        if (dev && !dev->isInactive() && dev->getBusNumber() == bus) {
            found = dev;
            found->retain();
            break;
        }
    }
    iter->release();
    return found;
}

// ---------------------------------------------------------------------------
// Life cycle

void UltraProbe::readConfig()
{
    UInt32 soc = 0x1800;
    copyNumber(this, "SoCACPIBase", &soc);
    fSocBase = (UInt16)soc;

    strlcpy(fPchDevice, "PC02", sizeof(fPchDevice));
    strlcpy(fBaseName, "ABAS", sizeof(fBaseName));
    copyString(this, "PCHACPIDevice", fPchDevice, sizeof(fPchDevice));
    copyString(this, "PCHBaseName", fBaseName, sizeof(fBaseName));

    fScanBusCount = 0;
    OSObject *obj = copyProperty("ScanBuses");
    OSArray  *arr = OSDynamicCast(OSArray, obj);
    if (arr) {
        for (unsigned i = 0; i < arr->getCount() && fScanBusCount < kMaxScanBuses; i++) {
            OSNumber *num = OSDynamicCast(OSNumber, arr->getObject(i));
            if (num && num->unsigned32BitValue() <= 0xFF) {
                fScanBuses[fScanBusCount++] = (UInt8)num->unsigned32BitValue();
            }
        }
    }
    OSSafeReleaseNULL(obj);

    // AppleRTC 2.0.1 (macOS 15.8.3, 24H241): rtcRead() calls the provider at
    // +0x90 with the index port at +0xA0; every register access holds the
    // IOSimpleLock at +0x98 with interrupts disabled.
    strlcpy(fRtcClass, "AppleRTC", sizeof(fRtcClass));
    copyString(this, "RTCDriverClass", fRtcClass, sizeof(fRtcClass));
    fRtcIndexPort = 0x70;
    fRtcProviderOffset = 0x90;
    fRtcPortOffset = 0xA0;
    fRtcLockOffset = 0x98;
    copyNumber(this, "RTCIndexPort", &fRtcIndexPort);
    copyNumber(this, "RTCProviderOffset", &fRtcProviderOffset);
    copyNumber(this, "RTCPortOffset", &fRtcPortOffset);
    copyNumber(this, "RTCLockOffset", &fRtcLockOffset);
}

bool UltraProbe::start(IOService *provider)
{
    if (!IOService::start(provider)) {
        return false;
    }
    readConfig();
    fLock = IOLockAlloc();
    fHistory = OSArray::withCapacity(kHistoryMax + 1);
    if (!fLock || !fHistory) {
        return false;
    }
    fNotifier = registerPrioritySleepWakeInterest(&UltraProbe::powerHandler, this, nullptr);

    char line[128];
    snprintf(line, sizeof(line), "UP: started, SoC base 0x%x, PCH base from %s.%s, sleep/wake messages %s",
             fSocBase, fPchDevice, fBaseName, fNotifier ? "registered" : "NOT registered");
    record(line);
    publish();

    // One "boot" read of the clock as soon as AppleRTC is published (it may
    // start after this kext); the handler also runs for an AppleRTC that is
    // already published.
    OSDictionary *rtcMatch = IOService::serviceMatching(fRtcClass);
    if (rtcMatch) {
        fRtcNotifier = addMatchingNotification(gIOFirstPublishNotification, rtcMatch,
                                               &UltraProbe::rtcPublished, this, nullptr, 0);
        rtcMatch->release();
    }

    registerService();
    return true;
}

void UltraProbe::stop(IOService *provider)
{
    if (fRtcNotifier) {
        fRtcNotifier->remove();
        fRtcNotifier = nullptr;
    }
    if (fNotifier) {
        fNotifier->remove();
        fNotifier = nullptr;
    }
    IOService::stop(provider);
}

bool UltraProbe::rtcPublished(void *target, void *refCon, IOService *newService,
                              IONotifier *notifier)
{
    UltraProbe *self = static_cast<UltraProbe *>(target);
    if (self) {
        self->dumpRtc("boot", newService);
        self->publish();
    }
    return true;
}

void UltraProbe::free()
{
    OSSafeReleaseNULL(fHistory);
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
    IOService::free();
}

IOReturn UltraProbe::powerHandler(void *target, void *refCon, UInt32 messageType,
                                  IOService *provider, void *messageArgument,
                                  vm_size_t argSize)
{
    UltraProbe *self = static_cast<UltraProbe *>(target);
    if (!self) {
        return kIOReturnSuccess;
    }
    if (messageType == kIOMessageSystemWillSleep) {
        self->fCycle++;
        self->snapshot("sleep");
    } else if (messageType == kIOMessageSystemCapabilityChange && messageArgument) {
        const IOPMSystemCapabilityChangeParameters *cap =
            static_cast<const IOPMSystemCapabilityChangeParameters *>(messageArgument);
        if (!(cap->changeFlags & kIOPMSystemCapabilityDidChange)) {
            return kIOReturnSuccess;
        }
        if (cap->fromCapabilities == 0 &&
            (cap->toCapabilities & kIOPMSystemCapabilityCPU) &&
            !(cap->toCapabilities & kIOPMSystemCapabilityGraphics)) {
            self->snapshot("dark-wake");
        } else if (!(cap->fromCapabilities & kIOPMSystemCapabilityGraphics) &&
                   (cap->toCapabilities & kIOPMSystemCapabilityGraphics)) {
            self->snapshot("full-wake");
        }
    }
    return kIOReturnSuccess;
}

// ---------------------------------------------------------------------------
// Snapshot

void UltraProbe::snapshot(const char *when)
{
    clock_sec_t  secs = 0;
    clock_usec_t usecs = 0;
    clock_get_calendar_microtime(&secs, &usecs);
    char line[96];
    snprintf(line, sizeof(line), "UP: c%u %s t=%lu.%03u", fCycle, when,
             (unsigned long)secs, (unsigned)(usecs / 1000));
    record(line);

    dumpRtc(when);
    dumpPmc(when, "soc", fSocBase);
    if (resolvePchBase()) {
        dumpPmc(when, "pch", fPchBase);
    }
    dumpPci(when);
    scanBuses(when);
    dumpAcpiSnapshots(when);
    dumpWakeTypes(when);
    publish();
}

// PMC ACPI I/O block: PM1 status/enable at +0/+2, GPE1 status/enable at
// +0x10/+0x1C (three dwords), GPE0 status/enable at +0x60/+0x70 (four dwords).
void UltraProbe::dumpPmc(const char *when, const char *tag, UInt16 base)
{
    UInt32 g0s[4], g0e[4], g1s[3], g1e[3];
    for (unsigned i = 0; i < 4; i++) {
        g0s[i] = inl((UInt16)(base + 0x60 + 4 * i));
        g0e[i] = inl((UInt16)(base + 0x70 + 4 * i));
    }
    for (unsigned i = 0; i < 3; i++) {
        g1s[i] = inl((UInt16)(base + 0x10 + 4 * i));
        g1e[i] = inl((UInt16)(base + 0x1C + 4 * i));
    }
    char line[288];
    snprintf(line, sizeof(line),
             "UP: c%u %s %s@%x PM1=%04x/%04x"
             " G0S=%08x.%08x.%08x.%08x G0E=%08x.%08x.%08x.%08x"
             " G1S=%08x.%08x.%08x G1E=%08x.%08x.%08x",
             fCycle, when, tag, base, inw(base), inw((UInt16)(base + 2)),
             g0s[0], g0s[1], g0s[2], g0s[3], g0e[0], g0e[1], g0e[2], g0e[3],
             g1s[0], g1s[1], g1s[2], g1e[0], g1e[1], g1e[2]);
    record(line);
}

// \_SB.<PCHACPIDevice>.<PCHBaseName> through ACPI, accepted when it looks
// like an ACPI I/O base (I/O space above the legacy range, 256-byte aligned)
// and is not the SoC base. ACPI devices are registered after this kext
// starts, so the first lookup happens on the first sleep.
bool UltraProbe::resolvePchBase()
{
    if (fPchBase) {
        return true;
    }
    IOACPIPlatformDevice *dev = findAcpiDevice(fPchDevice);
    if (!dev) {
        return false;
    }
    UInt32   base = 0;
    IOReturn ret = dev->evaluateInteger(fBaseName, &base);
    dev->release();

    bool ok = ret == kIOReturnSuccess && base >= 0x400 && base <= 0xFF00 && !(base & 0xFF) && base != fSocBase;
    char line[128];
    snprintf(line, sizeof(line), "UP: %s.%s = 0x%x (ret 0x%x) %s", fPchDevice, fBaseName, base, ret,
             ok ? "used as PCH base" : "rejected");
    record(line);
    if (ok) {
        fPchBase = (UInt16)base;
    }
    return ok;
}

// ---------------------------------------------------------------------------
// CMOS clock

// Days since 1970-01-01 for a proleptic Gregorian date, and back
// (H. Hinnant's days_from_civil / civil_from_days).
static int64_t daysFromCivil(int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int64_t  era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civilFromDays(int64_t z, int64_t *y, unsigned *m, unsigned *d)
{
    z += 719468;
    const int64_t  era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int64_t)yoe + era * 400 + (*m <= 2);
}

static bool decodeRtcField(UInt8 v, bool bcd, unsigned *out)
{
    if (!bcd) {
        *out = v;
        return true;
    }
    if ((v & 0x0F) > 9 || (v >> 4) > 9) {
        return false;
    }
    *out = (v >> 4) * 10 + (v & 0x0F);
    return true;
}

// Index write, then data read: the same two calls AppleRTC::rtcRead makes on
// the same device. Bit 7 of the index (NMI disable on Intel) stays 0, as in
// AppleRTC.
static UInt8 cmosRead(IOACPIPlatformDevice *dev, UInt16 indexPort, UInt8 reg)
{
    dev->ioWrite8(indexPort, (UInt8)(reg & 0x7F), nullptr);
    return dev->ioRead8((UInt16)(indexPort + 1), nullptr);
}

// Reads registers 0x00-0x0B and 0x0D under AppleRTC's spin lock, at a moment
// when register A shows no update in progress (UIP clear guarantees at least
// 244 us before the next update; the reads take a few microseconds).
// regs[0x0C] is set to 0 and is not read.
// `given` is the AppleRTC passed to the publish notification handler; without
// it the service is looked up (sleep/wake handlers).
bool UltraProbe::readRtc(IOService *given, UInt8 regs[kRtcRegs], char *why, size_t whySize)
{
    IOService *rtc = given;
    if (rtc) {
        rtc->retain();
    } else {
        OSDictionary *match = IOService::serviceMatching(fRtcClass);
        rtc = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
    }
    if (!rtc) {
        snprintf(why, whySize, "no %s service", fRtcClass);
        return false;
    }

    bool ok = false;
    do {
        const char *cls = rtc->getMetaClass() ? rtc->getMetaClass()->getClassName() : nullptr;
        if (!cls || strcmp(cls, fRtcClass)) {
            snprintf(why, whySize, "service class %s is not %s", cls ? cls : "?", fRtcClass);
            break;
        }
        IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, rtc->getProvider());
        if (!dev) {
            snprintf(why, whySize, "%s provider is not an ACPI device", fRtcClass);
            break;
        }
        IODeviceMemory *mem = dev->getDeviceMemoryWithIndex(0);
        if (!mem || mem->getPhysicalAddress() != fRtcIndexPort || mem->getLength() < 2) {
            snprintf(why, whySize, "RTC device ports are not 0x%x", fRtcIndexPort);
            break;
        }

        // Private fields of AppleRTC. The lock is used only when the two
        // neighbouring fields hold what this build is known to keep there.
        const UInt8  *obj = reinterpret_cast<const UInt8 *>(rtc);
        IOService    *fieldDev = *reinterpret_cast<IOService *const *>(obj + fRtcProviderOffset);
        UInt32        fieldPort = *reinterpret_cast<const UInt32 *>(obj + fRtcPortOffset);
        IOSimpleLock *lock = *reinterpret_cast<IOSimpleLock *const *>(obj + fRtcLockOffset);
        if (fieldDev != dev || fieldPort != fRtcIndexPort) {
            snprintf(why, whySize, "%s layout differs (+0x%x=%p, +0x%x=0x%x)", fRtcClass,
                     fRtcProviderOffset, fieldDev, fRtcPortOffset, fieldPort);
            break;
        }
        if ((uintptr_t)lock < 0xffffff8000000000ULL) {
            snprintf(why, whySize, "%s lock at +0x%x is %p", fRtcClass, fRtcLockOffset, lock);
            break;
        }

        const UInt16 port = (UInt16)fRtcIndexPort;
        for (unsigned attempt = 0; attempt < 20 && !ok; attempt++) {
            IOInterruptState is = IOSimpleLockLockDisableInterrupt(lock);
            UInt8 regA = cmosRead(dev, port, 0x0A);
            if (!(regA & 0x80)) {
                for (UInt8 i = 0; i <= 0x0B; i++) {
                    regs[i] = cmosRead(dev, port, i);
                }
                regs[0x0C] = 0;
                regs[0x0D] = cmosRead(dev, port, 0x0D);
                ok = true;
            }
            IOSimpleLockUnlockEnableInterrupt(lock, is);
            if (!ok) {
                IOSleep(1);
            }
        }
        if (!ok) {
            snprintf(why, whySize, "update in progress (UIP) on 20 attempts");
        }
    } while (false);

    rtc->release();
    return ok;
}

void UltraProbe::dumpRtc(const char *when, IOService *rtc)
{
    UInt8 r[kRtcRegs];
    char  why[112] = "";
    char  line[288];
    if (!readRtc(rtc, r, why, sizeof(why))) {
        snprintf(line, sizeof(line), "UP: c%u %s rtc not read: %s", fCycle, when, why);
        record(line);
        return;
    }
    clock_sec_t  secs = 0;
    clock_usec_t usecs = 0;
    clock_get_calendar_microtime(&secs, &usecs);

    // Register B: bit 7 SET, 6 PIE, 5 AIE, 4 UIE, 3 SQWE, 2 DM (1 = binary),
    // 1 24/12 (1 = 24-hour), 0 DSE. Register D bit 7 VRT, bits 5:0 date alarm.
    const UInt8 regB = r[0x0B], regD = r[0x0D];
    const bool  bcd = !(regB & 0x04);
    const bool  h24 = (regB & 0x02) != 0;
    snprintf(line, sizeof(line),
             "UP: c%u %s rtc sec=%02x/%02x min=%02x/%02x hour=%02x/%02x wday=%02x day=%02x mon=%02x year=%02x"
             " A=%02x B=%02x D=%02x (%s %s%s%s%s%s%s%s%s)",
             fCycle, when, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9],
             r[0x0A], regB, regD, h24 ? "24h" : "12h", bcd ? "bcd" : "bin",
             (regB & 0x80) ? " SET" : "", (regB & 0x40) ? " PIE" : "", (regB & 0x20) ? " AIE" : "",
             (regB & 0x10) ? " UIE" : "", (regB & 0x08) ? " SQWE" : "", (regB & 0x01) ? " DSE" : "",
             (regD & 0x80) ? " VRT" : " no-VRT");
    record(line);

    int64_t  sy;
    unsigned sm, sd;
    civilFromDays((int64_t)(secs / 86400), &sy, &sm, &sd);
    const unsigned sod = (unsigned)(secs % 86400);

    unsigned sec = 0, min = 0, hour = 0, day = 0, mon = 0, year = 0;
    UInt8    hourRaw = r[4];
    bool     pm = false;
    if (!h24) {
        pm = (hourRaw & 0x80) != 0;
        hourRaw &= 0x7F;
    }
    bool valid = decodeRtcField(r[0], bcd, &sec) && decodeRtcField(r[2], bcd, &min) &&
                 decodeRtcField(hourRaw, bcd, &hour) && decodeRtcField(r[7], bcd, &day) &&
                 decodeRtcField(r[8], bcd, &mon) && decodeRtcField(r[9], bcd, &year);
    if (valid && !h24) {
        valid = hour >= 1 && hour <= 12;
        hour = (hour % 12) + (pm ? 12 : 0);
    }
    valid = valid && sec < 60 && min < 60 && hour < 24 && day >= 1 && day <= 31 && mon >= 1 && mon <= 12;

    if (valid) {
        int64_t rtcSecs = daysFromCivil(2000 + (int64_t)year, mon, day) * 86400 +
                          hour * 3600 + min * 60 + sec;
        int64_t diff = rtcSecs - (int64_t)secs;
        snprintf(line, sizeof(line),
                 "UP: c%u %s rtc time %04u-%02u-%02u %02u:%02u:%02u (as %s) sys %04lld-%02u-%02u %02u:%02u:%02uZ diff %c%llds",
                 fCycle, when, 2000 + year, mon, day, hour, min, sec, h24 ? "24h" : "12h",
                 (long long)sy, sm, sd, sod / 3600, (sod / 60) % 60, sod % 60,
                 diff < 0 ? '-' : '+', (long long)(diff < 0 ? -diff : diff));
    } else {
        snprintf(line, sizeof(line),
                 "UP: c%u %s rtc time not valid as %s %s; sys %04lld-%02u-%02u %02u:%02u:%02uZ",
                 fCycle, when, h24 ? "24h" : "12h", bcd ? "bcd" : "bin",
                 (long long)sy, sm, sd, sod / 3600, (sod / 60) % 60, sod % 60);
    }
    record(line);
}

void UltraProbe::dumpPci(const char *when)
{
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    OSIterator   *iter = match ? IOService::getMatchingServices(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (!iter) {
        return;
    }
    OSObject *obj;
    while ((obj = iter->getNextObject())) {
        IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, obj);
        if (!dev || dev->isInactive()) {
            continue;
        }
        UInt32 ids = dev->configRead32((UInt8)0);
        if (ids == 0xFFFFFFFF || ids == 0) {
            continue;
        }

        UInt16 pmcs = 0;
        UInt8  pmOff = 0;
        if (dev->findPCICapability(kIOPCIPowerManagementCapability, &pmOff) && pmOff) {
            pmcs = dev->configRead16((UInt8)(pmOff + 4));
        }

        UInt8  exOff = 0;
        bool   rootPort = false;
        UInt32 rootStatus = 0;
        UInt16 rootControl = 0;
        if (dev->findPCICapability(kIOPCIPCIExpressCapability, &exOff) && exOff) {
            UInt16 exCaps = dev->configRead16((UInt8)(exOff + 2));
            rootPort = ((exCaps >> 4) & 0xF) == 4;
            if (rootPort) {
                rootControl = dev->configRead16((UInt8)(exOff + 0x1C));
                rootStatus  = dev->configRead32((UInt8)(exOff + 0x20));
            }
        }

        bool pmeFlag = (pmcs & 0x8100) != 0;               // PME_Status or PME_En
        bool rootPme = rootPort && (rootStatus & 0x30000);  // PME Status or PME Pending
        if (!pmeFlag && !rootPme) {
            continue;
        }

        char line[224];
        int  pos = snprintf(line, sizeof(line), "UP: c%u %s pci %02x:%02x.%x %04x:%04x %s pmcs=%04x%s%s",
                            fCycle, when,
                            dev->getBusNumber(), dev->getDeviceNumber(), dev->getFunctionNumber(),
                            ids & 0xFFFF, ids >> 16,
                            dev->getName() ? dev->getName() : "?",
                            pmcs,
                            (pmcs & 0x8000) ? " PME_Status" : "",
                            (pmcs & 0x0100) ? " PME_En" : "");
        if (rootPort && pos > 0 && pos < (int)sizeof(line)) {
            // Root Status: bits 15:0 PME Requester ID, bit 16 PME Status, bit 17 PME Pending.
            snprintf(line + pos, sizeof(line) - (size_t)pos, " root-ctl=%04x root-sts=%08x req=%02x:%02x.%x",
                     rootControl, rootStatus,
                     (rootStatus >> 8) & 0xFF, (rootStatus >> 3) & 0x1F, rootStatus & 0x7);
        }
        record(line);
    }
    iter->release();
}

void UltraProbe::scanBuses(const char *when)
{
    char line[160];
    for (unsigned b = 0; b < fScanBusCount; b++) {
        UInt8        bus = fScanBuses[b];
        IOPCIDevice *gw = findPciOnBus(bus);
        if (!gw) {
            snprintf(line, sizeof(line), "UP: c%u %s scan bus %02x: no IOPCIDevice on it", fCycle, when, bus);
            record(line);
            continue;
        }
        unsigned present = 0, flagged = 0;
        for (UInt8 devNum = 0; devNum < 32; devNum++) {
            for (UInt8 fn = 0; fn < 8; fn++) {
                IOPCIAddressSpace space;
                space.bits = 0;
                space.s.busNum = bus;
                space.s.deviceNum = devNum & 0x1F;
                space.s.functionNum = fn & 0x7;
                UInt32 ids = gw->configRead32(space, 0x00);
                if (ids == 0xFFFFFFFF || ids == 0 || (ids & 0xFFFF) == 0xFFFF) {
                    if (fn == 0) {
                        break;
                    }
                    continue;
                }
                present++;
                UInt8  header = gw->configRead8(space, 0x0E);
                UInt16 status = gw->configRead16(space, 0x06);
                UInt16 pmcs = 0;
                bool   hasPm = false;
                if (status & 0x10) {    // capability list present
                    UInt8 ptr = gw->configRead8(space, 0x34) & 0xFC;
                    for (unsigned guard = 0; ptr >= 0x40 && guard < 48; guard++) {
                        UInt16 cap = gw->configRead16(space, ptr);
                        if ((cap & 0xFF) == kIOPCIPowerManagementCapability) {
                            pmcs = gw->configRead16(space, (UInt8)(ptr + 4));
                            hasPm = true;
                            break;
                        }
                        ptr = (UInt8)((cap >> 8) & 0xFC);
                    }
                }
                if (hasPm && (pmcs & 0x8100)) {
                    flagged++;
                    snprintf(line, sizeof(line),
                             "UP: c%u %s scan %02x:%02x.%x %04x:%04x class=%06x pmcs=%04x%s%s",
                             fCycle, when, bus, devNum, fn, ids & 0xFFFF, ids >> 16,
                             gw->configRead32(space, 0x08) >> 8, pmcs,
                             (pmcs & 0x8000) ? " PME_Status" : "",
                             (pmcs & 0x0100) ? " PME_En" : "");
                    record(line);
                }
                if (fn == 0 && !(header & 0x80)) {
                    break;  // single-function device
                }
            }
        }
        snprintf(line, sizeof(line), "UP: c%u %s scan bus %02x: %u functions, %u with PME flags",
                 fCycle, when, bus, present, flagged);
        record(line);
        gw->release();
    }
}

// Snapshots stored by SSDT-UltraSleep-Debug in \_SB.PRR2 (layout WSPV = 3).
static const char *const kPtsNames[] = {
    "PTSN", "PCHB", "PA00", "PA10", "PA11", "PA12", "PAS0", "PB00", "PB10", "PB11", "PB12", "PBS0",
    "PC00", "PC10", "PCS0", "PCE0", "PCE1", "PCES"
};
static const char *const kWakNames[] = {
    "WAKN", "WAP1", "WA00", "WA10", "WA11", "WA12", "WAS0"
};

static void appendNames(IOACPIPlatformDevice *dev, char *line, size_t size, int pos,
                        const char *const *names, unsigned count)
{
    for (unsigned i = 0; i < count && pos > 0 && pos < (int)size; i++) {
        UInt32   value = 0;
        IOReturn ret = dev->evaluateInteger(names[i], &value);
        if (ret == kIOReturnSuccess) {
            pos += snprintf(line + pos, size - (size_t)pos, " %s=%x", names[i], value);
        } else {
            pos += snprintf(line + pos, size - (size_t)pos, " %s=err%x", names[i], ret);
        }
    }
}

void UltraProbe::dumpAcpiSnapshots(const char *when)
{
    IOACPIPlatformDevice *prr2 = findAcpiDevice("PRR2");
    if (!prr2) {
        return;
    }
    UInt32 layout = 0;
    if (prr2->evaluateInteger("WSPV", &layout) != kIOReturnSuccess || layout != 3) {
        prr2->release();
        return;     // SSDT-UltraSleep-Debug not loaded
    }
    char line[288];
    int  pos = snprintf(line, sizeof(line), "UP: c%u %s PTS", fCycle, when);
    appendNames(prr2, line, sizeof(line), pos, kPtsNames, sizeof(kPtsNames) / sizeof(kPtsNames[0]));
    record(line);

    pos = snprintf(line, sizeof(line), "UP: c%u %s WAK", fCycle, when);
    appendNames(prr2, line, sizeof(line), pos, kWakNames, sizeof(kWakNames) / sizeof(kWakNames[0]));
    record(line);
    prr2->release();
}

// Walks the whole ACPI plane: most ACPI nodes (XHCI, PXSX) are not registered
// services and a service match would miss them.
void UltraProbe::dumpWakeTypes(const char *when)
{
    char line[288];
    int  pos = snprintf(line, sizeof(line), "UP: c%u %s typed:", fCycle, when);

    IORegistryIterator *iter = IORegistryIterator::iterateOver(gIOACPIPlane, kIORegistryIterateRecursively);
    if (iter) {
        IORegistryEntry *obj;
        while ((obj = iter->getNextObject())) {
            IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, obj);
            UInt32 type = 0, gpe = 0xFFFF;
            if (!dev || !copyNumber(dev, "acpi-wake-type", &type)) {
                continue;
            }
            copyNumber(dev, "acpi-wake-gpe", &gpe);
            IORegistryEntry *parent = dev->getParentEntry(gIOACPIPlane);
            if (pos > 0 && pos < (int)sizeof(line)) {
                pos += snprintf(line + pos, sizeof(line) - (size_t)pos, " %s.%s(gpe %x)=%u",
                                parent && parent->getName() ? parent->getName() : "?",
                                dev->getName() ? dev->getName() : "?", gpe, type);
            }
        }
        iter->release();
    }
    record(line);

    IOPMrootDomain *root = getPMRootDomain();
    if (root) {
        OSObject *wto = root->copyProperty("Wake Type");
        OSObject *wro = root->copyProperty("Wake Reason");
        OSString *wt = OSDynamicCast(OSString, wto);
        OSString *wr = OSDynamicCast(OSString, wro);
        snprintf(line, sizeof(line), "UP: c%u %s root Wake Type=\"%s\" Wake Reason=\"%.60s\"", fCycle, when,
                 wt ? wt->getCStringNoCopy() : "", wr ? wr->getCStringNoCopy() : "");
        OSSafeReleaseNULL(wto);
        OSSafeReleaseNULL(wro);
        record(line);
    }
}

// ---------------------------------------------------------------------------
// History

void UltraProbe::record(const char *line)
{
    IOLog("%s\n", line);
    if (!fHistory || !fLock) {
        return;
    }
    OSString *s = OSString::withCString(line);
    if (!s) {
        return;
    }
    IOLockLock(fLock);
    fHistory->setObject(s);
    while (fHistory->getCount() > kHistoryMax) {
        fHistory->removeObject(0);
    }
    IOLockUnlock(fLock);
    s->release();
}

// Publishes a copy, so a reader serializing the property never sees the
// array change under it.
void UltraProbe::publish()
{
    if (!fHistory || !fLock) {
        return;
    }
    IOLockLock(fLock);
    OSArray *copy = OSArray::withArray(fHistory);
    IOLockUnlock(fLock);
    if (copy) {
        setProperty("UltraProbeLog", copy);
        copy->release();
    }
}
