# RV3032-C7

RV-3032-C7 RTC driver for ESP32-S2 and ESP32-S3 with Arduino on PlatformIO
and native ESP-IDF. Applications own the I2C bus and inject bounded transport
and timing callbacks. The core uses fixed storage.

[![CI](https://github.com/janhavelka/RV3032-C7/actions/workflows/ci.yml/badge.svg)](https://github.com/janhavelka/RV3032-C7/actions/workflows/ci.yml)

This guide covers the current checkout. The native ESP-IDF component,
shared CLI and ESYN safeguards arrived after the `v3.1.0` release.
See [Unreleased](CHANGELOG.md#unreleased) and the [documentation index](docs/README.md).

## Run the bring-up CLI

Both examples use SDA GPIO8 and SCL GPIO9 at 400 kHz. Fit external pull-ups,
connect a common ground and supply the RTC with at least 2.0 V at this speed.

**Arduino on PlatformIO.** Build from the repository root on Windows with the
first command. To run the example on a board, use the upload and monitor
commands with your port in place of `COM7`. For ESP32-S2, use `esp32s2dev`
on each line. On other hosts, use `pio` in place of `.\scripts\pio.cmd`.
[Arduino example source](https://github.com/janhavelka/RV3032-C7/blob/main/examples/01_basic_bringup_cli/main.cpp)

```powershell
.\scripts\pio.cmd run -e esp32s3dev
.\scripts\pio.cmd run -e esp32s3dev -t upload --upload-port COM7
.\scripts\pio.cmd device monitor -e esp32s3dev --port COM7
```

**Native ESP-IDF.** Build `examples/esp_idf/basic` with ESP-IDF 6.0.1.
Use the board's native USB connector. ESP32-S2 uses USB CDC and ESP32-S3
uses USB Serial/JTAG. The example includes build, flash and monitor commands
for both targets. [Native example instructions](https://github.com/janhavelka/RV3032-C7/blob/main/examples/esp_idf/basic/README.md)

At the `> ` prompt, use `help` to list commands, `version` to identify the
build and `probe` to check communication at address `0x51`. Then use
`validity` to inspect the clock flags and `time` to read the calendar. Wait
for the next prompt before typing another command. Both shells discard input
received while a job is pending.

For your own application, see the [integration sketch](#integration-sketch)
for the callback and polling pattern. The [ESP-IDF integration guide](docs/IDF_PORT.md)
covers adding the root component as a local dependency.

## Design contract

- `begin()` validates and binds callbacks with exactly zero device I/O.
- `probe()` is one raw Status-register communication check at address `0x51`.
  It proves only that transaction's address response, not chip identity.
- `end()` always abandons local queued/active work with zero I/O. It cannot
  undo an already-issued silicon write. Abandoned persistent cleanup retains
  `persistentAccessStateUnproven` across rebinding; explicitly run
  `startPersistentAccessStateRecoveryJob()` with the application's intended C0
  and inspect its restoration evidence before further persistence.
- A driver object cannot be copied or moved because it owns live cooperative
  state and a borrowed transport binding.
- `recover()` is one tracked read-only health re-probe; physical bus recovery
  and retry policy remain application-owned.
- `OFFLINE` is an observational health label and never suppresses the next
  valid requested operation.
- Single-transfer calendar helpers remain available. Composite calendar,
  timer, control, RAM, and persistent work is cooperative through
  `start...Job()` plus `pollJob()` or `pollEeprom()`.
- One counted instruction is one library transport callback. Budgets `0`, `1`,
  and larger bounded values are honored.
- `ensurePrimaryCellConfiguration()` is the sole synchronous multi-callback
  exception. It is explicit, once per begin/end lifecycle, deadline-bounded,
  and uses an injected yielding wait callback.
- No operation performs application bus recovery or blindly retries a possibly
  mutating transfer.
- Transport callbacks are synchronous and borrow buffers only for the call.
  Timed cooperative work with `nowMs` records callback overruns as
  `I2C_TIMEOUT` in health. Some writes can still be reconciled by readback.
  Without a clock hook, timed work charges each callback its full timeout.
  Single-transfer helpers and `probe()` rely on the adapter for timeout detection.

## Memory model

The chip has several different storage classes:

| Range | Storage | Access |
| --- | --- | --- |
| `0x00..0x2D` | Direct calendar, alarm, timer, status, control, temperature, and timestamp registers | Typed operations or restricted raw access |
| `0x2E..0x38` | Reserved/unimplemented direct-register gap | Denied |
| `0x39..0x3C` | Write-only password registers | Unsupported and denied |
| `0x3D..0x3F` | EEPROM address/data/command staging registers | Driver-internal protocol only |
| `0x40..0x4F` | 16-byte volatile user RAM | Typed RAM operations |
| `0xC0..0xC5` | Supported active configuration mirrors and EEPROM | Typed active operations; indirect durable proof |
| `0xC6..0xCA` | Vendor password mirrors and EEPROM | Silicon reference only; library access is unsupported and denied |
| `0xCB..0xEA` | 32-byte user EEPROM | Indirect access only |

There is no FRAM. Time is maintained by the RTC counter while the backup supply
is valid; the calendar is not stored in EEPROM.

Configuration EEPROM endurance is finite: **10,000 writes at 3.0 V/25 C** and
**100 writes at 5.5 V/85 C**. Persistent mutation therefore compares first,
issues at most one write-one command per byte, and directly verifies durability.

## Integration sketch

This Arduino sketch uses the repository's example board and transport
helpers. Call `startRtc()` once from the bus owner and check its return
value. After a successful start, call `pollRtc()` once per owner loop and
handle each result. The application decides when to start a job.

```cpp
#include "examples/common/BoardConfig.h"
#include "RV3032/RV3032.h"

RV3032::RV3032 rtc;

RV3032::Status startRtc() {
  if (!board::initI2c()) {
    return RV3032::Status::Error(RV3032::Err::I2C_BUS, "Wire startup failed");
  }
  RV3032::Config cfg{};
  cfg.i2cWrite = transport::wireWrite;
  cfg.i2cWriteRead = transport::wireWriteRead;
  cfg.i2cUser = &Wire;
  cfg.nowMs = [](void*) -> uint32_t { return millis(); };
  cfg.i2cTimeoutMs = board::I2C_TIMEOUT_MS;
  cfg.enableEepromWrites = false;

  RV3032::Status st = rtc.begin(cfg);  // Binds callbacks with zero I2C.
  if (!st.ok()) return st;
  return rtc.probe();
}

RV3032::Status pollRtc() {
  const uint32_t now = millis();
  if (rtc.isOrdinaryJobBusy()) {
    uint8_t used = 0;
    return rtc.pollJob(now, 1, used);
  }
  if (rtc.isEepromPollable()) return rtc.tick(now);
  return RV3032::Status::Ok();
}
```

The example helpers live outside the library. Replace them with your own
bus initialization and callbacks when integrating into another project.
The native shell uses `i2c_master`.

Use `isOrdinaryJobBusy()` and `isEepromPollable()` to select one polling
surface per owner pass. `isJobBusy()` combines active work; `isEepromBusy()`
also includes queued persistence that may be waiting for an ordinary job.
`BUSY` can indicate the wrong poller or a guard that ended the admitted
job. In the latter case, idle `pollJob()` and `getJobStatus()` keep returning
that terminal result. Advance EEPROM only when `isEepromPollable()` is true.
While generic work owns the device, `getJobStatus()` reports `BUSY`, and completed
typed `get*JobResult()` accessors retain the ordinary job's terminal status and report.

`waitMs` is optional for ordinary cooperative use. It is required only by the
explicit synchronous primary-cell ensure operation. It must sleep/yield for at
least the requested monotonic duration rather than spin or perform I2C.

## Calendar APIs

`readTime()` performs one calendar burst. `setTime()` performs one synchronous
calendar write without readback verification or Status clearing. `readHundredths()`
provides a separate strict BCD read of register `0x00`; applications must allow
for rollover relative to a separate calendar burst. `readTime()`
strictly rejects reserved bits, invalid BCD/calendar fields, and weekday values
outside `0..6`. The RV3032 weekday is user-assigned: every value `0..6` is
accepted without requiring agreement with the date, and setters preserve the
caller's valid value. `computeWeekday()` remains available for applications
that want Gregorian weekday policy. It and the Unix/build-time conversions
return `Status`, validate the complete `2000..2099` domain, and preserve output
arguments on failure. Writing Seconds resets the hundredths
counter and the 4096 Hz through 1 Hz prescalers. These helpers do not inspect
or clear Status flags.

Choose one job at a time. To check validity before reading the calendar, use

```cpp
RV3032::Status st = rtc.startReadTimeSnapshotJob(millis());
```

To set the time and deliberately clear PORF/VLF, use

```cpp
RV3032::Status st =
    rtc.startSetTimeAndClearInvalidFlagsVerifiedJob(value, millis());
```

Only `IN_PROGRESS` means the start succeeded. Call `pollRtc()` on successive
owner passes until the job finishes. Before starting another job, retrieve
the matching result with `getReadTimeSnapshotJobResult(snapshot)` or
`getSetTimeAndClearInvalidFlagsVerifiedJobResult(report)`. Inspect the terminal
status even when the report contains useful partial evidence.

The snapshot reads Status before the calendar, returns typed `StatusFlags` from
that same first callback, and short-circuits when typed PORF or VLF is set. The
verified setter writes once, reconciles an ambiguous callback by readback,
accepts the requested value or exactly one second later, reads fresh Status,
and writes the named fixed payload `0xFC`. That payload clears PORF/VLF while
preserving UF/TF/AF/EVF that may assert between the cooperative read and write.
The report records the unavoidable THF/TLF clearing, and the job verifies final
Status/calendar state. Larger polling budgets refresh elapsed time between
callbacks so no later mutation starts after its cutoff.
The 200 ms snapshot and 700 ms verified-set defaults are executable across the
accepted `i2cTimeoutMs` range. A custom verified-set timeout must also retain
the public `MIN_SET_TIME_OPERATION_BUDGET_MS` post-mutation proof interval.

**Every Status-register write clears THF and TLF.** Simple flag clearers
succeed without writing when none of the requested flags is set. Otherwise,
a set THF or TLF omitted from the request causes `INVALID_PARAM` without a
write. A temperature flag that asserts after the guard read can still be lost.
The verified calendar setter deliberately clears PORF/VLF and records
pre-clear THF/TLF in `VerifiedTimeSetReport`.

## Persistent APIs

Explicit reads work even when generic writes are disabled:

```cpp
const uint32_t now = millis();
RV3032::Status st = rtc.startReadConfigurationEepromJob(
    RV3032::ConfigurationEepromRegister::PMU, now);
if (!st.inProgress()) handleRtcJobAdmissionFailure(st);
```

After that job is terminal, a separate user-EEPROM read may be admitted:

```cpp
const uint32_t now = millis();
RV3032::Status st = rtc.startReadUserEepromJob(offset, length, now);
if (!st.inProgress()) handleRtcJobAdmissionFailure(st);
```

User EEPROM writes require `Config::enableEepromWrites=true`:

```cpp
const uint32_t now = millis();
RV3032::Status st = rtc.startWriteUserEepromJob(offset, data, length, now);
if (!st.inProgress()) handleRtcJobAdmissionFailure(st);
```

Public user EEPROM offsets are `0..31`; each job is limited to 16 bytes. Write
authority is deliberately limited to configuration C0..C5 and typed user
EEPROM CB..EA; it never authorizes password registers. Password protection must
be disabled for supported operation. A module protected by other firmware is
unsupported and requires out-of-band service. A successful write callback
alone cannot prove a change on the chip. Only operations that explicitly
verify readback provide that evidence. The library copies write input into
fixed storage at admission.
Reads use an adaptive two-read staging proof, and a failed multi-byte read
reports only the number of bytes positively proven. Each changed byte is
written with at most one `0x21` write-one attempt, reconciled after ambiguous
callback failure, and directly read back. Generic persistence never uses
update-all `0x11` or
refresh-all `0x12`.

Configuration setters can update active mirrors while persistence is disabled.
When enabled, supported setters queue fixed-capacity durable updates. While the
EEPROM engine is idle, another persistence-producing setter may run even when
entries are queued; unrelated jobs remain blocked. Capacity is checked before
active mutation, and an exact request coalesces only with the newest pending
value for that address, preserving FIFO final-state intent. The application
advances durable work with `Status tick(uint32_t nowMs)` or `pollEeprom()`.
`tick()` uses a budget of one callback. A wait can consume none. It returns
a precondition error, progress, an item failure or the cached batch result.
READ_ONE and WRITE_ONE waits start after command callback completion. The
generic `eepromTimeoutMs` window begins after the driver's 10 ms WRITE_ONE
settle. Successful cleanup verifies the intended active mirror and clears
EERD while preserving the other implemented Control 1 bits.

Direct EEPROM read/write budgets include the two READ_ONE waits before the
cleanup cutoff. Without `nowMs`, admission also budgets all first-byte
callbacks conservatively. For example, `i2cTimeoutMs=5` and
`eepromTimeoutMs=100` require at least 298/518 ms for a read/write with a clock
hook, or 398/648 ms without one. Allow extra time for slow callbacks, additional
bytes, initial EEbusy, and scheduling gaps; see the public API for the formulas.
The direct-read default is 4000 ms and the direct-write default is 6000 ms.
Queued items use at least 4000 ms, extended when necessary to cover the
configured first-byte callback bound, initial ready wait, and post-write
proof/cleanup reserve. At the maximum supported timeout settings, that bound
is 5323 ms per queued item. Caller scheduling gaps still consume these budgets.

Forward-operation and access-state-cleanup evidence are separate. Typed read
and write reports retain `operationStatus`, `cleanupStatus`, durable proof, and
exact partial byte counts independently. A cleanup failure cannot erase proof
already established by direct persistent readback. Generic batch diagnostics
expose the same two first-cause statuses in `SettingsSnapshot`; a new batch,
`begin()`, or `end()` resets them.

Ordinary item failures are returned at the item boundary. Later items can
still run, and the first error remains visible in the batch result. Reaching
the whole-item deadline cancels **all remaining items**, even during the
final settle after access was verified. Expiry alone reports `TIMEOUT`.

Unproven C0 or Control 1 cleanup cancels the queue, reports
`EEPROM_CLEANUP_FAILED` and sets `persistentAccessStateUnproven` in
`SettingsSnapshot`. To resume persistence, run
`startPersistentAccessStateRecoveryJob()` with the intended C0 and check its
proof. The same latch blocks primary-cell ensure before I/O and is set if
ensure cannot prove cleanup.
The latch survives `end()`/`begin()` on the same driver object, including
abandoned active cleanup and callback rebinding. Recovery remains available
with generic writes disabled; `begin()` always validates its EEPROM timeout.
An EEbusy read failure or timeout is retained as the recovery operation error
while bounded direct C0/EERD restoration still proceeds.

A verified [primary-cell safety hold](#primary-cell-configuration) also blocks
ordinary EEPROM access with `EEPROM_CLEANUP_FAILED`. The hold alone allows a
later ensure without recovery. If cleanup is unproven, recovery still comes first.

The generic queue status/count/depth surfaces do not describe explicit typed
persistent jobs. Those jobs use `isOrdinaryJobBusy()`, `pollJob()`, and their
typed result getters. Legacy `isJobBusy()` remains a combined active-work
predicate, while `getJobStatus()` reports `BUSY` when active generic EEPROM
work owns the separate polling surface. The generic queue has separate fixed
state, so advancing it never erases or replaces the last ordinary job status
or result.

`getEepromHardwareFlags()` reads the chip's EEbusy and sticky EEF bits; these
are distinct from the library queue state returned by `isEepromBusy()`.
`clearEepromErrorFlag()` explicitly acknowledges stale EEF through a guarded
cooperative W0C operation without claiming that an earlier write was durable.

### CLKOUT factory default and persistence

The factory-delivery configuration bytes are C0=`0x00`, C2=`0x00`, and
C3=`0x00`. That selects direct output (`NCLKE=0`), XTAL mode (`OS=0`), and
FD=`00`, so CLKOUT is enabled at 32.768 kHz. HFD is also stored as zero, which
would select 8.192 kHz if HF mode were later enabled. Control 2, Clock
Interrupt Mask, and EVI Control reset to zero, so interrupt-controlled CLKOUT
and its delays are initially disabled. In VBACKUP power state the pin is LOW.

This is a delivery default, not an immutable reset policy. At power-up the chip
copies its stored configuration EEPROM into the C0..CA RAM mirrors after the
approximately 66 ms POR refresh. It also refreshes those mirrors automatically
at date increment when EERD=0. Therefore an active-only CLKOUT change can be
replaced by the next POR, automatic, or software refresh. Passive `begin()` and
one-read `probe()` do not wait for this refresh; applications that depend on a
custom persisted power-on configuration should observe EEbusy through
`getEepromHardwareFlags()` before treating the mirrors as loaded.

With `Config::enableEepromWrites=false`, all three CLKOUT setters change only
the active RAM mirrors:

- `setClkoutEnabled()` changes C0.NCLKE;
- `setClkoutFrequency()` selects XTAL mode/FD while retaining the stored HFD;
- `setClkoutConfig()` sets direct enable, OS, FD, and HFD.

With persistence enabled, `setClkoutEnabled()` queues C0 after a successful
write callback, without reading the active value back. The frequency and
full configuration jobs verify the active C0..C3 burst, including preserved
C1, before queuing C0, C2 and C3. In both cases, drive `tick()` or
`pollEeprom()` and require terminal `getEepromStatus()` success for durable
proof. Compare-before-write avoids wearing an already-equal byte.

CLKIE, CLKF, Clock Interrupt Mask (`0x14`), and CLKDE (`0x15`) are active-only
controls/evidence and are not part of C0/C2/C3 persistence. Before changing
frequency or mode, disable CLKIE and clear CLKF; the staged job otherwise
returns `BUSY` without mutation.

## Cooperative configuration evidence

Staged timer, periodic-update, backup, CLKOUT frequency and configuration,
and temperature-event jobs publish a `ConfigurationJobReport`. The CLKOUT
enable-only setter is a separate register update. The report's terminal
state is one of
`UNCHANGED`, `REQUESTED_VERIFIED`, `SAFE_DISABLED_VERIFIED`, or `UNKNOWN`.
`operationStatus` retains the first forward failure; `cleanupStatus` retains
the first safe-state or reconciliation failure. `mutationAttempted` is set
only when a requested mutating callback was dispatched. A failed, timed-out,
or otherwise ambiguous requested write is never replayed. Persistence is
queued only after the requested active state was read back and
`operationStatus` remained `OK`.

Timer preset zero is the vendor-defined non-running state. Calling
`setTimer(0, freq, false)` can restore that state exactly;
`setTimer(0, freq, true)` returns `INVALID_PARAM` before any I2C callback.

Timer, periodic-update, CLKOUT, and temperature-event failures use their own
bounded safe gates: TE=0, UIE=0, preserved PMU with NCLKE=1, and
THE/TLE/THIE/TLIE=0 respectively. Their success/worst-case callback caps are
6/9, 5/8, 5/8, and 7/10. Backup is reconciliation-only and has a 4/4 cap; it
never issues a cleanup PMU write or replays its one requested write.

Backup mode configuration is cooperative:

```cpp
const uint32_t now = millis();
RV3032::Status st = rtc.startSetBackupSwitchModeJob(
    RV3032::BackupSwitchMode::Level, now);
```

Backup modes encode Off as `00`, Direct as `01` and Level as `10`. Raw `11`
also means disabled. Admission requires at least
`4 * i2cTimeoutMs + activationMs + 1` ms and allows up to 1000 ms. The
requested mode sets the allowance (Off 0, Direct 2, Level 10 ms). The first
poll checks BSIE and ends the job with `BUSY` if set. Only a transition
from disabled to Direct or Level requires the activation wait.
The job preserves non-BSM PMU bits, checks optional C0 queue capacity before
mutation, writes at most once, reconciles by exact implemented-bit readback,
and cannot report terminal success before the activation not-before boundary.
The safe default rejects a change to Direct/Level if the observed TCM field is
nonzero. Re-requesting the current mode succeeds without an active PMU write.
Boards with a compatible rechargeable source must state that intent explicitly
with `startSetBackupSwitchModeJobWithChargePolicy(...,
BackupChargePolicy::ALLOW_BACKUP_CHARGING)`; this may energize charging.
The same safe default applies to `setTrickleChargeMode(nonzero)` when BSM is
already Direct/Level. Use `setTrickleChargeModeWithChargePolicy()` for the
corresponding explicit rechargeable-source assertion, so charging cannot be
enabled accidentally through the inverse update.
Register proof does not prove physical retention, backup voltage/topology
safety, or electrical timing on a real board.

Periodic UIE is update-event enable, not merely interrupt enable. UIE=0
suppresses both new UF generation and the INT event; there is no UF-polling-only
mode. Configuration does not implicitly clear a pre-existing UF.

Live reconfiguration uses explicit quiescence guards. The caller sequence is:

```text
disable interrupt -> consume/clear flag if appropriate -> configure -> enable
```

Timer requires TIE=0, alarm updates require AIE=0 and backup requires BSIE=0.
Edge, debounce, overwrite, explicit synchronization and EVI timestamp reset
require EIE=0. CLKOUT stop delay (CLKDE) accepts either EIE value. A set
interrupt guard ends the job with `BUSY` even for a matching field.

Under VDD, EIE=0 still allows capture and consumption of the ESYN one-shot.
After the applicable interrupt guard passes, an armed ESYN makes an edge,
debounce or CLKDE change finish with `BUSY` and a matching request with
`OK`, both without writing. Let the event consume the arm or explicitly
cancel it with `setEventSynchronizationEnabled(false)` when appropriate.
Submit a fresh change, then arm last before restoring EIE.

## Primary-cell configuration

Battery chemistry is application policy. The library never provisions from
`begin()`, `probe()`, `recover()`, `tick()`, a setter, or a calendar job.

An authorized application may explicitly call:

```cpp
RV3032::PrimaryCellConfigurationReport report{};
RV3032::Status st = rtc.ensurePrimaryCellConfiguration(report);
```

This operation requires single-attempt transport callbacks plus `nowMs` and
`waitMs`. It rejects active cooperative work without consuming its lifecycle
attempt, and rejects an unproven persistent-access latch until explicit
recovery succeeds. Its callbacks use the separate
`primaryCellI2cTimeoutMs` (1..5 ms),
not `i2cTimeoutMs`. It directly reads persistent C0 before deciding and uses
the exact target:

```text
(persistentC0 & 0x4C) | 0x20
```

This preserves NCLKE and TCR, clears reserved bit 7 and TCM, and selects level
switching. Correct state causes zero write-one commands. Incorrect state causes
at most one C0 write-one, followed by busy/EEF checks and a second direct
persistent read. Trusted cleanup restores active target state, clears EERD, and
honors the 10 ms level-switch settle.

If ensure cannot verify the stored C0, it tries to disable switchover and
charging (`BSM=00`, `TCM=00`) and hold automatic refresh off (`EERD=1`).
The same object remembers this safety hold across `end()`/`begin()`. It refuses
user and configuration EEPROM reads, user EEPROM writes and setters that
request persistence. It returns `EEPROM_CLEANUP_FAILED` before I/O.
Active-only setters still work with `enableEepromWrites=false`.

Prefer another ensure in a later lifecycle. It releases the hold once it
proves the stored target and verifies cleanup, even if activation then times
out. `startPersistentAccessStateRecoveryJob()` can also release the hold.
It clears EERD, so the next eligible refresh loads the stored C0 that ensure
could not verify. Run ensure soon after recovery.

A chip power-on reset clears the hardware hold. A new driver object, for
example after a host restart, cannot recognize a previous hold. Its first
ordinary EEPROM access clears EERD during normal cleanup. Run ensure before
any other persistent access on a primary-cell system.

The terminal report exposes semantic evidence without requiring raw C0
interpretation. `persistentTargetVerified` is set at the direct persistent
read proving the derived target; `activeTargetVerified` is set only after the
active C0 target is read back. Both remain true if a later Control 1 cleanup or
settle step fails. A verified safe BSM00/TCM00 failure hold is deliberately not
reported as active-target proof. `cleanupVerified` remains the separate
terminal cleanup result.

The caller must prove the electrical preconditions; the library cannot measure
them. Keep VDD stable and at least 1.6 V through any EEPROM write and busy-clear
phase. A 400 kHz bus requires VDD at least 2.0 V. Before enabling level
switching, keep VDD safely above the vendor's maximum 2.2 V LSM threshold
through activation and the complete measured 10 ms settle, and verify the
board's backup/backfeed topology. Do not deploy a module after a failed ensure
until an explicit ensure in a later complete lifecycle succeeds.

Application-manual page 141 shows `TCR=00` in black as the unchanged delivery
value and `TCM=00` in red as the primary-cell safety setting. Charging is
disabled by TCM, so this helper preserves an existing inactive TCR selection
instead of resetting it.

The call is allowed once per successful begin/end lifecycle. A second call
returns `PRIMARY_CELL_ALREADY_ATTEMPTED` with zero callbacks. A later explicit
attempt requires `end()` followed by a new successful `begin()` and always
re-reads actual chip state.

Both examples leave generic EEPROM writes disabled. To request the separate
primary-cell operation after verifying the electrical prerequisites, enter
the exact command below.

```text
primary-cell ensure CONFIRM-PRIMARY-CELL
```

## Capability coverage

Typed APIs cover calendar/hundredths/Unix conversion, alarm/AIE/AF, countdown timer/TIE/TF,
periodic update/UIE/UF, event input/EIE/EVF/timestamps, temperature thresholds
and events, coherent two-sample temperature reads and THF/TLF handling,
complete XTAL/HF CLKOUT configuration and typed CLKF read/clear, signed offset
calibration plus PORIE/VLIE, independent BSM/TCM/TCR, BSIE/BSF,
STOP/ESYN/CLKDE/GP bits, hardware EEbusy/EEF, Status/reset/validity,
user RAM, supported configuration/user EEPROM, and passive
health diagnostics.

`setAlarmTime()` with date 0 enables date comparison against an impossible
date, so AF never sets. Disabling all three comparisons gives an event every
minute. For CLKOUT frequency and full configuration changes, interrupt-driven
output must be disabled and inactive. The job stops direct output before
changing FD/HFD/OS. Temperature event configuration disables detection
while replacing independent signed thresholds. The offset API uses the exact 0.238418579 ppm nominal step,
and CLKOUT register values above 52 MHz are exposed but are outside the vendor's
guaranteed electrical-characteristic range.

Unless an API explicitly says it queues C0..C5 generic persistence, mutations
of calendar/alarm/timer/control/Status/EVI/timestamps/thresholds/GP/user RAM are
active-only. The application decides whether and when persistent configuration
is written and must advance that opt-in work through `tick()`/`pollEeprom()`.

Raw diagnostics are intentionally narrow. Reads are limited to documented
direct ranges. Writes are limited to temperature thresholds and volatile user
RAM; they cannot reach calendar, alarm, timer, Status/control, unsupported password, EEPROM
staging/command, indirect EEPROM, read-only, or reserved registers. Use typed
methods for side-effecting features.

### Support boundaries and known gaps

| Capability | Current boundary |
|---|---|
| Password management | Password ranges are denied. An already protected device requires out-of-band service. |
| Native ESP-IDF package | `library.json` lists `espidf` because the package includes the component and native example. The component declares ESP-IDF >=6.0.1 for S2/S3. CI uses `idf.py` 6.0.1. PlatformIO `framework = espidf` builds are untested. [Integration guide](docs/IDF_PORT.md) |
| Dates and civil-time policy | Calendar and Unix conversions cover 2000..2099. The application owns timezone, DST, and clock synchronization policy. |
| Atomic multi-byte EEPROM updates | Jobs process at most 16 bytes and report verified partial progress. Applications needing an atomic record must supply their own storage format and commit policy. |
| Bus and interrupt ownership | The application owns serialization, GPIO interrupt handling, scheduling, bus recovery, and permitted read retry. The library supplies typed operations and observable results. |

## Status and health

All fallible APIs return:

```cpp
struct Status {
  Err code;
  int32_t detail;
  const char* msg; // static storage only
};
```

No exceptions are used. Transport success/failure is recorded per tracked
transport callback inside the tracked wrappers. Validation, precondition
failures, and raw `probe()` do not change health counters. `READY` after
`begin()` means callbacks are bound; it
is observational health, not address response or presence evidence. A
successful raw `probe()` proves only communication for that one address-`0x51`
Status read. It does not prove RV3032 identity. `recover()` and `lastError()`
map the same address NACK to `DEVICE_NOT_FOUND`. Success/failure counters reset
on each successful `begin()`/`end()` lifecycle, are ordinary `uint32_t` values,
and wrap from `UINT32_MAX` to zero.

## Wire example adapter

`examples/common/I2cTransport.h` shares one deadline across the Wire phases
and restores the application's previous timeout. It declines to start a
transaction with 1 ms or less remaining. On Arduino-ESP32 3.3.11, a blocking
call can return late. The adapter reports `I2C_TIMEOUT` when the deadline
expires. If staging fails, it flushes the payload and ends the transaction
to release the Wire mutex, using a 1 ms release timeout if already expired.
It never replays the payload. Serialize the bus and keep the mutex uncontended.

Wire discards the underlying error on zero or partial reads. The adapter
returns `I2C_ERROR` with the received byte count when still within budget.
Only an explicit address NACK maps to `DEVICE_NOT_FOUND` in `probe()` and `recover()`.

The example's `initWire()` is startup-only, before Wire owns the pins. It uses
open-drain bus-clear pulses and one bounded SCL-wait budget, and fails if either
line remains LOW. Runtime recovery must first detach the existing bus owner;
the supplied CLI never calls this startup helper from a runtime command.

## Native ESP-IDF example adapter

The adapter makes one synchronous SDK transfer per dispatched callback. It
measures the complete call and reports `I2C_TIMEOUT` at or after the deadline.
A stalled SDK call can return late. The integration guide covers the timeout
ranges, error mapping and SDK-internal bus recovery. [ESP-IDF integration](docs/IDF_PORT.md)

## CLI ownership

Each shell supplies console, clock, scanner and platform-version callbacks.
The shared engine in `examples/common/Rv3032Cli.cpp` validates the full
command before dispatch and advances pending cooperative work with at most
one callback per poll. This budget does not cover synchronous commands such
as scanning the bus or explicit primary-cell provisioning. The engine reports
the result after the ordinary job and any queued persistence finish. It
prints one diagnostic if work is still pending after 15 seconds. It drains
busy-time input in batches of up to 256 bytes per pass. This includes queued
commands and partial lines received during the final callback.
[Ownership and polling contracts](docs/ARCHITECTURE.md)

## Repository and examples

| Location | Contents |
|---|---|
| `include/RV3032/`, `src/` | Public headers and portable driver. The root `CMakeLists.txt` and `idf_component.yml` expose the driver as an ESP-IDF component. |
| `examples/01_basic_bringup_cli/`, `examples/esp_idf/basic/` | Arduino and native ESP-IDF shells. Each owns its console and I2C bus. |
| `examples/common/` | Shared `Rv3032Cli` engine and `CommandHandler.h` parsers. Arduino uses `BoardConfig.h`, `I2cScanner.h` and `I2cTransport.h`. |
| `test/`, `tools/` | Host suites, on-device harnesses, contract checkers and the HIL runner. |

## Verification

The Arduino environments pin PIOArduino `55.03.311` (Arduino-ESP32 `3.3.11`,
ESP-IDF `5.5.5`). The ESP32-S3 environments use the built-in
`esp32-s3-devkitc1-n16r8` definition for 16 MB QIO flash and 8 MB octal PSRAM.
Select upload and monitor ports on the command line; machine-local COM ports
are intentionally not committed.

On Windows hosts with legacy path limits enabled, the first 3.3.11 framework
installation can exceed `MAX_PATH` while unpacking bundled headers. Enable
Windows long-path support or temporarily set `PLATFORMIO_CACHE_DIR` to a short,
writable path for the PlatformIO install/build command.

CI runs host tests, all four Arduino builds, static checks and Doxygen. It
also compiles and links the native CLI for both targets from the checkout
and again from the validated PlatformIO archive. Physical validation of the
native example is pending, including console I/O, hardware-in-the-loop (HIL)
tests and the main task's stack high-water mark. The verification guide covers
software checks, a standalone component consumer and physical fixture
procedures. [Verification guide](docs/VERIFICATION.md)

## Versioning

The [changelog](CHANGELOG.md) separates published releases from changes
available only in the checkout.

`library.json` is the single version source. `include/RV3032/Version.h` is
generated and must not be edited manually. `scripts/generate_version.py`
generates only this library's version header and build defines. Dependency-pin
or application-version metadata belongs to the consuming project.

## API documentation

Run `doxygen Doxyfile` with Doxygen 1.9.7 or newer from the repository root and open
`docs/doxygen/html/index.html`. The generated reference uses this README as its
entry page. See the [architecture](docs/ARCHITECTURE.md) for ownership and
timing and the [device reference](docs/DEVICE_REFERENCE.md) for register
behavior, electrical limits and vendor sources. The driver reference groups
methods by feature; each operation documents admission, polling, result, and
device side effects.
`Config.h` defines transport and timing contracts, `Status.h` defines result
semantics, and `CommandTable.h` records silicon addresses without granting raw
access to restricted ranges. Documentation warnings fail the CI build.

## License

MIT. See `LICENSE`.
