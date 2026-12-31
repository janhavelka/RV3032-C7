# RV3032-C7 driver architecture

## Ownership and lifecycle

The application owns the I2C controller, pins, locking, timeout policy,
recovery, and scheduling. The driver receives `i2cWrite` and `i2cWriteRead`
callbacks and never touches `Wire` or reconfigures a bus.

`begin(const Config&)` validates and stores callbacks only. It performs no I2C,
does not prove device presence, does not apply a PMU policy, and does not start
persistence. A successful passive bind enters `READY`. Calling `begin()` again
without `end()` returns `BUSY` and preserves the live configuration.

`probe()` is the explicit address-communication check. It performs one raw
Status-register read at `0x51` and does not affect health counters. Success
proves only that transaction's address response; it cannot prove RV3032
identity because another device could implement the same address/register.
`recover()` is a single
tracked register read that can restore the observational health state; it does
not recover the bus or reapply device configuration. `end()` is unconditional,
uses no I2C, and releases local work and the transport binding even when work is
active or queued. The unproven persistent-access latch survives this reset.
Already-issued silicon writes cannot be undone. Abandoning persistent
cleanup discards the saved C0/Control 1 restoration snapshot, so the application
must copy any needed diagnostics before ending the lifecycle. After rebinding,
start and poll `startPersistentAccessStateRecoveryJob()` with the intended C0
and inspect its restoration report before admitting further persistence. The
driver object is noncopyable and nonmovable because duplicating live state
could duplicate an in-flight wear-limited mutation.

The four states are `UNINIT`, `READY`, `DEGRADED`, and `OFFLINE`. `OFFLINE` is a
health label, not an admission policy: a valid caller-requested operation still
reaches the transport. Only tracked transport wrappers update health.
Success/failure counters cover the current `begin()`/`end()` lifecycle, are
ordinary `uint32_t` values, and wrap from `UINT32_MAX` to zero. Address NACK is mapped consistently to
`DEVICE_NOT_FOUND` in both tracked `recover()` evidence and `lastError()`.

## Transport layers

```text
typed public API
    -> register helpers
    -> tracked transport wrappers       (health updated here only)
    -> raw transport wrappers
    -> application callbacks
```

Each transport callback is one physical attempt from the driver's point of
view. The driver never retries, resets, or recovers the bus. A read-only
application adapter may implement its separately documented bounded recovery
and at most one read retry. Both physical attempts together must fit the one
supplied callback timeout and remain one driver instruction. Mutating callbacks
must never be replayed.
For `ensurePrimaryCellConfiguration()`, the owner must temporarily use scoped
single-attempt mode for both read and write callbacks; the ordinary read-only
recovery exception is disabled for the complete synchronous call.

Callbacks are synchronous and borrow buffers only for the call duration.
Their status domain is closed to `OK`, `I2C_ERROR`, `I2C_NACK_ADDR`,
`I2C_NACK_DATA`, `I2C_TIMEOUT`, and `I2C_BUS`; any other code becomes
`TRANSPORT_CONTRACT_VIOLATION` at the raw boundary. Tracked health is updated
exactly once only when application code was actually invoked.

Every callback receives a finite maximum duration for the complete application
callback, including serialization, permitted read-only recovery, and physical
phases. The application must arrange an
uncontended shared-bus owner before dispatch. `i2cTimeoutMs` is constrained to
1..100 ms. `nowMs` provides wrap-safe health and operation time. `waitMs` is a
yielding application wait used only by the explicit primary-cell ensure
operation; it must not return before the requested monotonic duration, must
sleep or yield, and must not spin.
Completion at exactly the supplied callback timeout is permitted by the
driver's elapsed-time check, provided the applicable phase and whole-operation
deadlines have not been reached. Those deadlines are exclusive. An adapter
may impose a stricter local deadline and return a timeout earlier.

The Arduino-ESP32 3.3.11 Wire adapter shares a deadline across blocking
phases and restores the previous timeout. It requires more than 1 ms to
start. `endTransmission(false)` stages a repeated start and the combined
transfer runs in `requestFrom(..., true)`. If staging fails, the adapter
flushes the unsent payload and calls `endTransmission(true)` to release
the mutex. After expiry it allows 1 ms for that release. A blocking call
can return late, at which point the adapter reports `I2C_TIMEOUT`.

Within the deadline, zero or partial reads return `I2C_ERROR` with the
byte count because Wire hides the backend error. Only an explicit address
NACK maps to `DEVICE_NOT_FOUND` in `probe()` or `recover()`.

## Execution forms

Single-transfer operations can complete synchronously. Explicit primary-cell
ensure is the only synchronous multi-transfer operation. Other work uses
two cooperative paths with separate fixed storage.

- `start...Job()` validates and admits work without I2C.
- `pollJob(nowMs, budget, used)` advances at most `budget` callbacks.
- `pollEeprom(nowMs, budget, used)` advances optional queued persistence with
  the same instruction accounting.
- `tick(nowMs)` calls the persistence poller with a budget of one. It
  reports precondition errors, progress, item failures or the cached batch
  result. It never polls ordinary jobs.

A budget of zero performs no callback. A resource owner can pass one so that
one owner poll performs at most one transport callback. Wait states consume no
instruction. Jobs have fixed storage, fixed callback/check caps, and either a
derived transfer bound or wrap-safe phase and whole-operation deadlines.
When a larger budget is used, the engine refreshes the optional monotonic clock
between instructions; without that hook it conservatively charges each callback
its exact supplied timeout before deciding whether another may start. Deadlines
are exclusive. The timed transport owner clips each callback timeout to the
remaining interval minus one millisecond and checks completion immediately.
With a clock hook, an overrun counts as `I2C_TIMEOUT` in health unless the
callback violated the status contract. After a dispatched mutation the
driver can still reconcile it through the operation's existing readback
path or perform bounded cleanup. It never replays the mutation.

Admission rejects a whole-operation budget that cannot execute the fixed
callback sequence under these rules. With a live clock hook, a two-transfer
job needs at least 2 ms; without one, its minimum also includes the conservative
per-callback timeout charges. The verified calendar job similarly accounts for
all seven callbacks and its shared mutation cutoff. Rejection performs zero I/O.

## Staged configuration and reconciliation

The staged timer, periodic update, backup, CLKOUT frequency and configuration,
and temperature event jobs each publish one `ConfigurationJobReport`.
It records the first operation and cleanup errors and whether a requested
write was attempted. The terminal state is `UNCHANGED`, `REQUESTED_VERIFIED`,
`SAFE_DISABLED_VERIFIED` or `UNKNOWN`.
Requested writes have one physical attempt. Of these staged jobs, backup
and CLKOUT can enqueue persistence after requested-state readback and an
`OK` forward operation. The enable-only CLKOUT setter uses the simpler
register update path described below.

Timer, periodic-update, CLKOUT, and temperature-event failures enter their
bounded safe-disable owner after mutation. The safe gates are TE=0, UIE=0,
exact preserved PMU with NCLKE=1, and THE/TLE/THIE/TLIE=0. Cleanup first reads
the gate, writes only when it is proven unsafe, writes at most once, and
verifies once. An unreadable gate is not guessed. The fixed success/worst-case
callback caps are 6/9, 5/8, 5/8, and 7/10 respectively.

`RV3032::NO_WAIT_JOB_CALLBACK_CAPS` records the complete per-`JobKind` bounds
in the driver. Native fault matrices use that table and exercise the four
staged paths at the maximum callback timeout, including final-read failure
and safe-disable cleanup, with and without a clock hook. These bounds cover
time inside transport callbacks; the application's intervals between polls
are additional. They introduce no new deadline or timeout result.

| No-wait job | Maximum callbacks including cleanup | Callback-time bound at 100 ms |
|---|---:|---:|
| Timer | 9 | 900 ms |
| Periodic update | 8 | 800 ms |
| CLKOUT | 8 | 800 ms |
| Temperature events | 10 | 1000 ms |
| Register update, including guard/reset edge | 4 | 400 ms |
| Temperature flag clear | 2 | 200 ms |
| User RAM write | 2 | 200 ms |

Backup uses readback-only reconciliation and a 4/4 callback cap. The driver
maps public modes to BSM bits as Off=`00`, Direct=`01`, and Level=`10`;
observed raw `11` is also disabled. The job requires BSIE=0, reserves optional
C0 queue capacity before mutation, preserves non-BSM PMU bits, issues at most one PMU
write, and proves requested/original/unknown state by exact implemented-bit
readback. Disabled-to-Direct cannot complete before 2 ms after write callback
completion; disabled-to-Level cannot complete before 10 ms. Admission requires
the exclusive interval `4 * i2cTimeoutMs + activationMs + 1`, through 1000 ms.
The requested mode determines the allowance before any I/O (0, 2 or 10 ms
for Off, Direct or Level). Polling checks BSIE before accessing the PMU.
The activation wait consumes no callbacks. Register readback cannot prove
physical retention, electrical safety or board timing.
The default `BackupChargePolicy::REQUIRE_CHARGER_OFF` rejects changing to
Direct/Level when TCM is nonzero. Re-requesting the current mode succeeds
without an active PMU write. Changing modes while preserving TCM requires the caller's explicit
`startSetBackupSwitchModeJobWithChargePolicy(...,
ALLOW_BACKUP_CHARGING)` assertion for a rechargeable backup source. The same
safe default applies when setting nonzero TCM over an enabled BSM; explicit
intent uses `setTrickleChargeModeWithChargePolicy()`.

Live register reconfiguration uses explicit read-only quiescence guards. Timer
requires TIE=0, alarm updates AIE=0 and backup BSIE=0. Edge, debounce,
overwrite, synchronization and EVI timestamp reset require EIE=0.
A set guard ends the job with `BUSY` before mutation. Applications use
`disable interrupt -> consume/clear flag if appropriate -> configure ->
enable`. CLKDE controls CLKOUT delay after I2C STOP and accepts either EIE value.

Under VDD an event can consume ESYN between the register read and write
even with EIE=0. For edge, debounce and CLKDE, the masked read therefore
finishes the job immediately if ESYN is armed. Matching fields return `OK`
and changes return `BUSY`, both without a write. Only explicit synchronization
requests include ESYN in their update masks. Let an event consume the arm or
explicitly disarm with EIE clear, submit fresh changes, then arm last before
restoring EIE. A terminal guard result is cached. Use `isOrdinaryJobBusy()`
and `isEepromPollable()` to determine which work can advance.

UIE represents update-event enable. UIE=0 produces neither new UF nor the INT
event and therefore provides no UF-polling-only mode. Periodic reconfiguration
does not implicitly clear an already latched UF.

Staged CLKOUT jobs check that interrupt-controlled output is inactive and
stop direct output before changing FD, HFD or OS. Temperature configuration
disables detection while changing thresholds.

The example CLI likewise has one owner. Its sole line reader discards an
overlength line through its terminator, numeric tokens are strict and
range-checked, and invalid input dispatches no I2C. A fixed
`PendingOperation` advances either the ordinary job or EEPROM surface with a
budget of one. Ordinary terminal status is retained across optional
persistence, and the loop has no unconditional `tick()` or inferred second
polling path. An item-level persistence failure does not release the owner
while later queue entries remain; the batch is reported only after the queue
truly terminates.

## Calendar contracts

`readTime()` is a strict single burst read. It rejects reserved bits, malformed
BCD, invalid Gregorian dates, years outside 2000..2099, and weekday values
outside `0..6`. Weekday is user-assigned and is not required to match the date;
setters write the caller's validated value unchanged.

`startReadTimeSnapshotJob()` reads Status first. If PORF or VLF is set, the
typed result exposes decoded `StatusFlags` from that same callback, records
invalid time, and does not read the calendar.

`startSetTimeAndClearInvalidFlagsVerifiedJob()` writes and reads back the
calendar, reads Status immediately before clearing PORF/VLF, writes Status, then
verifies Status and calendar again. Its public name exposes the mutation. The
Status write is the fixed value `0xFC`: PORF/VLF are cleared while
UF/TF/AF/EVF are protected if they assert between the budgeted read and write.
Every Status-register write also clears THF and TLF in RV3032 silicon; the
result records whether those flags were set before the write. Possibly
committed calendar or Status writes are reconciled by readback and are never
replayed.

Any Status-register write clears THF and TLF. Simple clearers first check
whether a requested flag is set. If none is set they succeed without a
write. Otherwise, a set THF or TLF omitted from the request causes
`INVALID_PARAM` without writing. A temperature flag asserted after the guard
read can still be lost. The verified calendar setter deliberately clears
PORF/VLF and captures the pre-clear THF/TLF in `VerifiedTimeSetReport`.

The temperature registers have no shadow latch. `readTemperatureC()` remains a
single-transfer convenience API, while `startReadCoherentTemperatureJob()`
uses two separately budgeted samples and returns `INCOHERENT_DATA` if their
TEMP fields differ. THF and TLF can be inspected together and are cleared
together because every Status write clears both flags in silicon.

## Active configuration and persistent EEPROM

Addresses `0xC0..0xCA` are active configuration mirrors; only `0xC0..0xC5` are
supported by this library, because `0xC6..0xCA` are the vendor password mirrors
and are denied before transport. Persistent configuration and the 32-byte user
EEPROM are accessed indirectly through EEADDR, EEDATA, and EECMD. The part does not contain FRAM.

For CLKOUT, C0 owns NCLKE and C2/C3 own HFD/OS/FD. At factory delivery, the
CLKOUT bytes C0, C2, and C3 all equal `0x00`: direct 32.768 kHz XTAL output is
selected, with HFD=0 retained as the inactive 8.192 kHz HF selection. POR
copies stored EEPROM into the mirrors
after approximately 66 ms, and the automatic date-increment refresh can later
replace active-only values while EERD=0. CLKOUT is forced LOW in VBACKUP.

With persistence enabled, `setClkoutEnabled()` queues C0 after a successful
write callback without active readback. The frequency and complete
configuration jobs verify the active burst, including preserved C1, before
queuing C0, C2 and C3. CLKIE, CLKF, Clock Interrupt Mask, and CLKDE remain
active-only. Ordinary job completion and generic EEPROM completion are separate
terminal evidence boundaries.

Generic writes are disabled by default. When enabled, an active configuration
job can hand its resulting bytes to the fixed queue, which holds at most eight
pending byte updates. `eepromQueueDepth()` excludes the item already executing.
If the EEPROM state machine is idle, another persistence-producing setter may
be admitted while
entries are pending. It checks exact capacity after reading/computing the new
active value but before writing it. Duplicate coalescing compares only with the
newest pending value for the same address, so FIFO final-state intent is not
lost. Persistent inspection is available even while writes are disabled.

Cooperative EEPROM operations use the following sequence.

1. saves Control 1 and enables EERD with readback verification;
2. proves EEPROM idle, reads active C0, and installs a safe temporary C0;
3. performs an adaptive two-command READ_ONE proof of the persistent byte;
4. skips wear if the byte already matches;
5. clears stale EEF, stages and verifies EEADDR/EEDATA, and issues at most one
   WRITE_ONE (`0x21`);
6. waits from command-callback completion, checks busy/EEF, and directly proves
   the persistent byte again even when EEF reports a write failure;
7. restores and verifies the queued intended active C0..C5 mirror and active
   C0 access state, clears and verifies EERD while preserving all other
   implemented Control 1 bits, then observes the BSM settle interval.

Callback failure after a command write is ambiguous, so the engine continues
with direct proof and never retries the wear-limited command. Generic paths do
not dispatch UPDATE_ALL (`0x11`) or REFRESH_ALL (`0x12`). User EEPROM writes are
bounded to 16 bytes per job and stop at the first failed byte with a partial
typed report. A persistent-read result length likewise counts only positively
proven bytes.

Typed persistent reports keep `operationStatus`, `cleanupStatus`, durable
content proof, and partial byte counts separate. Directly established proof is
not erased by a later C0/Control 1 cleanup failure. Generic queue batches
retain the first forward and cleanup errors until a new batch, `begin()`
or `end()`. Cleanup errors take precedence in the terminal batch status.

Ordinary failures pause the queue at the item boundary. Later items can
still run if C0 and Control 1 were verified, even if a cleanup callback
reported an error. Two cases discard all remaining items.

- If cleanup cannot prove the access state, the driver reports
  `EEPROM_CLEANUP_FAILED` and latches the need for recovery.
- Reaching the whole-item deadline cancels the rest of the batch even
  during the final settle. With access already verified, expiry alone
  produces `TIMEOUT` and leaves the recovery latch clear.

The queue refreshes elapsed time between callbacks or charges the supplied
timeout when no clock hook exists. It checks the mutation cutoff before
WRITE_ONE. The configured EEPROM busy-poll window starts after the driver's
10 ms post-write wait.

The final cleanup reserve is derived as
`250 ms + 6 * i2cTimeoutMs + 10 ms`. The final interval covers worst-case
Level backup activation after cleanup (Application Manual §§4.2.2–4.2.3).
A write-one cutoff independently reserves the 10 ms command settle before
checking EEbusy (§4.6.7), the configured EEbusy window, twelve fixed proof
callbacks, two 25 ms READ_ONE poll windows, and that complete final cleanup.
This prevents a dispatched wear-limited command from being stranded mid-proof.
Direct read/write admission also includes both 1 ms comparison waits and a
strict 1 ms deadline margin before that cutoff. With a clock hook, the minimum
forward allowance is one callback timeout; actual callback durations determine
progress. Without a clock hook, it covers all 21 read / 27 write callbacks for
the first byte. The READ_ONE ready callback leaves time for its data read in
the same 25 ms phase. Longer requests, initial EEbusy, slow clocked callbacks,
and owner scheduling gaps may require a larger operation budget.

Direct read/write defaults are 4000/6000 ms, admitting the supported timeout
range without a clock hook. The generic item deadline is the larger of 4000 ms
and the post-write reserve plus the full 27-callback forward allowance, both
comparison waits, a 1 ms margin, and the initial 250 ms ready window. Its
maximum is 5323 ms with 100 ms I2C and 250 ms EEPROM timeouts. This prevents
valid slow configurations from being admitted to a queue that can never
dispatch WRITE_ONE. A cleanup ready-phase timeout is retained as cleanup
failure evidence while C0/Control 1 restoration continues within the remaining
whole-operation deadline; EEbusy only gates EEPROM commands.

The formulas below use milliseconds throughout, with `T = i2cTimeoutMs` and
`E = eepromTimeoutMs`:

| Budget | Formula |
| --- | --- |
| Final access cleanup | `260 + 6*T` |
| Post-WRITE_ONE proof and cleanup | `320 + E + 18*T` |
| Minimum direct read, clock hook present | `260 + 6*T + T + 3` |
| Minimum direct read, no clock hook | `260 + 6*T + 21*T + 3` |
| Minimum direct write, clock hook present | `320 + E + 18*T + T + 3` |
| Minimum direct write, no clock hook | `320 + E + 18*T + 27*T + 3` |
| Generic single-item deadline | `max(4000, 573 + E + 45*T)` |

The `3` in direct admission covers two 1 ms comparison settles and one
deadline-margin millisecond. These minima admit first-byte progress under
the clock assumptions above; they are not a guarantee for a complete
16-byte request or arbitrary owner scheduling delays.

Generic persistence owns a `PersistentOp` separate from the ordinary job's
`PersistentOp`; a queue poll cannot reset a completed ordinary result. Any
abandoned cleanup sets `persistentAccessStateUnproven`, cancels queued work,
and blocks new persistence plus the synchronous primary ensure operation. A
primary ensure cleanup that lacks C0/Control 1 proof sets the same latch. A
passive `end()`/`begin()` retains the boolean unproven-access latch for both
terminal failures and cleanup abandoned while active, including callback
rebinding. Detailed operation/cleanup statuses, reports, counters, and saved
restoration bytes are reset; copy any needed diagnostics before ending the
lifecycle. A fully proven cleanup remains proven even if a later electrical
activation settle times out. The explicit cooperative
`startPersistentAccessStateRecoveryJob()` waits for EEbusy, writes and verifies
the caller-selected implemented C0, and clears and verifies EERD. That exact
access-state proof clears the latch; the job then honors BSM activation settle
before reporting success. A settle deadline returns `TIMEOUT` without
re-latching the proven access state. It issues no EEPROM command.
EEbusy-read transport failure, timeout, or check-cap exhaustion remains the
operation error but does not prevent bounded direct C0/EERD restoration:
EEbusy gates EECMD dispatch only. `begin()` requires the 10..250 ms EEPROM
window even with writes disabled so recovery cannot be disabled by configuration.

## Primary-cell provisioning boundary

`ensurePrimaryCellConfiguration()` is the sole synchronous multi-callback
exception. It exists for a serialized application I2C owner during startup and
is never called by `begin()`, `recover()`, `tick()`, or another library API.

Admission requires `nowMs`, `waitMs`, and no active/pending job or EEPROM work.
An unproven persistent-access latch is a zero-I/O rejection until the explicit
recovery job succeeds.
The same successful begin/end lifecycle permits only one admitted attempt.
Rejected preconditions do not consume the latch.

Ensure uses `primaryCellI2cTimeoutMs` (1..5 ms, default 5 ms) for each callback,
independently of the ordinary `i2cTimeoutMs` setting. Its whole-operation
deadline is 1000 ms. No WRITE_ONE starts at or after the 500 ms write-start
cutoff, and forward callbacks preserve a 300 ms cleanup reserve.

The operation directly reads persistent C0 before deciding and computes:

```text
target = (persistentC0 & 0x4C) | 0x20
```

This selects level backup switching and disables the charger mode while
preserving NCLKE and TCR. If already correct, no persistent write is issued. If
wrong, exactly one WRITE_ONE is permitted, followed by direct durable proof.
Bounded cleanup either restores a trusted active target and clears EERD, or
holds a safe active C0 with automatic refresh disabled when persistence cannot
be trusted. The report separates operation and cleanup evidence and exposes
semantic `persistentTargetVerified` and `activeTargetVerified` fields at their
direct proof points. Proven target evidence survives later cleanup/settle
failure; the safe BSM00/TCM00 hold is not active-target proof.

The driver remembers the safety hold across `end()`/`begin()` on the same
object. Ordinary EEPROM cleanup would clear EERD. To preserve the hold, the
driver refuses EEPROM reads, user EEPROM writes and setters that request
persistence. It returns `EEPROM_CLEANUP_FAILED` before I/O. Active-only setters
remain available.
Unproven cleanup still takes precedence and requires explicit recovery.

Prefer a later ensure when cleanup is proven. An early failure preserves the
hold. Proof of the stored C0 target and cleanup releases it even if activation
then times out. The recovery job also releases it on proof of active C0 and
Control 1. Recovery clears EERD, so the next eligible refresh loads the
unverified stored C0. Run ensure soon after recovery.

Chip POR clears the hardware hold. A new driver object cannot recognize a
hold left by another object. Normal EEPROM cleanup clears pre-existing EERD.
On primary-cell systems, run ensure before other persistent access after a
host restart.

Every normal callback is admitted only when its supplied timeout plus the
300 ms cleanup reserve fits. Attempt evidence is set immediately before the
physical callback, late returns stop normal forward progress, and ambiguous
non-command mutations are read back before any safety cleanup write. The final
10 ms level-switch settle is measured from exact target-C0 readback, not from a
later Control 1 callback. Electrical qualification remains application-owned:
stable write-capable VDD (at least 1.6 V), the 2.0 V minimum for 400 kHz, VDD
safely above the maximum 2.2 V LSM threshold through activation/settle, and
board backup/backfeed evidence cannot be inferred by the driver.

## Status and raw access

All fallible APIs return `Status`; errors are never logged or hidden. Status
flags are explicit. The guarded Status clear refuses a write that would
silently erase a THF/TLF flag observed by its guard read and writes ones for
every unnamed lower-six W0C flag, including flags that assert between the read
and write callbacks. Silicon unconditionally clears THF/TLF on every Status
write, so a THF/TLF assertion in that same cooperative race window remains an
unavoidable hardware limitation.

TEMP_LSB EEF/CLKF/BSF clears use one dedicated two-callback owner. It reads only
to prove the target is set and EEbusy is clear, then writes the fixed W0C
preservation payload (`0x03`, `0x09`, or `0x0A`). The payload never copies a
stale neighboring flag bit from the earlier read.

Raw access is intentionally narrow. Reads cover ordinary active registers,
user RAM, and supported active configuration mirrors. Writes cover temperature
thresholds and user RAM only. Calendar, alarm, timer, control, Status,
EEADDR/EEDATA/EECMD, and persistent storage require typed APIs. Password ranges
`0x39..0x3C` and `0xC6..0xCA` are unsupported and rejected before transport;
password protection must be disabled for supported operation. A protected part
requires out-of-band service.

## Internal ownership and reuse

Job completion stores the exact terminal `Status` and completed kind.
Configuration and access-recovery result getters share the same checks and
report-copy logic. Single-bit register helpers share the tracked transport
and quiescence checks.

Persistent work keeps one evidence-copy path for typed read/write reports and
one terminal-precedence rule for the generic queue: cleanup failure has
semantic precedence, then the first forward operation failure, then `OK`.
Cleanup reserve arithmetic and two-transfer admission minima each have one
calculation owner. These helpers consolidate bookkeeping only; they do not
merge transport attempts or state transitions.

The timer, periodic, backup, CLKOUT, temperature, generic EEPROM, and
primary-cell flows deliberately remain explicit. Their state order identifies
which write may have reached silicon, which readback is reconciliation, which
deadline applies, and which evidence survives cleanup. Replacing those owners
with a generic registry or retry framework would hide safety-significant
differences.

The Arduino and native ESP-IDF shells own their buses and consoles. They
provide clock, console, scanner and version callbacks to the shared
`Rv3032Cli` engine. The Arduino scanner temporarily changes the Wire
timeout and restores the previous value when it returns.

## Memory and concurrency

The driver allocates no heap memory in steady operation. Jobs, reports, and
queues use fixed arrays. Password credentials and protection-management state
are not present in the library.

The application serializes all calls. Job admission rejects overlapping work
with `BUSY`. Queued-only persistence permits the narrow setter admission above,
but `pollEeprom()` cannot execute while that setter job is active; all unrelated
jobs and primary ensure reject pending queue entries.
