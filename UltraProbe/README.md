# UltraProbe

Diagnostics for S3 sleep/wake on Intel Core Ultra 200S (Arrow Lake-S)
desktops with a Z890 chipset; the defaults in `Info.plist` are for that
platform. UltraProbe reads registers. Its only hardware write is the CMOS
index register (port 0x70), needed to read the clock registers; see
[CMOS clock](#cmos-clock).

## When it records

| Event | Message | Line tag |
|---|---|---|
| going to sleep | `kIOMessageSystemWillSleep` | `sleep` |
| S3 resume, DarkWake | `kIOMessageSystemCapabilityChange`, DidChange, 0 → CPU without Graphics | `dark-wake` |
| full wake (screen on) | `kIOMessageSystemCapabilityChange`, DidChange, Graphics gained | `full-wake` |

`cN` in every line is the sleep number since boot. Lines that appear once:
`UP: started, …` when the kext starts, `UP: c0 boot rtc …` when AppleRTC is
published, and
`UP: PC02.ABAS = 0x8c00 (ret 0x0) used as PCH base` (or `rejected`) when the
PCH base is first read, on the first sleep.

## Reading the record

```bash
ioreg -rc UltraProbe -w0 -a | plutil -extract 0.UltraProbeLog json -o - - | python3 -c 'import json,sys; print("\n".join(json.load(sys.stdin)))'
```

The last 160 lines are kept in the `UltraProbeLog` property. The same lines
go to the kernel message buffer (`sudo dmesg | grep 'UP:'`).

## Line format

```
UP: c2 dark-wake t=1792356533.262
UP: c2 dark-wake soc@1800 PM1=0001/0520 G0S=….…. …00004800 G0E=… G1S=… G1E=…
UP: c2 dark-wake pch@8c00 PM1=0000/0400 G0S=…00002000 G0E=… G1S=00000200.… G1E=…
UP: c2 dark-wake pci 85:00.1 1002:ab28 pci1002,ab28 pmcs=8108 PME_Status PME_En
UP: c2 dark-wake scan bus 80: 17 functions, 0 with PME flags
UP: c2 dark-wake PTS PTSN=2 PCHB=8c00 PA00=2000 PA10=200 … PB00=0 …
UP: c2 dark-wake WAK WAKN=2 WAP1=1 WA00=2000 WA10=200 … WAS0=4800
UP: c2 dark-wake typed: LPCB.RTC(gpe ffff)=4 _SB.PWRB(gpe ffff)=1 RP01.PXSX(gpe 6b)=2
UP: c2 dark-wake root Wake Type="…" Wake Reason="RP01 RP09 RP09 PXSX …"
UP: c2 dark-wake rtc sec=48/51 min=25/13 hour=11/00 wday=02 day=01 mon=12 year=26 A=26 B=02 D=80 (24h bcd VRT)
UP: c2 dark-wake rtc time 2026-12-01 11:25:48 (as 24h) sys 2026-12-01 11:25:49Z diff -1s
```

| Field | Meaning |
|---|---|
| `t=` | calendar time, seconds since 1970 |
| `soc@base` / `pch@base` | PMC ACPI block: `PM1` status/enable; `G0S`/`G0E` GPE0 status/enable, four dwords (GPE 0x00-0x7F, last dword 0x60-0x7F); `G1S`/`G1E` GPE1 status/enable, three dwords |
| `pci b:d.f vid:did name` | an IOPCIDevice with `PME_Status` (bit 15) or `PME_En` (bit 8) in PMCS, or a PCIe root port with PME Status or PME Pending in Root Status; root ports also show Root Control, Root Status and the PME requester ID |
| `scan b:d.f` | the same for a function found by reading config space by address; `scan bus N:` gives the counts |
| `PTS` / `WAK` | snapshots of SSDT-UltraSleep-Debug, see its header; absent without that table |
| `typed:` | ACPI devices with `acpi-wake-type`, their parent, `acpi-wake-gpe` and the type |
| `root` | `IOPMrootDomain` `Wake Type` and the first 60 characters of `Wake Reason` |
| `rtc sec=…` | CMOS clock registers, raw: `sec`/`min`/`hour` as value/alarm (0x00/0x01, 0x02/0x03, 0x04/0x05), weekday 0x06, day 0x07, month 0x08, year 0x09, control registers `A` (0x0A, bit 7 UIP), `B` (0x0B) and `D` (0x0D, bit 7 VRT, bits 5:0 date alarm); in brackets the mode from `B`: `24h`/`12h` (bit 1), `bcd`/`bin` (bit 2), and the set bits `SET` `PIE` `AIE` `UIE` `SQWE` `DSE` |
| `rtc time` | the time the registers encode in the mode `B` gives (a 12-hour value has bit 7 of the hour as PM), the system calendar time in UTC, and the difference; macOS keeps the clock in UTC. `not valid` when a field is outside its range in that mode |

On Z890 the PCH `G1S` dwords are `S210`, `S211`, `S212` of the PchGpe SSDT
and the last PCH `G0S` dword is `S200`. `S210` bit `0x200` is the PCH XHCI.

## Settings

Personality properties in `Info.plist`:

| Key | Default | Meaning |
|---|---|---|
| `SoCACPIBase` | `0x1800` | SoC PMC ACPI I/O base (FADT PM1a event block) |
| `PCHACPIDevice` | `PC02` | ACPI device that owns the PCH base |
| `PCHBaseName` | `ABAS` | name of the base object in that device |
| `ScanBuses` | `[0x00, 0x80]` | root buses to scan by address (CPU and PCH segment) |
| `RTCDriverClass` | `AppleRTC` | class of the clock driver whose lock is used |
| `RTCIndexPort` | `0x70` | CMOS index port; data port is the next one |
| `RTCProviderOffset` | `0x90` | AppleRTC field: the RTC `IOACPIPlatformDevice` |
| `RTCPortOffset` | `0xA0` | AppleRTC field: index port (32-bit) |
| `RTCLockOffset` | `0x98` | AppleRTC field: `IOSimpleLock` held around every register access |

## CMOS clock

The clock registers are read through an index register: a write of the
register number to port 0x70, then a read of port 0x71. AppleRTC uses the same
two ports; if an index write of another driver falls between AppleRTC's index
write and its data write, AppleRTC writes its value into the other register.
UltraProbe therefore:

- uses AppleRTC's own `IOSimpleLock` and disables interrupts while it holds it,
  as every AppleRTC register access does (`rtcSafeRead`, `getCurrentDateTime`,
  `setCurrentDateTime`, `setupDateTimeAlarm`, `enableAlarm`, `disableAlarm`,
  `rtcWriteBytes` in AppleRTC 2.0.1);
- calls `ioWrite8` / `ioRead8` of the RTC `IOACPIPlatformDevice`, the calls
  AppleRTC makes (vtable slots 0x960 / 0x978), with bit 7 of the index clear;
- reads register A first and reads the other registers only when UIP
  (bit 7) is clear, otherwise unlocks, sleeps 1 ms and retries (20 times);
- does not read register C (0x0C): the read clears the alarm flag.

The lock is a private field. Its offset (`RTCLockOffset`) comes from the
disassembly of AppleRTC 2.0.1 in macOS 15.8.3 (24H241). It is used only when
the AppleRTC fields at `RTCProviderOffset` and `RTCPortOffset` hold the RTC
device and the index port that IOKit reports and the lock pointer is a kernel
address. Otherwise nothing is read and the line says
`rtc not read: … layout differs …`; after a macOS update, check the offsets
again before changing them.

## Installation

Copy `UltraProbe.kext` to `EFI/OC/Kexts/` and add a `Kernel/Add` entry
(`ExecutablePath` `Contents/MacOS/UltraProbe`). It can run together with
UltraScreenWake. For `PTS`/`WAK` lines use `SSDT-UltraSleep-Debug.aml` with the
`_WAK` → `ZWAK` patch instead of `SSDT-UltraSleep.aml`.
