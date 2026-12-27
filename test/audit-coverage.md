# RV3032-C7 audit review and test coverage

Reviewed [`main` at baed986](https://github.com/janhavelka/RV3032-C7/tree/baed986a3339da97110dddf10b4d393650b9fd93) on 2026-12-27.

**Keep one open functional finding, December #1 (medium).** An unrelated
write can re-arm one-shot synchronization. The repeated clock adjustment
requires a later qualifying input. No archived finding warrants reopening
as a current functional defect.

The [December report](../docs/functional-audit-2026-12-25.md) contains one finding.
Its driver, headers, examples and tests are unchanged since `d414842`.
The tables below also check the [July register](#july-functional-audit),
[v3.0.1 audit](#v301-code-audit) and [September follow-up](#september-follow-up).
The 77 archived entries count each of the six E7 and thirteen C7 subitems
separately. The 8 initial resolution checks and 22 September checks revisit
some of the same defects and are listed separately.

| How to use this review | Result |
|---|---|
| Reject an incorrect claim, count or proposed fix (8) | C7.3, C7.4, F9, F10, E3, E7.4, D1 and D4. Each row says which part failed verification. |
| Narrow an overstatement (18) | H-03, M-04, L-02, C1, C3, C4, C5, C6, C7.6, C7.8, C7.12, F4, E1, E2, E5, E7.3, D11 and D15. The evidence supports only part of each claim. |
| Keep a historical fix | A **Fixed** row describes a valid problem on its baseline with a correction in the reviewed revision. |
| Track separately | F3 still has shared timing constants in generic cleanup. D3 still needs more precise wording about EEPROM authorization. Neither demonstrates a current functional failure. |

## December #1 · A consumed ESYN request can be written back

**Keep, medium.** With VDD present, an application arms ESYN. A setter reads
EVI Control (`0x15`) while ESYN is still set. An external event consumes the
request and the device clears bit 0. The setter then writes the old bit back
and returns `OK`. This requires neither a second bus owner nor an I2C error.

[The register mask](../include/RV3032/CommandTable.h#L411-L418) is `0xF1`.
The [read and write states](../src/RV3032.cpp#L1093-L1180) retain every
implemented bit outside the requested field. [Edge and debounce](../src/RV3032.cpp#L3982-L4004)
first read Control 2. [CLKDE](../src/RV3032.cpp#L4071-L4075) skips that guard.
`setEviOverwrite()` writes a different register. Explicit ESYN arm and
disarm deliberately replace bit 0.

### Independent reproduction

Use a fresh [FakeRv3032](test_native/FakeRv3032.h#L271-L275) per case.
Complete `setEventSynchronizationEnabled(true)` with EIE clear. Start the
listed setter and call `pollJob` with budget one until the transfer log
shows a read of `0x15` returning `0x01`. Clear just bit 0 in the fake before
the next poll to model consumption. Check both the outgoing byte and the
final register. Counts exclude setup.

| Setter with EIE clear | Polls through write | Wrote, returned OK | Value if consumption were preserved |
|---|---:|---:|---:|
| `setClkoutStopDelayEnabled(true)` | 2 | `0x81` | `0x80` |
| `setEviEdge(true)` | 3 | `0x41` | `0x40` |
| `setEviDebounce(EviDebounce::Hz64)` | 3 | `0x21` | `0x20` |
| `setClkoutStopDelayEnabled(false)` with CLKDE already clear | 2 | `0x01` | `0x00` |

With ESYN clear from the start, every setter left it clear. With ESYN
armed and no event, each preserved the pending request. With EIE set,
edge and debounce returned `BUSY` after one read and made no write.
Both CLKDE cases still replayed the consumed bit.

**Impact.** The [Micro Crystal Application Manual, Rev. 1.3, May 2023](https://www.microcrystal.com/fileadmin/Media/Products/RTC/App.Manual/RV-3032-C7_App-Manual.pdf#page=30)
§§3.12, 4.11, 4.17.1 and [4.21.3](https://www.microcrystal.com/fileadmin/Media/Products/RTC/App.Manual/RV-3032-C7_App-Manual.pdf#page=112)
distinguish event detection from interrupt signaling. EIE=0 does not
isolate the input. EVI is disabled in backup power. A later qualifying
event while re-armed can reset the lower prescalers and hundredths again.
The host probe establishes the write only. It gives no event frequency,
measured clock error or evidence of an extra seconds tick. The December 26
edit already qualifies this consequence correctly.

**Correction to the proposed fix.** Never force ESYN low on every update.
That would cancel a still-pending request. Skipping an unchanged field
avoids an unnecessary write. For a changed field, refusing the write when
ESYN was sampled high is a defensible policy, with an observable change to
callers. A quiet pin alone cannot satisfy that guard while ESYN remains high.
The caller would have to wait for consumption or explicitly disarm first.
The [native round trip](test_native/test_datetime.cpp#L7103-L7115)
and [HIL sequence](test_hil/main.cpp#L666-L706) currently expect
CLKDE to succeed while armed. A change to that contract must address both
and test the interleaving above. A second read alone leaves a new race window.

## July functional audit

The [July register](https://github.com/janhavelka/RV3032-C7/blob/c99fb037d7312c8542586348b3beb9fdb0983828/docs/reports/2026-07-14-full-library-functional-audit.md#finding-register)
assessed [`0e2eb0d`](https://github.com/janhavelka/RV3032-C7/tree/0e2eb0daee5809992cf3e05003f28d2218d69a9b).
The [closure matrix](https://github.com/janhavelka/RV3032-C7/blob/c99fb037d7312c8542586348b3beb9fdb0983828/docs/reports/2026-07-15-functional-hardening-closure-audit.md)
covers the same 19 IDs. The register retired password management from scope.
Current [native tests](test_native/test_datetime.cpp) cover the
following behaviors.

| ID | Verdict | Evidence and limits |
|---|---|---|
| H-01 | Fixed | `finishTrackedTransferBefore()` checks callback completion against the deadline. It can detect a late return but cannot preempt a blocked transport. |
| H-02 | Fixed | `TEMP_LSB_CLEAR_READ` uses a fixed write-zero-to-clear payload. The [neighbor race test](test_native/test_datetime.cpp#L4542) injects each intervening assertion. |
| H-03 | Narrow | Idle-only teardown was documented. It could strand work after loss of the owner. `end()` now abandons work locally with zero I/O and retains unresolved cleanup obligations. |
| H-04 | Fixed | Duplicating a pending write required polling both copies. [Copy and move are deleted](../include/RV3032/RV3032.h#L523-L527) and four compile-time assertions enforce this. |
| H-05 | Fixed | `BACKUP_WAIT_ACTIVATION` measures 2 ms for Direct or 10 ms for Level from write completion when leaving disabled mode (§§4.2.2–4.2.3). Physical retention remains unmeasured here. |
| M-01 | Fixed | `ConfigurationJobReport` distinguishes unchanged, requested, safely disabled and unknown states after staged failure. The [fault matrix](test_native/test_datetime.cpp#L8818) includes failed cleanup. |
| M-02 | Fixed | `exposePersistentEvidence()` separates operation evidence from cleanup. Typed and queued failures have [separate tests](test_native/test_datetime.cpp#L9612-L9906). |
| M-03 | Fixed | The false progress state required a callback returning a driver status. `normalizeTransportResult()` now enforces the six permitted transport outcomes. |
| M-04 | Narrow | The old void `tick()` dropped the immediate result. `getEepromStatus()` still exposed terminal evidence. Today `tick()` returns the one-instruction poll result. |
| M-05 | Documentation | The old wording implied interrupt-only control. UIE=0 suppresses new UF events (§4.9). A [test](test_native/test_datetime.cpp#L9276) distinguishes a previously latched flag. |
| M-06 | Hardening | TIE, AIE, EIE and BSIE guards now reject the relevant live changes before mutation. The guards address interrupt policy. December #1 concerns an event that can occur with EIE clear. |
| M-07 | Fixed | The old adapter ignored the callback timeout. `ScopedWireTimeout` applies remaining time and restores the previous value. Stub timing cannot prove a physical bus bound. |
| M-08 | Fixed | `Engine::readLine()` discards overlong lines, token parsers reject trailing input and `PendingOperation` serializes work. See the [invalid command tests](test_native/test_datetime.cpp#L10768). |
| M-09 | Contract corrected | Passive `READY` established no presence. `isOnline()` was removed. `probe()` checks address communication only and leaves health unchanged. |
| L-01 | Fixed | [CLI tests](test_native/test_datetime.cpp#L10834) check terminal RAM output and empty timestamps. The README polling examples sample time before use. |
| L-02 | Narrow | Public BCD and weekday utilities needed validation. The old Boolean Unix conversion already checked dates. Current [conversion tests](test_native/test_datetime.cpp#L4626) cover bounds and output preservation. |
| L-03 | Fixed | `_i2cWriteReadPresenceTracked()` maps address NACK before health bookkeeping. Success and failure totals wrap. Consecutive failures intentionally saturate. |
| L-04 | Hardening | No normal route to the impossible state was shown. [Injected invalid states](test_native/test_datetime.cpp#L1573-L1652) now give `INTERNAL_STATE_ERROR` and preserve cleanup obligations. |
| L-05 | Documentation | Binary and BCD agree for weekdays 0–6. The terminology caused no demonstrated misdecode. The public clearers now explain that every Status write clears THF and TLF, including late arrivals. |

## v3.0.1 code audit

The [original audit](https://github.com/janhavelka/RV3032-C7/blob/49ee81f1d04af8815ff19b67203d8fb6dc2f36d7/AUDIT.md)
used [`4c9ae36`](https://github.com/janhavelka/RV3032-C7/tree/4c9ae36244111238ca9bfbf7fa550fc9fe3a8f0a).
The [archived copy](https://github.com/janhavelka/RV3032-C7/blob/537f6e1dc9226a4a356d3a0f52c27801b661b470/docs/CODE_AUDIT.md)
already corrects F9. The [resolution record](https://github.com/janhavelka/RV3032-C7/blob/537f6e1dc9226a4a356d3a0f52c27801b661b470/docs/CODE_AUDIT_RESOLUTION.md)
contains further qualifications. The following tables use the original IDs.

### Core findings

I ran the same C++17 probe with the respective driver and fake at `4c9ae36`
and `baed986` for C1, C3, C7.3 and C7.6. Times below are in milliseconds.

| ID | Verdict | Evidence and limits |
|---|---|---|
| C1 | Narrow, fixed | Queue an offset, fail the first backup-job callback, then tick. The old typed result became unavailable immediately. Generic status went from `I2C_BUS` to `IN_PROGRESS` and only then to `OK` after draining. Today the typed error survives, with `BUSY` during queue ownership and `I2C_BUS` afterward. [Regression](test_native/test_datetime.cpp#L6011-L6065). |
| C2 | Fixed | A BSM change could activate nonzero TCM under VDD (§4.3). The [charge policy](test_native/test_datetime.cpp#L6140) guards both enabling transitions. An already-selected mode can succeed without writing. It gives no assurance that an existing charger is off. |
| C3 | Narrow, fixed | With no clock hook at 50, only verified set failed admission (250 < 350). Snapshot passed (100 = 2 × 50). Both failed at 60 and 100. Both now admit at 5, 50, 60 and 100 with [defaults 700 and 200](../include/RV3032/RV3032.h#L310-L311). |
| C4 | Narrow, fixed | Cleanup could leave EERD set or switching disabled. Dedicated ensure cleanup could help in specific cases. There was no general proof and recovery path. `persistentPostWriteReserveMs`, `persistentAccessStateUnproven` and [explicit recovery](test_native/test_datetime.cpp#L6295) address that gap. Expiry can still preclude restoration. |
| C5 | Narrow, fixed | Interleaved synchronous writes could disturb verification. The [write guard](test_native/test_datetime.cpp#L891) now rejects pending work. Reads remain available under application serialization. |
| C6 | Narrow, fixed | The hidden 5 ms ceiling was real. The separate [primary-cell timeout](../include/RV3032/Config.h#L162-L167) is 1–5 ms. An ordinary timeout above 5 alone says nothing about actual transfer time or final PMU state after failure. |
| C7.1 | Fixed | `VERIFY_CONTROL1` records proof before settling. [Settle expiry](test_native/test_datetime.cpp#L6528) preserves verified cleanup. |
| C7.2 | Hardening | Early addition could wrap at `SIZE_MAX`. Downstream validation already blocked the transfer. `validRegisterSpan()` now bounds length by subtraction. |
| C7.3 | Reject | The [original header](https://github.com/janhavelka/RV3032-C7/blob/4c9ae36244111238ca9bfbf7fa550fc9fe3a8f0a/include/RV3032/RV3032.h#L1693-L1700) expressly required polling for 16 bytes. Both probes returned `IN_PROGRESS` and then completed via `pollJob()`. |
| C7.4 | Reject | The [baseline rules](https://github.com/janhavelka/RV3032-C7/blob/4c9ae36244111238ca9bfbf7fa550fc9fe3a8f0a/AGENTS.md#L77-L79) allow fixed transfer bounds for no-wait jobs. The claimed 11 temperature callbacks exceed the [cap of 10](../include/RV3032/RV3032.h#L2130-L2149). The bound excludes caller scheduling gaps. |
| C7.5 | Hardening | Existing callers set the cutoff flag. No failed dispatch was demonstrated. `forwardMutationBoundary()` now checks the flag. |
| C7.6 | Narrow, getter fixed | Raw date `0x80` decoded to 1 and rewrote as `0x81` because AE_D stayed set. It now decodes to 0 with `matchDate=false`. [Setting date 0](../include/RV3032/RV3032.h#L1156-L1170) intentionally writes `0x00`. Restoring the match bits requires `setAlarmMatch()` too. POR `0x00` decoded to 0 in both versions. |
| C7.7 | Fixed | A Unix-seconds comparison missed a bad weekday. `acceptedVerifiedTime()` now checks weekday separately, allowing its increment only across midnight. [Mismatch test](test_native/test_datetime.cpp#L1227). |
| C7.8 | Narrow, fixed | A cap of 101 checks could shorten a long window when polled rapidly. Checks do not equal milliseconds at every cadence. Generic [busy polling](test_native/test_datetime.cpp#L3067) now allows `eepromTimeoutMs + 1` checks. |
| C7.9 | Hardening | Both public callers already bounded addresses. `validPersistentSpan()` also checks the private boundary. The proposed continuous C0–EA range wrongly included C6–CA. |
| C7.10 | Documentation | Year 00 is ambiguous after 2099. Mapping 2100 to 2000 differs by a full century. `readTime()` and `readUnix()` explain the range. `computeWeekday()` distinguishes out-of-domain years. |
| C7.11 | Maintenance | The redundant success branch had no behavioral consequence. `_updateHealth()` assigns `READY` directly. |
| C7.12 | Narrow | `parseBuildTime()` did use `sscanf`. No linked-size comparison substantiated the 10–20 KB estimate. It now parses fixed digits. |
| C7.13 | Maintenance | Reserved enum entries have no demonstrated failure path. Removing a name can break callers, but explicit later values need not change. [ABI checks](../tools/check_abi.py) preserve the slots. Redundant private state was removed. |

### Changes originally listed as fixed directly

| ID | Verdict | Evidence and limits |
|---|---|---|
| F1 | Fixed | `CLEANUP_WAIT_READY` retains a failed busy read and advances to active restoration while time remains. [Cleanup test](test_native/test_datetime.cpp#L6067). |
| F2 | Hardening | §§3.10 and 4.17 leave EVR replay ambiguous. `TS_CONTROL_RMW_MASK` and the staged overwrite mask prevent accidental reset requests. Actual timestamp loss was unproven. |
| F3 | Maintenance | Named backup constants cover dedicated operations. [Generic reserve](../src/RV3032.cpp#L54-L57) and [cleanup](../src/RV3032.cpp#L5720-L5722) still use the 10 ms EEPROM constant. Both intervals currently agree. No present timing shortfall was shown. |
| F4 | Narrow | Documenting `0x4C` helps. A [baseline test](https://github.com/janhavelka/RV3032-C7/blob/4c9ae36244111238ca9bfbf7fa550fc9fe3a8f0a/test/test_native/test_datetime.cpp#L3070-L3102) already computed the expected mask independently and tested TCM clearing. |
| F5 | Documentation | Backup setter, getter, interrupt and validity notes now distinguish charge gating, active readback, stale BSF and POR (§§3.8, 4.3, 4.14.1). |
| F6 | Documentation | `setStopEnabled()` distinguishes divided XTAL outputs from unaffected 32.768 kHz and HF selections (§§3.20.3, 4.21.1). |
| F7 | Documentation | `setTemperatureReference()` describes the readable thermometer adjustment. TREF leaves RTC compensation unchanged (§4.20). |
| F8 | Documentation | [Register definitions](../include/RV3032/CommandTable.h) distinguish C0 and CB, read-only EEbusy and EVI bits 3–1. The original constant values were correct. |
| F9 | Reject original fix | [Wire 3.3.11](https://github.com/espressif/arduino-esp32/blob/3.3.11/libraries/Wire/src/Wire.cpp) exposes a byte count from `requestFrom()`. Zero bytes cannot identify address NACK. [The adapter](../examples/common/I2cTransport.h#L258-L271) preserves `I2C_ERROR` and the count. |
| F10 | Reject | [CLKOUT enable](../examples/common/Rv3032Cli.cpp#L928-L971) is a single-register job without a typed configuration report. Renaming it could not recover missing evidence. The staged frequency command owns such a report. |
| F11 | Grammar | The old unsigned parser accepted a leading plus. `parseUnsigned()` now rejects both signs. The [token tests](test_native/test_datetime.cpp#L11420) enforce that choice. |

### Examples, tests and tooling

| ID | Verdict | Evidence and limits |
|---|---|---|
| E1 | Narrow, fixed | Short staging could transmit a prefix on release. No field occurrence was shown. [Release](../examples/common/I2cTransport.h#L108-L125) now flushes before STOP. The [stub](test_native/test_datetime.cpp#L11286-L11305) records zero payload bytes. |
| E2 | Narrow | The fixed 128 matched the supported core. AVR and SAMD were outside scope. `MAX_TRANSFER_BYTES` now uses the published buffer length with a 64-byte fallback. A 32-byte cap would reject a legal 46-byte burst. |
| E3 | Reject | Two Wire calls did not mean two physical transfers. [Pinned Wire](https://github.com/espressif/arduino-esp32/blob/3.3.11/libraries/Wire/src/Wire.cpp#L445-L548) defers `endTransmission(false)` until `requestFrom()`. An aborted read could send its pointer once on release, covered by E1. |
| E4 | Scope clarified | [The adapter](../examples/common/I2cTransport.h#L1-L22) declares Arduino-ESP32 S2/S3 and guards the implementation. Unsupported-core compilation was never a target requirement. |
| E5 | Narrow | Pending work intentionally blocks new commands. An indefinite driver hang was unproven. `reportPendingOverdue()` warns once after 15 seconds. Dropping ownership would orphan the job. |
| E6 | Test gap fixed | Only the fake accepted indirect access to excluded bytes. The [fake guard](test_native/FakeRv3032.h#L315-L324) and production span checks reject them separately. The claimed irreversible effect of any write to CA was unsupported (§§3.20.6, 4.22). |
| E7.1 | Test gap fixed | [Zero-budget polling](test_native/test_datetime.cpp#L768) checks both idle and active EEPROM work. |
| E7.2 | Test gap fixed | [Primary-cell tests](test_native/test_datetime.cpp#L4169-L4257) and the [failure matrix](test_native/test_datetime.cpp#L7560) assert write and verify stages. |
| E7.3 | Narrow | [Clockless admission was already tested](https://github.com/janhavelka/RV3032-C7/blob/4c9ae36244111238ca9bfbf7fa550fc9fe3a8f0a/test/test_native/test_datetime.cpp#L1272-L1289) at 5 ms. Missing coverage was the default and maximum combinations in C3. |
| E7.4 | Reject count | Two fixture-only cases were renamed. [The refresh test](test_native/test_datetime.cpp#L5440) exercises the real driver too. Test count alone cannot measure behaviors covered. |
| E7.5 | Observation | Zero default fake latency was intentional. Earlier tests already injected delays. Current [maximum transfer tests](test_native/test_datetime.cpp#L8650) exercise both clock configurations. |
| E7.6 | Test gap fixed | [Scanner output](test_native/test_datetime.cpp#L11400-L11418) now covers success, timeout and NACK. |
| E8 | Fixed | `1.0.100` and `1.1.0` would both encode as 10100. [Generation](../scripts/generate_version.py#L91-L101) now rejects minor or patch above 99. |

The five unnumbered CLI observations have separate outcomes in the
[shared CLI](../examples/common/Rv3032Cli.cpp).

| Observation | Disposition |
|---|---|
| Whitespace swallowed the prompt | Fixed. `poll()` redraws the prompt after a consumed line with no pending job. |
| EEPROM copy length | Hardening. `readUserEepromChunk()` checks bounds locally. No oversized driver return was demonstrated. |
| Extra RAM confirmation | Diagnostic fixed. `cmdReg()` identifies unsupported confirmation on a RAM write. |
| CLKOUT enum index | Hardening. `clkoutFrequencyName()` provides a fallback. No invalid public result was demonstrated. |
| Verbose mode | Help clarified. `printHelp()` names the three commands with extra output. |

### Documentation and repository findings

| ID | Verdict | Evidence and limits |
|---|---|---|
| D1 | Reject | `Version.h` was tracked at the baseline. [Git clean](https://git-scm.com/docs/git-clean) operates on untracked files. Removing a redundant ignore entry did not prevent loss of a tracked header. |
| D2 | Local only | Stale ignored HTML, caches and empty directories are local artifacts. Their historical contents cannot be verified from Git. |
| D3 | Documentation | [Security policy](../SECURITY.md) corrected the stale support range and NVS reference. `enableEepromWrites` gates generic persistence. Explicit [primary-cell ensure](test_native/test_datetime.cpp#L3593-L3615) can write C0 with that flag false. The policy should distinguish these operations. |
| D4 | Reject | [GitHub accepts linked account emails in most cases](https://docs.github.com/en/repositories/managing-your-repositorys-settings-and-features/customizing-your-repository/about-code-owners#codeowners-syntax). The old address's linkage was never established. [Current ownership](../CODEOWNERS) uses a handle. |
| D5 | Clarified | [Architecture](../docs/ARCHITECTURE.md#active-configuration-and-persistent-eeprom) distinguishes the complete C0–CA mirror range from supported C0–C5. The old subset was incomplete. |
| D6 | Corrected | [Counter lifetime](../docs/ARCHITECTURE.md#ownership-and-lifecycle) matches `_resetRuntimeState()` at lifecycle boundaries. |
| D7 | Editorial | The README now uses 50 ms and describes the project layout. A 5 ms example was legal. A historical HIL link can legitimately be pinned. |
| D8 | Editorial | [Vendor references](../docs/README.md#vendor-references) now follow main. A version-pinned manual was also valid for traceability. |
| D9 | Corrected | [IDF guidance](../docs/IDF_PORT.md) points to the [verification commands](../docs/VERIFICATION.md#software-verification), including the Windows wrapper. |
| D10 | Historical | Qualifying the old HIL summary by revision was useful. Editing release narration adds no physical evidence. |
| D11 | Narrow | [Contributor step 4](../CONTRIBUTING.md#quick-start) links the verification gate. Skipping local checks did not itself cause four CI jobs to fail. |
| D12 | Corrected | [Project instructions](../AGENTS.md) now reflect both example shells, common code, tests and tooling. |
| D13 | Clarified | [Manifest wording](../library.json) describes sensing and thresholds. Temperature compensation belongs to the silicon (§4.20). |
| D14 | Fixed | The [CI build matrix](../.github/workflows/ci.yml#L14-L20) includes both HIL environments. Compilation alone exercises no device. |
| D15 | Narrow | The BOM was removed. The generator was also mode `100644` at baseline. Direct execution already lacked executable permission. CI invokes Python. |

### Unnumbered review of repository checks

| Claim | Disposition |
|---|---|
| Ordered function slicing | Valid maintenance issue. The [old checker](https://github.com/janhavelka/RV3032-C7/blob/4c9ae36244111238ca9bfbf7fa550fc9fe3a8f0a/tools/check_core_timing_guard.py#L228-L249) depended on source order. Missing endpoints triggered an error, so silent failure was overstated. |
| Exact indentation, private enum order and test names | Real refactoring cost. [Portability](../tools/check_portability.py) and [ABI](../tools/check_abi.py) checks now focus on ownership, dependencies and public values. |
| Repeated deleted-name lists | Maintenance issue. Multiple scripts tracked historical names. The recommendation to remove every exclusion overlooked live package and portability boundaries. |
| CLI literal locked in a bug | Reject the alleged bug for F10. A brittle literal check did exist. Current transcript tests check observable output. |
| Fixed HIL result sentence | The check constrained edits to that text. It did not prevent recording another campaign separately. Current [verification guidance](../docs/VERIFICATION.md) keeps completed runs separate. |
| Constant-only cap checks | A table-length comparison checked internal consistency but could not establish runtime callback limits. Native timing, cleanup and impossible-state tests provide behavioral evidence. |
| Five reserve occurrences versus four owners | Reject. [Baseline source](https://github.com/janhavelka/RV3032-C7/blob/4c9ae36244111238ca9bfbf7fa550fc9fe3a8f0a/src/RV3032.cpp) contained one definition and four calls. |
| Script sizes and documentation repetition | Editorial estimates. No reproducible measure supported the claimed share of useful checks or duplicate prose. Keeping warnings beside hazardous APIs is reasonable. |
| Scratch data under `.pio` | Ignored local artifacts. No source defect or cleanup requirement follows from their presence. |

### First resolution review

The [eight follow-up gaps](https://github.com/janhavelka/RV3032-C7/blob/537f6e1dc9226a4a356d3a0f52c27801b661b470/docs/CODE_AUDIT_RESOLUTION.md#result)
concerned the initial fixes at `497a382`. They qualify the earlier findings.

| Item | Disposition on the reviewed revision |
|---|---|
| 1 | Fixed. `isJobBusy()` alone cannot choose the poller. [The owner test](test_native/test_datetime.cpp#L5974) uses the separate ordinary and EEPROM predicates. |
| 2 | Fixed. Defaulted arguments could change the member-function type. [Static assertions](test_native/test_datetime.cpp#L142-L154) check both legacy setters exactly. |
| 3 | Fixed. Observing pre-existing EERD creates a cleanup obligation. [Deadline tests](test_native/test_datetime.cpp#L6413) retain unverified state if restoration cannot start. |
| 4 | Fixed. [Auxiliary failures](test_native/test_datetime.cpp#L6067) remain observable without invalidating separately proven C0 and Control 1. |
| 5 | Fixed. [Recovery settle timeout](test_native/test_datetime.cpp#L6473) preserves proof of restored access state. |
| 6 | Fixed. The temporary 32-byte cap rejected a supported 46-byte read. See E2 and September item 15. |
| 7 | Fixed. [Package checks](../tools/check_package.py) apply required exclusions to archive paths. [Mutation tests](../tools/test_check_contracts.py#L264-L323) exercise drift. |
| 8 | Narrow. The contributor checklist needed updating. Pinning a link to historical evidence was an editorial choice. See D7 and D11. |

## September follow-up

These are the [22 numbered follow-up items](https://github.com/janhavelka/RV3032-C7/blob/537f6e1dc9226a4a356d3a0f52c27801b661b470/docs/CODE_AUDIT_RESOLUTION.md#independent-follow-up-review-2026-09-09).
The September 10 reviews found further gaps in items 1, 5, 9, 11, 12
and 22. Each row incorporates the later evidence for that item.

| Item | Disposition on the reviewed revision |
|---|---|
| 1 | Fixed. A dispatched write retains time for proof and cleanup without replay. [Admission](../src/RV3032.cpp#L54-L90) budgets comparison waits and clockless callbacks. [Minimum](test_native/test_datetime.cpp#L6822) and [default](test_native/test_datetime.cpp#L6904) tests cover first-byte progress. They cannot promise completion of 16 bytes at every polling cadence. |
| 2 | Fixed. The [clockless temperature test](test_native/test_datetime.cpp#L1661) uses the 200 ms default with a 100 ms transfer timeout. |
| 3 | Fixed. `begin()` checks the 10–250 ms EEPROM window even with generic writes disabled. [Validation](test_native/test_datetime.cpp#L636) precedes I/O. |
| 4 | Fixed. [Abandonment and rebind](test_native/test_datetime.cpp#L6229) preserve unresolved access state. Lifecycle reset alone cannot prove cleanup. |
| 5 | Fixed. [Ready-read failures](test_native/test_datetime.cpp#L6258) and [phase expiry](test_native/test_datetime.cpp#L6993) retain the cause and allow direct restoration within the overall deadline. |
| 6 | Fixed. The 500 ms backup default covers [60 and 100 ms transfers](test_native/test_datetime.cpp#L1677), with and without a clock hook. |
| 7 | Documentation corrected. The five synchronous write APIs describe `BUSY` for pending work. See C5. |
| 8 | Scope clarified. The architecture guard precedes the Wire dependencies. See E4. |
| 9 | Fixed. The [warning, terminal-input and backlog tests](test_native/test_datetime.cpp#L11494-L11700) cover one warning, bounded discard, input injected by the last callback, and fresh input after completion. Ownership is retained. |
| 10 | Hardening. [Invalid spans](test_native/test_datetime.cpp#L1653) are treated as unsupported, including zero and overflow lengths. |
| 11 | Narrow, checker improved. The proposed three-owner list misses half of the [six health update owners](../tools/check_portability.py#L26-L30). [Mutation tests](../tools/test_check_contracts.py#L17-L142) cover transitive calls, qualified calls, inline definitions and trailing returns. |
| 12 | Checker improved. [ABI tests](../tools/test_check_contracts.py#L143-L189) exercise changes to active enums, public constants and default arguments, including commented decoys and numeric literals. |
| 13 | Coverage added. [Five invalid internal paths](test_native/test_datetime.cpp#L1573-L1652) are injected through a test accessor. No normal route was established. |
| 14 | Coverage added. Persistence tests assert `passwordCommandAttempted` stays false. The [fixture test](test_native/test_datetime.cpp#L7140) also checks detection. |
| 15 | Narrow, fixed. The fallback is 64 bytes. [The public burst test](test_native/test_datetime.cpp#L11141-L11155) accepts 46 bytes through `0x2D` and rejects the claimed 57 before transport. |
| 16 | Comment corrected. [Wire cleanup](../examples/common/I2cTransport.h#L108-L125) distinguishes flushing staged bytes, releasing the mutex and resetting `nonStop`. |
| 17 | Fixed. [Backup no-ops](test_native/test_datetime.cpp#L6140) can leave a pre-existing mode unchanged after two reads without issuing a PMU write. Actual enabling changes still require explicit policy. |
| 18 | Fixed. [Polling ownership](../include/RV3032/RV3032.h#L784-L801) and typed terminal evidence are distinct. `isEepromPollable()` excludes an ordinary owner. |
| 19 | Bound documented and tested. Temperature has seven forward and three cleanup calls. Requiring a new elapsed deadline for every no-wait setter was unnecessary. See C7.4. |
| 20 | Superseded. [The documentation index](../docs/README.md#keeping-documentation-current) directs readers to Git history for the completed code audit and resolution. |
| 21 | Documentation corrected. README and CONTRIBUTING link the [verification guide](../docs/VERIFICATION.md#software-verification), which lists all four Arduino environments. |
| 22 | Release notes corrected. The [changelog](../CHANGELOG.md) distinguishes published versions from Unreleased, describes layout changes and links tag comparisons. A generated header alone does not establish a release. |

## Verification limits

The PlatformIO native run passed 156 cases across the driver and fake IDF
suites. The 27 Python checker tests, version, portability, ABI, IDF example
contract and HIL parser checks passed. The focused C++17 probes described
above were separate from those suites. No device was flashed. This review
does not establish physical interrupt timing, bus timing or backup retention.
