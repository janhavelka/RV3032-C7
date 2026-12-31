# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- Native C++17 component for ESP32-S2 and ESP32-S3 with ESP-IDF 6.0.1
  or later. CI builds the example with `idf.py` 6.0.1 from the checkout
  and the validated PlatformIO archive for both targets.
- Shared fixed-buffer CLI for Arduino and native ESP-IDF. The native
  example uses USB CDC on S2 and USB Serial/JTAG on S3. Its `version`
  command reports the application and library versions separately.
- Host tests for the native I2C adapter. Physical console I/O, hardware
  tests and stack high-water measurements remain pending on native ESP-IDF.

### Changed

- Clarified the separate authorization for generic EEPROM writes and
  explicit primary-cell provisioning. Generic cleanup now uses the backup
  activation constant for both its reserve and settle, still 10 ms.
- The PlatformIO package includes the native component and example and lists
  `espidf` in its metadata. PlatformIO `framework = espidf` builds remain
  untested. Package validation checks the component manifest and example
  files and excludes generated ESP-IDF files, repository instructions,
  prompts and audit reports.
- Author, copyright and contact metadata now consistently identify
  THYMOS Solution s.r.o., Jan Havelka and info@thymos.cz.

### Fixed

- After a failed primary-cell ensure, an ordinary EEPROM access (also the CLI
  command `eeprom`) cleared EERD and released the safety hold. The next
  automatic refresh could then load the stored C0 and enable charging of a
  primary cell. The same driver object now refuses ordinary EEPROM access with
  `EEPROM_CLEANUP_FAILED`, also across `end()`/`begin()`, until a later ensure
  or the explicit recovery job proves the required state. Active-only setters
  remain available.
- Edge, debounce and CLKOUT stop-delay updates can no longer re-arm a
  consumed ESYN one-shot. After interrupt guards pass, an armed ESYN ends
  a change with `BUSY` or a match with `OK`, both without writing. Configure
  these fields before arming synchronization.
- The autonomous HIL harness skips the EVI mutation test when ESYN is
  already armed. It verifies restored EVI settings before resetting the
  timestamp or re-enabling EIE.
- CLI help now shows the required values for `evi edge`, `evi debounce`
  and `evi overwrite`. Bare `evi` reads the configuration.
- Corrected the polling example and documentation of Status flag side
  effects, CLKOUT verification, EEPROM deadlines and Wire timeout reporting.
- The Arduino CLI accepts new commands after a pending operation finishes
  even if the USB receive queue was temporarily unavailable.
- The ESP32-S2 native console checks USB endpoint space before writing
  output or flushing a prompt. The native adapter now sleeps for the
  remaining EEPROM wait time if its initial delay ends early.
- Stop recompiling the Arduino framework on every PlatformIO build.
  `generate_version.py` now also runs as a `post:` script and adds the build
  time and commit to project sources only. Without the `post:` entry it warns
  and keeps the old global defines.

### Removed

- Completed ESYN prompt set and dated audit reports. Git history retains them.
- Redundant private driver checks and wrappers, unused test stubs and
  counters, and a dormant HIL transcript rewrite path.

## [3.1.0] - 2026-09-12

This release collects all development since v3.0.1. It adds explicit backup
charging policy and persistent-access recovery, completes the cooperative
EEPROM timing and result contracts, hardens the example transport and HIL
validation, and consolidates maintained documentation.

**Migration from 3.0.1**

Rebuild the library and all consumers together. `Config` appends
`primaryCellI2cTimeoutMs`, and `SettingsSnapshot` appends that timeout plus
`persistentAccessStateUnproven`. Existing aggregate initializers retain their
meaning, but binary layouts change, including the driver's private job storage.
Existing backup-switch and trickle-charge method signatures remain available;
explicit charging intent uses separately named policy methods.

### Added

- `BackupChargePolicy` and explicit-policy setters for changes that can enable
  charging. The default rejects enabled BSM with nonzero TCM; requesting an
  unchanged backup mode remains a no-write success.
- `startPersistentAccessStateRecoveryJob()` and its typed report restore and
  prove caller-selected active C0 and cleared EERD without an EEPROM command.
  `SettingsSnapshot::persistentAccessStateUnproven` exposes the recovery need.
- `Config::primaryCellI2cTimeoutMs` independently bounds primary-cell ensure
  callbacks to 1..5 ms instead of silently clipping the ordinary timeout.
- `isOrdinaryJobBusy()` and `isEepromPollable()` select the correct polling
  surface. Completed ordinary-job status and typed results survive generic
  persistence, which now owns independent fixed storage.
- Native coverage for impossible states, callback caps, timeout extrema,
  clockless operation, clock wrap, cleanup failures, protected ranges, and
  terminal-callback CLI input. Host regression tests cover semantic checkers
  and complete HIL framing, payloads, and health snapshots.
- A per-job callback-cap table checked by native fault matrices. No-wait jobs
  retain their fixed transfer-count bounds without a new scheduling deadline.

### Changed

- `begin()` always validates `eepromTimeoutMs` in 10..250 ms, even with generic
  writes disabled, so explicit persistent-access recovery remains available.
- Unproven access state survives `end()`/`begin()` and callback rebinding on the
  same object. Detailed statuses and restoration snapshots reset; applications
  must retain needed diagnostics and explicitly prove recovery before new
  persistence or primary-cell ensure.
- Default deadlines are 200 ms for calendar snapshots and coherent temperature,
  700 ms for verified calendar set, 500 ms for backup switching, 4000 ms for
  direct EEPROM reads, and 6000 ms for direct EEPROM writes. Generic item
  budgets retain a 4000 ms floor and grow to 5323 ms at maximum supported
  callback/EEPROM timeouts. Owner scheduling gaps consume timed budgets.
- `setTime()`, `setUnix()`, `writeRegister()`, `writeRegisters()`, and
  `writeUserRam()` return `BUSY` while ordinary work or queued/active generic
  persistence is pending. Serialized single-transfer reads remain available.
- The CLI keeps pending ownership after one 15-second diagnostic. Busy input
  is discarded in at most 256-byte batches, including queued commands, partial
  tails, and bytes arriving during the terminal callback.
- Verification uses maintained portability, ABI/version, and package checks.
  Guards cover public enums/constants/defaults, allowed health-update owners,
  and cooperative calls across inline, qualified, and cross-file helpers.
- Documentation now consolidates software/HIL verification, preserves vendor
  PDFs and protocol rationale, and distinguishes callback duration bounds from
  exclusive operation deadlines. Doxygen groups APIs by feature; maintained
  guides explain result lifetimes, enum-to-register mappings, and restoration.

### Fixed

- EEPROM admission accounts for both READ_ONE waits and the complete first-byte
  callback sequence without a clock hook. At 5 ms I2C and 100 ms EEPROM
  timeouts, read/write minima are 298/518 ms with a clock or 398/648 ms without
  one. READ_ONE polling leaves time for the data read within its phase.
- A dispatched WRITE_ONE reserves bounded busy polling, direct durability
  proof, and cleanup after the mutation cutoff. Ambiguous writes are never
  replayed, and successful readback preserves the original callback failure.
- Recovery and cleanup continue direct C0/EERD restoration after ready-read
  failures or phase expiry while the whole-operation budget remains. Observed
  pre-existing EERD and abandoned cleanup set the latch; exact restoration
  clears it even if an auxiliary check or later activation settle fails.
- Single-transfer mutators cannot interleave with cooperative jobs; verified
  calendar readback checks weekday rollover. Alarm reset-date handling and
  generic EEPROM poll caps follow the documented silicon/timeout bounds.
- Invalid password spans fail closed, and the native fake rejects indirect
  password commands. The legal public direct-read burst remains 46 bytes.
- The ESP32 example adapter uses the selected Wire capacity (64-byte fallback),
  discards partial staging, and emits bounded address-only cleanup. Zero/short
  reads report `I2C_ERROR` with the received count because Wire does not expose
  the backend cause; they cannot imply an address NACK. Short reads preserve
  the caller's output buffer.
- Startup bus clearing uses open-drain pins, bounds SCL stretching, and rejects
  lines that remain LOW. Failure releases both pins. Scanning no longer clears
  USB transmit buffers redundantly; probe order and bus timing are unchanged.
- The exhaustive HIL harness preserves active and durable C1 independently,
  including PORIE/VLIE, and proves equal/changed/restored write counts through
  direct persistent readback.
- The host runner requires full command writes, response framing, payloads,
  stress counters, and every health row. It flushes live transcripts, stops
  on first failure, and takes observational health snapshots only with intact
  framing. Expected fixture errors cannot conceal unrelated failures; zero
  exit status may still include UNKNOWN checks.
- Fixed-layout build-time parsing removes `sscanf`; existing error ordinals
  are explicit, and version-code component limits prevent numeric collisions.
- CLI argument/whitespace handling, diagnostic command naming, and scanner
  coverage agree with maintained contracts. Generated documentation links and
  release comparisons resolve to maintained pages or actual published tags.

### Removed

- Completed audit/resolution files and the historical HIL campaign report.
  Reusable procedures, protocol decisions, and evidence limits are retained in
  maintained guides; prior reports remain in Git history. Source/package checks
  reject completed audits, prompts, extracted notes, and reports.
- Duplicated verification command lists and superseded source-order/prose
  checkers; the verification guide is the shared CI command reference.

## [3.0.1] - 2026-08-05

### Added

- Native coverage for shared job-status reporting and the active-only
  backup-switch interrupt setter/getter, including output preservation on
  transport failure.
- A reusable `esp32s3hil_persistence` environment for two-cycle configuration
  EEPROM HIL: stage typed alternate settings, verify persistent and active
  bytes after reboot, restore the exact original bytes, and verify them after a
  second reboot.
- Physical main-power-loss evidence with primary-cell RTC retention,
  backup-switch flagging, application reboot, and post-return stress coverage.
- Configuration persistence evidence across two additional physical
  main-power cycles, including exact C0-C5 verification and restoration.

### Changed

- Public documentation now has one maintained index, an accurate direct and
  indirect memory map, non-overlapping cooperative examples, wrapper-based
  Windows verification commands, and a concise current HIL evidence summary.
- The documentation/package contract now validates maintained release content
  instead of preserving completed prompt phases and point-in-time audit text.
- Device-free HIL help, parser self-test, and dry-run no longer require
  `pyserial`; physical execution requires an explicit serial port.
- GitHub Actions now use current Node 24-based majors: Checkout and Setup
  Python v7, plus Cache v6. This removes the hosted runner's Node 20
  deprecation warnings.
- The PlatformIO pin now uses PIOArduino `55.03.311` with Arduino-ESP32
  `3.3.11` and ESP-IDF `5.5.5`. ESP32-S3 builds target the built-in N16R8
  definition (16 MB QIO flash and 8 MB octal PSRAM), and the bring-up CLI
  reports the runtime MCU, memory, Arduino core, and ESP-IDF versions. HIL
  firmware banners are port-neutral so evidence from a selected runtime port
  is not mislabeled. Windows installation guidance covers the longer bundled
  header paths in the new framework package.
- Public and supporting documentation now describes the timer-zero restore
  contract, per-lifecycle callback health counters, current HIL evidence, and
  the distinction between direct registers and indirect user EEPROM.
- Doxygen input is limited to maintained public documentation, treats emitted
  documentation errors as build failures, and no longer duplicates the
  manifest version. Release checks now validate version agreement dynamically
  instead of hard-coding `3.0.0`.
- The duplicated timed read/write transport deadline bookkeeping now uses one
  shared preparation and completion path.

### Removed

- Completed AI prompt suites, superseded dated audit/implementation reports,
  duplicated extracted device notes, transcript-like HIL excerpts, and old
  hardware campaigns from the maintained release tree. All remain recoverable
  from Git history and, where applicable, prior release tags.
- Obsolete v1.1 build output and the superseded managed-driver proposal from
  the repository root, plus an unused signed-integer parser from example glue.

### Fixed

- Doxygen now documents the namespaced driver class instead of creating a
  bogus global class page, and explicitly disables host-dependent Graphviz
  output so CI and local builds behave consistently.
- CI now runs the device-free HIL parser self-test and dry-run. The strict host
  build also no longer reports signed-to-unsigned conversion at date rollover.
- Library packaging now excludes local `dist/` and `tmp/` trees so generated
  archives cannot be nested inside published packages.
- Ignore and exclude the bare ESP-IDF component manifests that PIOArduino can
  generate at the project root while its framework package is being repaired;
  this Arduino-only library does not publish those transient files.
- `WaitMsFn` now explicitly requires the full requested monotonic wait. The
  ESP32 example and HIL adapters add one scheduler guard tick so vendor settle
  intervals cannot be shortened by Arduino-ESP32's tick-relative `delay()`.
- The configuration-persistence HIL harness now reapplies and proves the
  primary-cell active C0 startup state after every backup-powered return before
  comparing or restoring the remaining configuration bytes. The reconciliation
  must issue zero additional persistent writes.
- A disabled timer can now use the vendor-defined non-running zero preset, so
  `getTimer()` output from a valid inactive device can be restored exactly;
  enabling the timer with a zero preset remains rejected before I/O.
- Doxygen and example comments now accurately describe cached poll results,
  transport-callback health accounting, EEPROM state, and application-owned
  board pins.

## [3.0.0] - 2026-07-17

### Added

- Canonical factory-delivery constants for PMU/CLKOUT configuration bytes and
  native regression coverage for active-only refresh loss, C0-only CLKOUT
  enable persistence, and exact C0/C2/C3 full-configuration persistence.
- A reusable `esp32s3hil` environment and autonomous real-device harness for
  lifecycle, calendar, RAM, control, persistent-read, bounded EEPROM-write,
  health-state, and restoration coverage.

### Removed

- Password credentials, protection-management APIs, authentication state,
  address-list persistence machinery, and their fake/test workflows. The full
  silicon register constants remain for reference; both password ranges now
  fail closed before I/O.
- Unchecked public BCD conversions, dead lifecycle fields/states, and the
  saturating lifetime-counter implementation.
- The synchronous/generic backup setter, generic-register classification for
  staged periodic/CLKOUT/temperature jobs, and superseded partial-failure and
  separate timer-byte state paths.
- The misleading `isOnline()` Boolean, the CLI's local truncating line reader,
  permissive numeric parsers, unconditional EEPROM poll, and inferred parallel
  job owner.
- Unused example-only transport, bus, and health facades; the duplicate scanner
  recovery path; dead logging/style and native-stub helpers; the unused HIL
  compatibility timeout; the redundant native environment alias; and a
  project-specific dependency-header generator that did not belong to this
  library.
- Obsolete `TS_OVERWRITE_BIT`, `PMU_CLKOUT_DISABLE`, and `VERSION_INT`
  compatibility aliases; use the canonical vendor bit names and
  `VERSION_CODE`.

### Changed

- Transport callbacks now have a closed I2C-only status domain and explicit
  attempted-transfer evidence. Cooperative transfers clip timeouts, check the
  earliest exclusive deadline again at completion, and conservatively charge
  the supplied timeout when no clock hook exists. Multi-transfer admission now
  rejects budgets that cannot dispatch every required callback under that
  accounting, with zero I/O.
- `end()` now performs unconditional zero-I/O teardown, and live driver objects
  are noncopyable and nonmovable.
- Public weekday/build/Unix conversions now return `Status`, validate the full
  supported domain, and preserve output arguments on failure.
- Generic persistence derives its cleanup reserve from six callback bounds plus
  ready/settle time; health lifetime counters wrap to zero after `UINT32_MAX`.
- Backup-mode configuration is now a four-callback cooperative job with
  explicit PMU encoding/readback, BSIE admission, readback-only reconciliation,
  and 2 ms/10 ms activation not-before boundaries.
- Timer, periodic-update, CLKOUT, and temperature-event configuration now use
  distinct bounded state owners and return `ConfigurationJobReport` evidence
  for requested, safe-disabled, unchanged, or unknown terminal state.
- `tick()` now returns the exact one-instruction EEPROM polling result.
- Persistent typed results and generic queue diagnostics now retain forward
  operation failure, cleanup failure, durable proof, and partial progress as
  separate evidence.
- The Arduino-ESP32 3.2.0 example platform is pinned. Its Wire adapter applies
  one complete-callback deadline, restores the previous Wire timeout, and
  returns only the transport callback's closed I2C status domain.
- The example CLI now has one overflow-discarding reader, strict range-checked
  tokens, exact argument counts, and one fixed pending owner through ordinary
  jobs and optional EEPROM persistence.
- Probe documentation now describes address-`0x51` Status communication rather
  than presence or identity. Version metadata is generated as `3.0.0` for the
  breaking v3 integration surface.
- Cooperative terminal handling, configuration-result retrieval, register-bit
  access, persistent evidence, cleanup-reserve calculation, and CLI diagnostic
  formatting now reuse their existing single owners instead of parallel
  bookkeeping.

### Fixed

- ESP32 example I2C initialization now supplies the requested clock to the
  single `Wire.begin()` call. This avoids a live ESP32-S3 bus being rejected
  when a redundant follow-up `Wire.setClock()` reports failure.
- Intensive HIL runner expectations now distinguish synchronous four-byte RAM
  completion from the full 16-byte cooperative RAM job's terminal wording.
- Destructive HIL primary-cell coverage now requires semantic success and
  cleanup proof, verifies the same-lifecycle admission latch, and confirms
  level/off/level cooperative transitions with the trickle charger disabled,
  plus final primary-profile preservation after the mutation mix.
- EEF/CLKF/BSF clearing now uses one two-state W0C owner with fixed preservation
  payloads, preventing a neighboring flag asserted between polls from being
  erased.
- Invalid callback statuses can no longer leave a cooperative engine stuck,
  post-callback deadline overruns cannot report success, `recover()` caches the
  same address-NACK mapping it returns, and impossible states return
  `INTERNAL_STATE_ERROR` with bounded persistent cleanup where required.
- Persistent whole-deadline handling now preserves a higher-precedence
  transport-contract or callback-timeout failure instead of replacing it with
  a generic operation timeout.
- Live timer/alarm/EVI/backup reconfiguration now checks TIE/AIE/EIE/BSIE before
  mutation. Periodic UIE now consistently means update-event enable: UIE=0
  creates neither a new UF nor the INT event.
- Ambiguous staged writes are never replayed; post-mutation failures enter one
  operation-specific bounded safe-state or backup reconciliation owner, and
  configuration persistence is admitted only after requested-state proof.
- A later EEPROM access-state cleanup failure no longer erases established
  durable content proof or overwrites the first forward operation failure.
- Entering persistent cleanup now makes access-state proof mandatory, so a
  late or non-dispatched restore reports semantic `EEPROM_CLEANUP_FAILED`
  instead of degrading to an ordinary operation timeout.
- Short Wire staging now emits one bounded final STOP instead of leaking the
  transaction owner; Wire initialization reports `begin()`/`setClock()`
  failure instead of continuing.
- Cooperative RAM writes and all other asynchronous CLI operations now print
  terminal evidence only after completion, and unset timestamp blocks no
  longer print a fictitious zero date.
- CLKOUT verification now checks all four implemented active-configuration
  bytes without an out-of-range mismatch lookup and reports the exact first
  mismatching expected/observed byte.
- The example scanner now restores the application Wire timeout after its
  bounded scan, and CLI health-rate formatting widens the independent wrapping
  counters before summing them.
- CLI/HIL timer input now enforces the public 1..4095-tick range, and HIL RAM
  checks require terminal success rather than accepting admission text.
- The CLI retains EEPROM ownership after an item-level failure while later
  fixed-queue entries remain, preventing untracked persistence work.
- Maintained weekday, Status-write side-effect, callback-timeout, presence,
  health-counter, README polling, and cross-phase documentation now match the
  implemented v3 contracts.
- CLKOUT documentation now distinguishes the factory-delivery 32.768 kHz
  output from later EEPROM-restored power-on state, names the exact persistent
  bytes for each setter, and records the POR/24-hour refresh and VBACKUP-low
  behavior from Application Manual Rev. 1.3.

## [2.0.0] - 2026-07-14

### Added

- Typed PORF/VLF evidence in status-first calendar snapshots and semantic
  persistent-target/active-target proof in primary-cell reports.
- Status-first calendar snapshot and verified set/invalid-flag-clear jobs with
  fixed typed result storage, instruction budgets, deadlines, and ambiguous
  write reconciliation.
- Explicit configuration/user EEPROM read jobs, verified bounded user EEPROM
  writes, and typed password/protection evidence.
- `ensurePrimaryCellConfiguration()` as the sole synchronous multi-callback
  operation, with exact C0 policy, once-per-lifecycle admission, bounded
  yielding waits, durable verification, and safety cleanup reporting.
- Typed periodic-update, timer/event/clock interrupts, temperature events,
  complete CLKOUT, independent trickle-mode/resistance, STOP, synchronization,
  and general-purpose-bit coverage.
- Typed clock-output interrupt flag inspection and cooperative W0C-safe clear.
- Typed hundredths, PORIE/VLIE, EVI synchronization/CLKOUT-delay readback, and
  hardware EEbusy/EEF inspection plus guarded stale-EEF clearing.
- Two-sample cooperative temperature reads with explicit incoherence errors,
  plus typed THF/TLF inspection and combined clearing.
- Protocol-faithful native fake with separate active and persistent state,
  EEPROM command timing, W0C semantics, read/status/ambiguity transfer evidence,
  owner-side read-retry timing, bounded logs, and fault injection.

### Changed

- Calendar weekday values are user-assigned: every value `0..6` is accepted
  without Gregorian-date agreement, and setters preserve the supplied value.
- `begin()` is now passive and performs zero I2C/wait callbacks; `probe()` is
  the explicit raw presence check and `recover()` is one tracked read-only
  health re-probe.
- OFFLINE is observational and no longer suppresses an explicitly requested
  transport operation.
- Ordinary multi-transfer setup work uses the cooperative job/EEPROM engines;
  caller budgets of `0`, `1`, or `N` are honored.
- Generic persistence now uses safe PMU/EERD access, compare-before-write,
  write-one only, adaptive direct-read proof, durable verification, minimum
  waits measured after callback completion, intended-active-mirror restoration,
  verified cleanup, and hard-deadline cleanup-failure evidence.
  Cleanup failure cancels later queued entries; update-all/refresh-all are not
  used.
- Ordinary generic-persistence item failures now remain the observable batch
  status while later queued entries can be advanced; a new batch resets it.
- Raw register access is restricted to reviewed direct read/write allowlists.
- Misleading `REG_EEPROM_*` aliases for active C0-C5 mirrors were removed;
  active-only register names are now explicit.
- The CLI example starts with passive begin plus explicit probe, keeps generic
  persistence disabled, and requires the exact command
  `primary-cell ensure CONFIRM-PRIMARY-CELL` for provisioning.
- Destructive HIL execution now requires and records fresh port/module,
  primary-cell chemistry, power, possible-C0-write, and backfeed scope.

### Removed

- `Config::backupMode`, lifecycle PMU application, and the unsafe
  `setPrimaryBatteryBackupDefaults()` helper.

### Fixed

- GitHub Actions CI now runs for version-tag pushes as well as `main` pushes,
  so each release tag receives checks against its exact commit.
- Verified calendar set now writes the fixed Status payload `0xFC`, preserving
  UF/TF/AF/EVF that assert between its cooperative pre-clear read and write
  while retaining evidence of the unavoidable THF/TLF clear.
- Control 1/2/3, EVI, timer-high, PMU TCR/TCM, CLKOUT, alarm, TEMP_LSB, and
  EEPROM command encodings now match the vendor register tables.
- Calendar reads reject reserved bits and out-of-range weekdays; offset input
  outside the exact signed six-bit range is rejected instead of clamped.
- Timer readback rejects reserved high bits; password cleanup deterministically
  loads a credential distinct from both old and new references.
- Timer preset zero is rejected, C1 interrupt bits survive offset/CLKOUT
  updates, legacy CLKOUT frequency reads reject high-frequency mode, and a
  repeated EVI timestamp reset performs the required cooperative EVR 0-to-1
  transition.
- Password changes now persist and activate protection-disable before changing
  the reference, establish the new credential before protected cleanup, and
  lock only after cleanup and optional re-enable.
- Persistence-producing setters can now fill the fixed queue while its engine
  is idle; capacity is proven before active mutation, and coalescing uses the
  newest pending value so a later revert is not silently discarded.
- Primary-cell cleanup reports retain the specific `SETTLE` failure stage
  instead of flattening a level-switch settle timeout to generic cleanup.
- Primary READ_ONE/WRITE_ONE completion deadlines now include their mandatory
  1/10 ms waits, and direct persistent-read failures report the correct stage.
- Primary-cell callback admission now preserves the full cleanup reserve,
  records command attempts only at dispatch, stops after late callbacks,
  classifies prepare/READ_ONE/EEF failures exactly, and readback-classifies an
  ambiguous active-PMU write before any safety cleanup mutation.
- Trusted level-switch settling is measured from verified target-C0 readback;
  guarded Status clearing preserves unnamed lower-six flags that assert between
  its cooperative read and write callbacks.
- The native fake preserves the read-only TEMP_LSB temperature fraction and
  ignores EECMD presented while EEbusy, matching the vendor behavior.
- Cooperative hard deadlines now remain active when their wrap-safe value is
  exactly zero and are refreshed between callbacks in larger-budget polls.
- Generic EEPROM polling now refreshes elapsed time between callbacks, keeps
  the minimum accepted busy-poll window usable after the mandatory 10 ms wait,
  reconciles post-write EEF through direct readback, and reports only proven
  bytes after a partial persistent read.
- Queued C0..C5 persistence now restores and verifies the requested active
  mirror, including when an earlier active-write callback was acknowledged but
  ignored.
- Verified calendar writes preserve the caller weekday, retain readback proof for
  an ambiguous Status write, and expose complete partial-result evidence.
- Alarm date zero now restores the vendor-deactivated comparator state; all-AE
  every-minute behavior is documented and covered.
- CLKOUT reconfiguration now retains FD/HFD, stops direct output before changing
  frequency/mode, and rejects enabled/active interrupt-controlled output before
  mutation. Temperature configuration stages detection around independent
  threshold changes, and offset conversion uses the exact nominal step.

## [1.6.0] - 2026-06-29

### Added
- Hardware-in-the-loop CLI runner for bounded RTC validation and opt-in destructive soak scenarios.
- Maintained HIL summary report under `docs/reports/HIL_SUMMARY.md`; raw runner transcripts and generated step logs are not kept in the repository.
- Documentation/package contract validation for source trees and packaged archives.

### Changed
- `Config::enableEepromWrites` now defaults to `false`; EEPROM persistence is explicit opt-in for configuration changes.
- Core health timestamping no longer falls back to Arduino `millis()` when `Config::nowMs` is unset.
- Documentation was simplified into maintained `docs/README.md`, `docs/ARCHITECTURE.md`, `docs/DEVICE_REFERENCE.md`, and `docs/IDF_PORT.md`; vendor PDFs moved under `docs/reference-pdfs/`, while compact source-derived chip notes remain under `docs/extracted-md/` for traceability.
- Package exports now exclude raw HIL runner JSON, stdout/stderr captures, PID files, and generated runner transcripts.

## [1.5.0] - 2026-05-14

### Added
- Backup PMU helpers for reading and setting backup switchover mode, plus primary-cell defaults that select level switching and disable the trickle charger.
- CLI `backup` command to show PMU/validity state and apply the usual primary-cell time-retention setup.
- `SettingsSnapshot` struct for reading cached configuration, EEPROM state, and health counters without I2C.
- `getSettings(SettingsSnapshot&)` method to populate a settings snapshot.
- `Status::is(Err)` method for type-safe error code comparison.
- `Status::operator bool()` explicit conversion for concise success checks.
- `readRegisters()` and `writeRegisters()` public block-register access methods.
- Native coverage proving latched `OFFLINE` blocks normal I2C operations without touching the bus while `recover()` remains the explicit recovery path.

### Changed
- Doxyfile project metadata now matches `library.json`.
- Reference documentation now uses human-readable vendor PDF names.
- Explicit recovery bypass internals now use the shared `ScopedOfflineI2cAllowance` / `_reassertOfflineLatch()` procedure so failed recovery attempts that begin from `OFFLINE` keep the latch asserted.
- Low-level register access now rejects undocumented address ranges, wraparound blocks, and invalid buffers before dispatching to I2C.
- Transport validation/configuration errors are excluded from driver health counters while EEPROM `IN_PROGRESS` remains a successful in-flight state.
- Health behavior is now standardized on latched `OFFLINE`: normal public I2C operations and EEPROM `tick()` work return/hold off without touching I2C until `recover()` succeeds.

### Fixed
- `begin()` now rejects invalid `BackupSwitchMode` enum values instead of silently treating them as backup-off configuration.
- `getAlarmConfig()` now accepts the documented POR alarm state where `AE_D=0` and Date Alarm is `00h`, preventing the safe self-test from failing on a reset/default RTC.

## [1.4.1] - 2026-04-05

### Changed
- README now correctly describes the current public EVI surface as configuration support rather than exposed timestamp readout.
- README configuration and API tables now include the current health/recovery accessors, timing hooks, validity-flag helpers, and `offlineThreshold`.
- Top-level Doxygen and README version examples now match the current release-prep state and avoid overstating capabilities.

## [1.4.0] - 2026-04-03

Includes earlier development work that was not separately published.

### Added

- Granular I2C transport status codes: `I2C_NACK_ADDR`, `I2C_NACK_DATA`, `I2C_TIMEOUT`, and `I2C_BUS`.

- `inProgress()` convenience method on `Status` struct.
- `CommandHandler.h` example helper for serial command parsing (`cmd::readLine`, `cmd::match`, `cmd::parseInt`).
- `HealthDiag.h` example helper with verbose health diagnostics, color-coded output, snapshots, diffs, and `HealthMonitor` class for continuous monitoring.

### Changed

- Removed the unnecessary `Wire` library dependency from metadata.
- `RV3032/RV3032.h` now exposes `Version.h`, keeping version constants available from the canonical public include path.
- Updated the example transport adapter to treat `timeoutMs` as advisory and leave bus-timeout ownership with the application.
- Aligned README configuration and documentation references with the current RV3032-C7 API and shipped docs.

- `I2cScanner.h`: standardized to `LOG_SERIAL` macro, added common address hints for all supported devices.
- `Log.h`: added `LOGV` runtime-verbose macro, ESP32-S3 USB CDC delay in `log_begin()`.

## [1.3.0] - 2026-03-01

### Changed
- Updated portability documentation and public-header documentation to match current behavior and API surface.

### Removed
- Obsolete template documentation files superseded by current docs and standards.

## [1.2.2] - 2026-02-28

### Added
- Unified bringup CLI support files under `examples/common/*` for consistent cross-library diagnostics and command flow
- CLI/timing contract check tools (`tools/check_cli_contract.py`, `tools/check_core_timing_guard.py`)
- `docs/UNIFICATION_STANDARD.md` with shared unification conventions

### Changed
- `examples/01_basic_bringup_cli` help and command output style aligned to the common I2C CLI appearance
- Repository test/CI profile aligned with the wave-based unification quality gates

### Fixed
- Release metadata and changelog links synchronized to the `v1.2.2` release

## [1.2.1] - 2026-02-22

### Fixed
- **Critical**: Undefined behavior in `readTemperatureC()` from left-shifting negative signed value; replaced with unsigned arithmetic and explicit 12-bit sign extension
- `setTime()` called `computeWeekday()` before validating inputs, risking garbage computation when month=0
- `_totalFailures` / `_totalSuccess` counters silently wrapped to 0 instead of saturating at `UINT32_MAX`
- `clearPowerOnResetFlag()` / `clearVoltageLowFlag()` used magic numbers instead of named bit constants
- `binToBcd()` produced corrupt BCD for values > 99; now clamps defensively
- `unixToDate()` accepted timestamps before year 2000, producing dates rejected by `setTime()`

### Changed
- `setAlarmTime()`, `setAlarmMatch()`, `getAlarmConfig()` now use burst I2C reads/writes instead of 6 individual transactions each

## [1.2.0] - 2026-01-20

Includes the initial implementation and earlier development work that were
not separately published.

### Added

- EEPROM write statistics: `eepromWriteCount()`, `eepromWriteFailures()`, `eepromQueueDepth()`
- Driver health tracking with `DriverState` (READY, DEGRADED, OFFLINE)
- Health diagnostics: `state()`, `consecutiveFailures()`, `totalFailures()`, `totalSuccess()`
- Recovery API: `recover()` for manual device recovery after failures
- Probe function for diagnostic checks without affecting driver health
- `_beginInProgress` flag for proper initialization state management

- Non-blocking EEPROM commit state machine (tick-driven) with `isEepromBusy()` and `getEepromLastStatus()`
- Status/validity helpers: `readStatusFlags()`, `readValidity()`, `clearBackupSwitchFlag()`
- Conversion helpers: `bcdToBinary()`, `binaryToBcd()`, `unixToDateTime()`, `dateTimeToUnix()`
- Host-side unit tests with a native test environment and CI job

- Complete RV-3032-C7 RTC driver implementation
- `begin(Config) -> Status`, `tick(now_ms)`, `end()` lifecycle API
- Time/date operations: `readTime()`, `setTime()`, `readUnix()`, `setUnix()`
- Unix timestamp support with automatic date conversion
- Alarm functionality: configurable time matching and interrupt output
- Periodic countdown timer with programmable frequency
- External event input (EVI) with debouncing and timestamping
- Programmable CLKOUT output (32.768 kHz to 1 Hz)
- Frequency offset calibration in PPM (+/-200 ppm range)
- Built-in temperature sensor reading (+/-3 degC accuracy)
- Battery backup modes: Off, Level (threshold), Direct (immediate)
- EEPROM persistence for configuration (optional, off by default)
- Status error model with detailed error codes
- Static utility functions: `isValidDateTime()`, `computeWeekday()`, `parseBuildTime()`
- Interactive CLI example (`01_basic_bringup_cli`) demonstrating all features
- Comprehensive Doxygen documentation in public headers
- Auto-generated version constants from library.json
- GitHub Actions CI for ESP32-S2 and ESP32-S3

### Changed

- Improved health tracking architecture with tracked vs raw transport wrappers
- Enhanced `begin()` and `recover()` to properly track I2C failures
- Reduced EEPROM write timeout for improved performance
- Disabled verbose mode by default in examples

- Added `eepromNonBlocking` config option (default true)
- EEPROM writes can return `BUSY` when a commit is already in progress
- CLI example includes validity and backup switchover helpers

### Fixed

- Initialization state management during `begin()` execution
- Health tracking now correctly excludes validation errors

[Unreleased]: https://github.com/janhavelka/RV3032-C7/compare/v3.1.0...HEAD
[3.1.0]: https://github.com/janhavelka/RV3032-C7/compare/v3.0.1...v3.1.0
[3.0.1]: https://github.com/janhavelka/RV3032-C7/compare/v3.0.0...v3.0.1
[3.0.0]: https://github.com/janhavelka/RV3032-C7/compare/v2.0.0...v3.0.0
[2.0.0]: https://github.com/janhavelka/RV3032-C7/compare/v1.6.0...v2.0.0
[1.6.0]: https://github.com/janhavelka/RV3032-C7/compare/v1.5.0...v1.6.0
[1.5.0]: https://github.com/janhavelka/RV3032-C7/compare/v1.4.1...v1.5.0
[1.4.1]: https://github.com/janhavelka/RV3032-C7/compare/v1.4.0...v1.4.1
[1.4.0]: https://github.com/janhavelka/RV3032-C7/compare/v1.3.0...v1.4.0
[1.3.0]: https://github.com/janhavelka/RV3032-C7/compare/v1.2.2...v1.3.0
[1.2.2]: https://github.com/janhavelka/RV3032-C7/compare/v1.2.1...v1.2.2
[1.2.1]: https://github.com/janhavelka/RV3032-C7/compare/v1.2.0...v1.2.1
[1.2.0]: https://github.com/janhavelka/RV3032-C7/releases/tag/v1.2.0
