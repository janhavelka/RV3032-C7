# RV3032-C7 device reference used by the driver

This is an implementation-oriented summary of the Micro Crystal datasheet and
application manual. The vendor PDFs retained in the repository (but excluded
from the PlatformIO package) remain the authority for electrical limits,
layout, and qualification.

## Interface and memory model

- 7-bit I2C address: `0x51`.
- Active calendar/control/register space: `0x00..0x2D`.
- Volatile user RAM: `0x40..0x4F` (16 bytes).
- Active configuration mirrors: `0xC0..0xCA`.
- Indirect persistent configuration EEPROM: `0xC0..0xCA`.
- Indirect persistent user EEPROM: `0xCB..0xEA` (32 bytes).
- EEADDR/EEDATA/EECMD staging registers: `0x3D..0x3F`.
- EECMD is write-only/read-zero. Persistent EEPROM is not directly mapped and
  is not FRAM.

The driver exposes typed persistent reads instead of pretending that an active
mirror read proves durable state.

## Calendar and alarm

Seconds, minutes, hours, date, month, and year in calendar registers
`0x01..0x07` are packed BCD. Weekday `0x04` is a user-assigned three-bit
binary value from 0..6 and is not required to agree with the Gregorian date.
It is not BCD.
Reserved upper bits must be zero. Setters preserve a valid supplied weekday.
Supported years are 2000..2099. The chip stores only a two-digit year and has
no century bit. After 2099 it wraps to `00`, which the library interprets as
2000; the application must enforce any longer-lived century policy.
Register `0x00` is packed-BCD hundredths. It is read independently by the typed
API. Writing Seconds or setting STOP resets hundredths and the 4096 Hz through
1 Hz prescalers.

Alarm registers `0x08..0x0A` contain minute, hour, and date match fields. Their
AE bits disable individual matches. The reset-state date value `00` is accepted
only with AE_D clear in the documented inactive configuration; the typed alarm
setter restores that state when passed date 0. Setting all three AE bits does
not disable the alarm: the vendor truth table defines an event every minute.

## Timer, event, and timestamps

The countdown timer is 12 bits. Running presets are `1..4095`; zero does not
start the timer and the typed setter accepts it only with `enable=false`, which
allows an inactive hardware state to be restored exactly. A write to Timer
High writes only bits 3:0; reserved bits 7:4 are zero. The readable value is
the configured preset, not a live remaining-count register. Timer source and
enable are in Control 1.

External-event ET=`00` detects the selected edge only; ET=`01/10/11` also
samples the selected high/low level at 256/64/8 Hz. EHL selects rising/high or
falling/low. Synchronization and CLKOUT stop-delay enable are also in EVI
Control (`0x15`). Under VDD, a qualifying event clears ESYN and resets the
hundredths and 4096 Hz through 1 Hz prescaler stages when ESYN is armed,
even when EIE suppresses interrupt signaling. Writing the sampled ESYN=1
back after consumption would arm another event. EVI is
disabled on VBACKUP (Application Manual Rev. 1.3, May 2023, §§3.12, 4.11,
4.17.1 and 4.21.3).

Event and low/high-temperature timestamp blocks have
different layouts; the typed source selects the exact burst and decoder.
Timestamp reset is a cooperative control-register mutation. TLow/THigh reset
also clears TLF/THF. EVR may read back set, so a repeated EVI reset emits a
preserved 0-to-1 EVR sequence; it does not clear EVF.

EVR is a reset command, not ordinary stored configuration. Application Manual
Rev. 1.3 sections 3.10 and 4.17 disagree about whether rewriting an already-set
EVR resets the timestamp bank again. Unrelated Time Stamp Control updates
therefore write EVR=0, including overwrite changes, TLow/THigh resets, and
temperature-event configuration. This avoids an unintended EVI timestamp
reset under either interpretation; only an intentional EVI reset writes EVR=1.

Live reconfiguration follows the vendor interrupt-quiescence sequence:
`disable interrupt -> consume/clear flag if appropriate -> configure ->
enable`. Timer configuration requires TIE=0, alarm register changes AIE=0,
and backup-mode changes BSIE=0. Edge, debounce, synchronization, overwrite
and EVI timestamp reset require EIE=0. A set guard returns `BUSY` before
mutation, even on a match. CLKDE accepts either EIE value.

After those guards, a sampled ESYN=1 ends edge, debounce and CLKDE requests
without writing. A change returns `BUSY` and a match returns `OK`. A quiet
input alone leaves ESYN armed. Wait for consumption or deliberately disarm
with EIE clear, submit a fresh change and arm last before restoring EIE.
Overwrite and EVR use Time Stamp Control (`0x13`) separately.

## Status side effects

Status contains THF, TLF, UF, TF, AF, EVF, PORF, and VLF. Status bits use
write-zero-to-clear semantics, but the device additionally clears THF and TLF
on every Status-register write regardless of the written values. Every driver
Status writer accounts for that rule. The named verified calendar job is the
only calendar API that deliberately clears PORF/VLF. It writes exactly `0xFC`:
ones in bits 7:2 preserve UF/TF/AF/EVF across the cooperative pre-read/write
window, while PORF/VLF receive zeros. THF/TLF still clear unconditionally, and
their immediately-preceding values are retained as typed report evidence.

Guarded clearing writes a one for each unrequested lower-six flag, preserving
new assertions of those flags between the read and write. If none of the
requested flags is set, the job succeeds without writing. Otherwise, an
already-set THF or TLF omitted from the request causes `INVALID_PARAM` and
no write. Temperature flags that assert after the guard read can still be
lost. The verified calendar setter uses the fixed payload described above.

TEMP_LSB combines the temperature fraction with CLKF, BSF, EEBUSY, and EEF
support flags. Typed hardware inspection distinguishes EEbusy/EEF from library
queue state. EEF/CLKF/BSF are sticky W0C flags; EEbusy is separate and read-only.
Each typed clear reads only target/busy evidence and then writes a fixed payload
that preserves the temperature fraction and any neighboring flag that asserts
between cooperative polls.

BSF reads zero while backup switchover is disabled (`BSM=00/11`) and is cleared
by a chip power-on reset. It cannot establish that a switchover occurred before
that reset. Enabling BSIE while BSF is already set can assert INT immediately;
the application must explicitly consume or clear stale evidence as appropriate.

## Control bit facts

- Control 1 contains EERD, USEL, GP0, timer enable, and timer source.
- Control 2 AIE is bit 3 and EIE is bit 2; it also contains STOP, CLKIE, UIE,
  TIE, and GP1.
- STOP resets the lower prescalers and halts calendar, alarm, timer,
  update, EVI filtering and temperature functions. It stops the 1024 Hz,
  64 Hz and 1 Hz XTAL outputs. The 32.768 kHz XTAL and HF outputs continue
  (Application Manual §4.21.1 and the CLKOUT selection tables).
- Control 3 contains temperature event/interrupt controls and BSIE.
- EVI Control has no generic enable bit 3.
- PMU C0 fields are NCLKE, BSM, TCR, and TCM. TCR and TCM are independent.
- TCM `00` disables the trickle charger. BSM `10` selects level switching.
  Charging also requires enabled switchover (`BSM=01/10`) and VDD power state.
  A nonzero TCM can therefore become active when only BSM is changed. The
  primary-cell policy clears TCM, and the typed setters require explicit
  charging permission before producing an enabled BSM/nonzero TCM pair.

Maintained code uses the canonical command-table names `PMU_NCLKE_MASK` for
the active-low CLKOUT gate and `TS_EVI_OVERWRITE_BIT` for EVI timestamp
overwrite. Secondary compatibility aliases are not part of the v3 surface.

UIE is update-event enable rather than an interrupt-only gate. UIE=0 suppresses
both new UF generation and the corresponding INT event; there is no
UF-polling-only mode. Changing periodic configuration does not clear a UF that
was already latched.

Public enum ordinals are distinct from the chip's two-bit BSM encoding:

| Public mode | Enum ordinal | BSM bits |
| --- | ---: | --- |
| `BackupSwitchMode::Off` | 0 | `00` |
| `BackupSwitchMode::Level` | 1 | `10` |
| `BackupSwitchMode::Direct` | 2 | `01` |

Raw BSM `11` is also interpreted as disabled. A cooperative backup
change preserves non-BSM implemented PMU bits, performs at most one write, and
uses readback-only reconciliation within four callbacks. A disabled-to-Direct
transition has a 2 ms activation not-before boundary; disabled-to-Level has a
10 ms boundary, both measured from write callback completion. Admission uses
the exclusive minimum `4 * i2cTimeoutMs + activationMs + 1` and a 1000 ms
maximum. The allowance depends on the requested mode (0, 2 or 10 ms for
Off, Direct or Level). Register proof and fake timing do not prove real retention,
backup-source voltage/topology safety, or electrical activation timing.

The primary-cell target is exactly:

```text
(persistentC0 & 0x4C) | 0x20
```

It preserves NCLKE and TCR, selects BSM level mode, and selects TCM disabled.
Primary provisioning requires stable VDD: at least 1.6 V for WRITE_ONE, at
least 2.0 V when the owner uses 400 kHz, and safely above the maximum 2.2 V LSM
threshold through level-switch activation and the measured 10 ms settle. The
application must also prove the board's backup/backfeed conditions; the driver
cannot observe any of these electrical prerequisites.

Primary reports expose `persistentTargetVerified` only after direct EEPROM
equality proof and `activeTargetVerified` only after active-C0 target readback.
Those fields retain partial proof if a later EERD cleanup or settle fails. A
verified safe BSM00/TCM00 hold with untrusted persistence is not target proof;
`cleanupVerified` reports completion of the required terminal cleanup.

## CLKOUT, calibration, and temperature

CLKOUT uses PMU NCLKE plus active C2/C3. C3 OS selects crystal-derived versus
high-frequency-divider operation. In high-frequency mode the 13-bit divider is
encoded across C2 and C3 and represents `divider - 1` for a public range of
1..8192. Both FD and HFD remain stored when OS selects the other mode. The
largest encodings exceed the vendor's guaranteed CLKOUT electrical range;
applications must keep output at or below 52 MHz when those characteristics
are required. The legacy enable getter reports direct NCLKE state, not possible
interrupt-selected activity, and the legacy frequency getter rejects OS=1;
complete mode inspection uses the typed CLKOUT configuration getter.
Configuration verification compares all four implemented active bytes C0..C3
and reports the exact first mismatching expected/observed byte before entering
bounded safe-disable reconciliation.
The typed CLKF helpers inspect and cooperatively clear the interrupt-controlled
clock-output latch while preserving the neighboring EEF and BSF W0C flags.

Factory-delivery and refresh facts from Application Manual Rev. 1.3 pages 45,
47, 54, 56, 62-65, and 68-72:

| Byte/register | Delivery value | Meaning |
| --- | ---: | --- |
| C0 EEPROM PMU/RAM mirror | `0x00` | NCLKE=0 directly enables CLKOUT; backup and charger are disabled; TCR=0.6 kohm |
| C2 EEPROM CLKOUT1/RAM mirror | `0x00` | HFD[7:0]=0 |
| C3 EEPROM CLKOUT2/RAM mirror | `0x00` | OS=0, FD=00, HFD[12:8]=0; XTAL 32.768 kHz is selected |
| Control 2 (`0x11`) | `0x00` | CLKIE=0; interrupt-controlled output is disabled |
| Clock Interrupt Mask (`0x14`) | `0x00` | No source or delay is selected |
| EVI Control (`0x15`) | `0x00` | CLKDE=0; no post-STOP CLKOUT delay |

HFD=0 represents 8.192 kHz, but it is inactive while OS=0. The STOP bit has no
effect on XTAL 32.768 kHz or HF output; it synchronously stops only the 1024 Hz,
64 Hz, and 1 Hz XTAL selections. The CLKOUT pin is forced LOW in VBACKUP and
resumes its selected frequency after return to VDD.

After power-up, the POR refresh copies stored configuration EEPROM values into
the RAM mirrors in approximately 66 ms; EEbusy reports that operation. With
EERD=0, the automatic refresh at date increment can also overwrite active-only
changes. Writing a mirror activates it immediately but is not durable. A
WRITE_ONE to EEPROM is durable but does not activate a different value by
itself; the library restores the requested active mirror after verified generic
persistence.

The library maps CLKOUT persistence as follows:

- `setClkoutEnabled()` queues C0 only;
- `setClkoutFrequency()` queues C0, C2, and C3 and forces OS=0 while retaining
  the HFD bits;
- `setClkoutConfig()` queues C0, C2, and C3 exactly;
- C1 is preserved during staged C0..C3 active writes but is not queued;
- CLKIE, CLKF, Clock Interrupt Mask, CLKDE, and interrupt source selection are
  active-only and reset independently of configuration EEPROM.

Persistence is opt-in through `Config::enableEepromWrites`. The enable-only
job queues C0 after a successful write callback without active readback.
The frequency and full configuration jobs verify the active C0..C3 burst
before queuing. A successful batch requires comparing each persistent byte,
issuing at most one WRITE_ONE per changed byte, verifying content and
completing cleanup. These checks do not measure the CLKOUT waveform.

Offset C1 is a signed six-bit measured-error correction with an exact nominal
step of `1000000 / (32768 * 128)` = 0.238418579 ppm. The
driver rejects values outside the exact representable range and preserves the
PORIE/VLIE bits while changing only the six-bit offset field. PORIE and VLIE
also have independent typed set/get APIs.

Temperature is a signed 12-bit value with 1/16 degree C resolution. Thresholds
are independent signed bytes and may use either ordering. The cooperative
configuration job disables detection/interrupts before replacing thresholds,
then restores interrupts before detection. Temperature references use signed
1/128 degree C steps in active C4/C5 and can be handed to
explicit opt-in persistence by their typed cooperative setter. TEMP_LSB and
TEMP_MSB have no blocking/shadowing; the cooperative coherent-temperature job
compares two samples and reports `INCOHERENT_DATA` if they differ. Typed flag
helpers inspect THF/TLF and clear both together, matching the Status-write side
effect.

Staged timer, periodic, CLKOUT, and temperature jobs prove the exact requested
implemented bits before reporting success. After an ambiguous post-mutation
failure they never replay the requested write; they instead prove a bounded
safe gate: TE=0, UIE=0, preserved PMU with NCLKE=1, or
THE/TLE/THIE/TLIE=0. Their success/worst-case callback caps are 6/9, 5/8, 5/8,
and 7/10. Public reports distinguish unchanged, requested verified, safe
disabled verified, and unknown terminal state, and retain forward and cleanup
failure evidence separately. Persistence is admitted only after requested
state proof.

## Indirect EEPROM commands and timing

Commands used by the implementation:

| Command | Value | Driver use |
| --- | ---: | --- |
| UPDATE_ALL | `0x11` | Defined for reference; never dispatched by generic persistence or primary ensure |
| REFRESH_ALL | `0x12` | Defined for reference; never dispatched by generic persistence or primary ensure |
| WRITE_ONE | `0x21` | One staged persistent byte; at most once per byte/invocation |
| READ_ONE | `0x22` | Direct persistent-byte inspection and verification |

Before either reading or writing EEPROM, automatic refresh must be disabled
with EERD=1 and backup switchover must be disabled with BSM=`00/11`; a command
may start only when EEbusy is clear. The driver additionally clears TCM in its
temporary safe C0 and verifies the access state before dispatch. It waits
1 ms after READ_ONE or 10 ms after WRITE_ONE, measured from completion of
the command callback. These driver intervals follow the examples in
Application Manual §4.6.7. The generic busy-poll timeout starts after the
write wait. The driver checks EEbusy and inspects EEF for write failures.
A separate 10 ms interval after the cooperative Control 1 cleanup check
allows backup switching to settle (§§4.2.2–4.2.3).

The RV3032 command sequences in Application Manual Rev. 1.3 sections 4.6.5
and 4.6.6 dispatch `0x21` or `0x22` after staging; they do not require a preceding
`0x00` command. EECMD reads zero, so reading that register cannot prove a
command was accepted. Cooperative reads use two READ_ONE commands. The
first replaces a known sentinel with the observed byte. The second follows
staging of that byte's complement. Matching reads establish content even
when the real byte equals the first sentinel. Synchronous primary-cell
ensure uses a single READ_ONE per C0 inspection. It stages `0x80` and
rejects results with C0's unimplemented bit 7 set.

Persistent content proof and access-state cleanup proof are independent.
Typed reports retain the first forward status, first cleanup status, durable
proof, and partial byte counts even if later C0/Control 1 restoration fails.
Generic queue batches retain the first operation and cleanup errors.
Cleanup failure takes precedence as `EEPROM_CLEANUP_FAILED`. Later items
can run after an ordinary failure with verified access. Unproven access
or expiry of the whole-item deadline discards all remaining entries.

A command callback error does not prove the command failed to reach silicon.
The driver therefore never retries WRITE_ONE blindly. It performs direct
persistent proof and reports ambiguity or failure. EEF remains failure
evidence rather than content evidence, so its observation does not replace the
post-command direct readback attempt.

## EEPROM endurance

The vendor guarantees at least 10,000 write cycles at 3 V and 25 degrees C,
but only 100 cycles at 5.5 V and 85 degrees C. Configuration and user EEPROM
are wear-limited. The driver compares before writing, coalesces exact queued
duplicates, and requires durable readback; the application remains responsible
for a product-level write-frequency policy.

## Password protection

Active password inputs are write-only/read-zero. Persistent password bytes and
the enable byte remain in the command table as silicon-reference facts, but the
library does not implement password management. Direct and block access to
`0x39..0x3C` and `0xC6..0xCA` is denied before transport. EEADDR, EEDATA, and
EECMD at `0x3D..0x3F` remain available to the managed EEPROM engine.

Password protection must be disabled for supported operation. A module
protected by other firmware is unsupported and requires out-of-band service.
A successful callback alone cannot prove a change on protected silicon.
Only operations with explicit verification check the resulting value.
