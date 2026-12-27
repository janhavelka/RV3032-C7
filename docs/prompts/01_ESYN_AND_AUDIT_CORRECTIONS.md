# Protect one-shot synchronization and close the remaining audit items

Implement all three items in one pass on the existing RV3032-C7 branch.
Deliver the code, tests, documentation, independent review and verified
commits. Continue through implementation after planning.

| Item | Required outcome |
|---|---|
| December #1, medium | No unrelated EVI Control write can re-arm a consumed synchronization or cancel one still pending. |
| F3, maintenance | Use the backup activation interval for both generic cleanup timing calculations. Keep all numerical bounds unchanged. |
| D3, documentation | Explain the separate authorization paths for generic EEPROM writes and explicit primary-cell provisioning. |

Start with [AGENTS.md](../../AGENTS.md), the [original audit](../functional-audit-2026-12-25.md)
and [individual verdicts](../../test/audit-coverage.md). The evidence baseline
is `e3cc2c7966e61933e9202374015f5e61189bd4c4`. Recheck the live sources by
symbol. Never reset to that commit. Preserve the historical verdicts and
leave unrelated archived findings closed.

## Ownership and independent review

1. Follow all applicable repository instructions. Before editing, fetch,
   inspect branch, upstream, divergence, index and working tree, and
   fast-forward only when safe. Read [CI](../../.github/workflows/ci.yml),
   [verification](../VERIFICATION.md) and the affected contract checks.
   Record the starting SHA and unrelated changes. Keep the existing branch
   and worktree. Never stash, discard, overwrite or commit others' work.
2. **Spawn three subagents** with the following separate assignments. Give
   each the repository instructions, this prompt and the baseline. Have
   them inspect the actual source independently. Stagger assignments if
   worker capacity is limited.
   - **Driver reviewer** — trace every path that could write `0x15`,
     including raw/block access, guard ordering, masks, budgets, terminal
     status and explicit arm/disarm. Check the manual and challenge the fix
     with event timing counterexamples.
   - **Test and integration reviewer** — design the failing reproductions,
     inspect both existing native round trips, shared CLI behavior, HIL setup
     and restoration, and the host runner. Look for false passes and lost
     coverage.
   - **Persistence and documentation reviewer** — trace every use of both
     10 ms constants, cleanup reserve and command deadlines. Check D3
     against the driver, examples, public docs and tests.
3. Use the reviewers read-only. The lead owns edits, Git operations, build
   directories, test runs and CI. Ask each for concrete file/symbol evidence,
   severity, a counterexample or test, and any uncertainty. Reconcile
   disagreements against code, contracts and the manual. Bring them back
   to review the integrated diff before closeout. If a worker is unavailable,
   cover its checks yourself and disclose the limitation.

## 1. Guard non-ESYN updates at the register read

Verify the [Micro Crystal Application Manual](../reference-pdfs/RV-3032-C7_App-Manual.pdf)
edition and revision history. The checked-in reference is Rev. 1.3, May 2023.
Read §§3.12, 4.11, 4.17.1 and 4.21.3 (pp. 30, 85–87, 102, 112–113).
ESYN is consumed and cleared by a qualifying external event. EIE controls
interrupt signaling. Clearing EIE still permits event detection under VDD.
A stale write can arm a later event. The previous host probe measured the
register payload only. Cite relevant clauses in your own words.

Trace [the masks](../../include/RV3032/CommandTable.h#L411-L418) and
[`RV3032.cpp`](../../src/RV3032.cpp) through `updateRegisterBit()`,
`updateRegisterSingle()`, `REGISTER_UPDATE_READ_QUIESCENCE`,
`REGISTER_UPDATE_READ`, `REGISTER_UPDATE_WRITE` and `finishJob()`.
The shared read currently merges a sampled ESYN=1 into a later write.

### Required observable behavior

Keep setter validation, ownership checks and zero-I/O admission. An admitted
setter returns `IN_PROGRESS`. Apply these rules in order while polling.
Counts are transport callbacks after admission on an otherwise idle driver.

| Operation and sampled state | Terminal result | Transfers |
|---|---|---|
| Edge, debounce or explicit synchronization with EIE=1 | Existing `BUSY`, even for an unchanged field | One Control 2 read, zero writes |
| Edge or debounce with EIE=0, ESYN=1, field would change | `BUSY` | Control 2 and EVI Control reads, zero writes |
| CLKDE with either EIE value, ESYN=1, field would change | `BUSY` | One EVI Control read, zero writes |
| Any of those three unrelated fields already matches with ESYN=1, after applicable guards pass | `OK` | Same reads, zero writes |
| Edge or debounce with EIE=0, ESYN=0 | Existing successful update | Two reads and one masked write on a change |
| CLKDE with either EIE value, ESYN=0 | Existing successful update | One read and one masked write on a change |
| Explicit `setEventSynchronizationEnabled(true/false)` with EIE=0 | Preserve intentional arm/disarm behavior | Two reads and one masked write |

- In `REGISTER_UPDATE_READ`, after a successful read and before scheduling
  any write, reuse the masked observed byte and merged candidate. Restrict
  the decision to `cmd::REG_EVI_CONTROL` and operations whose requested
  field excludes `1u << cmd::EVI_ESYN_BIT`. Derive intent from the update
  masks, including the clear mask for explicit disarm. The observed or
  resulting bit value alone cannot identify the caller's intent.
- When such an update observes ESYN set, compare implemented fields.
  Complete an unchanged request via `finishJob(Status::Ok())`. Complete a
  conflicting request via `finishJob(Status::Error(Err::BUSY, ...))` using
  a static, ESYN-specific message. Both finish in the reading instruction,
  even with budget left. Leave no pending write, queued work or hidden retry.
  Preserve the existing path when ESYN is clear.
- Preserve `EVI_IMPLEMENTED_MASK = 0xF1`, CLKDE bit 7, EHL bit 6, ET bits
  5–4, ESYN bit 0 and zero reserved bits 3–1. Keep CLKDE exempt from EIE.
  `setEviOverwrite()` and timestamp reset operate on `0x13` and retain their
  existing guards and EVR semantics.
- Do not force ESYN low, silently disarm/re-arm, reread to close the race,
  wait for an edge, auto-retry, change public signatures or enums, or alter other
  registers' update behavior. A quiet input alone does not clear an arm.
  The caller can let the request be consumed or explicitly disarm with EIE
  clear, then submit a fresh change.
- Preserve passive lifecycle, tracked transport, health accounting and
  single-owner serialization. A policy refusal contributes no transport
  failure. Keep the existing callback caps, wrap-safe deadlines and
  cooperative instruction budget. No new queue, job kind, polling loop,
  heap allocation, direct platform calls or bus recovery.

### Prove the race before and after the change

Extend [the native Unity suite](../../test/test_native/test_datetime.cpp)
using [FakeRv3032](../../test/test_native/FakeRv3032.h), its transfer log,
`countWritesTo()` and existing bounded poll helpers. Register each new test
exactly once with `RUN_TEST`. Keep the fake passive. Inject the hardware
self-clear explicitly from test code. No production test hooks.

1. Add the regression first and run `.\scripts\pio.cmd test -e native`
   before touching the driver. Capture the old failure for each setter.
   Start with EIE=0, complete an explicit arm and verify register `0x15`
   contains `0x01`. Exclude setup transfers. Use a fresh fixture per case.

   | Request | Old write after consumption | Required terminal status | Writes after fix |
   |---|---|---|---:|
   | `setClkoutStopDelayEnabled(true)` | `0x81` | `BUSY` | 0 |
   | `setEviEdge(true)` | `0x41` | `BUSY` | 0 |
   | `setEviDebounce(EviDebounce::Hz64)` | `0x21` | `BUSY` | 0 |
   | `setClkoutStopDelayEnabled(false)` | `0x01` | `OK` | 0 |

2. Poll with budget one through the logged EVI Control read, accounting
   for the extra Control 2 read for edge and debounce. Save the read poll's
   status and byte. **Do not assume it still returns `IN_PROGRESS`.** Clear
   just ESYN in the fake immediately after that poll. Drive any remaining
   work with a fixed bound so the old implementation actually emits its
   stale byte. With the fix, the read itself must be terminal. Assert no
   write in the log, the injected clear survives, and a subsequent idle
   poll returns the cached result with zero instructions. Repeat without
   consumption to prove a pending arm survives.
3. Exercise unchanged edge, debounce and CLKDE with ESYN armed. Include
   nonzero neighboring bits, a transition that clears a field, both EIE
   values and the guard precedence above. With ESYN clear, check actual
   writes and preserved implemented neighbors, including `0x80`, `0x40`
   and `0x20` from zero. Exercise explicit arm and disarm and a new caller
   request after disarm or modeled consumption. Cover overwrite separately.
4. Check zero-budget polls, budget one and a budget large enough to reach
   a write in one call. Assert `instructionsUsed` and callback deltas,
   idle ownership and `getJobStatus()` after terminal refusal, and zero
   EEPROM work even with generic persistence enabled. Successful reads
   still count as successes and reset consecutive failures. A policy
   refusal must not add a failure. Inject guard read, EVI read and
   permitted write failures. Preserve the transport status, never replay
   the write and keep health updates in the tracked wrappers.
5. In `test_clkout_offset_temperature_and_event_round_trips` and
   `test_typed_vendor_controls_and_fake_register_semantics`, configure
   CLKDE before arming. Retain the successful combined readbacks and the
   existing EIE guard and CLKDE exemption tests. Add a shared CLI transcript
   for an armed conflicting `evi edge 1` or `evi debounce 2`. Verify
   acceptance followed by one terminal `BUSY`, an ESYN-specific diagnostic,
   prompt return and no retries or persistence. Keep normal transcripts
   and callback counts. No new CLI command is needed.

### HIL and caller contracts

In [`runEviControlAndStatusTests()`](../../test/test_hil/main.cpp#L667-L756)
use the existing `completeJob()`, reporting and skip helpers. Require a
quiet EVI fixture for the round trip. Save EVI and EIE successfully before
mutating either. Report snapshot failures and bypass dependent mutations.
If ESYN is already armed, explicitly skip the mutating EVI subtest with a
reason. Never cancel or recreate someone else's one-shot from a snapshot.
On skipped or failed EVI setup, preserve the EVI timestamp and EVF. The
later `clearStatus(0x3C)` includes EVF bit 2. On these paths clear only
AF, TF and UF (`0x38`) and report the actual subset. Keep unrelated GP,
STOP, flag and temperature checks running.

For a disarmed fixture, disable EIE, configure edge, debounce, overwrite
and CLKDE, then arm last. Verify all fields. Explicitly disarm the test's
own request before restoring policy fields. Keep the existing EVI timestamp
read/reset coverage under EIE=0, moving it before interrupt restoration.
Restore EIE last and verify both saved settings and interrupt state.
On failure, report the first failure and any cleanup failure separately,
attempt only bounded safe restoration and never blindly retry a mutation.
A consumed test arm must not become a passing readback via re-arming.

Update public Doxygen in [RV3032.h](../../include/RV3032/RV3032.h) for
the affected setters, explicit synchronization, `pollJob()` and
`getJobStatus()`. Correct [README polling guidance](../../README.md#integration-sketch).
An ownership `BUSY` can indicate the wrong poller. A guard `BUSY` ends
the admitted job and is cached. Choose work using `isOrdinaryJobBusy()`
and `isEepromPollable()`. Do not advance EEPROM solely because of `BUSY`.
Document the safe order and observable change in [architecture](../ARCHITECTURE.md),
[device reference](../DEVICE_REFERENCE.md), relevant [IDF guidance](../IDF_PORT.md)
and [Unreleased](../../CHANGELOG.md#unreleased). Keep statements consistent
and concise. Add fixture prerequisites to [verification](../VERIFICATION.md).
The CLI runner's HIL-D009/D010 and intensive EVI steps need EIE=0 and ESYN
clear for changes. Preserve their terminal success checks and authorization
gates. Never count `BUSY` as a pass.

## 2. F3 · Separate the two 10 ms requirements

Check manual §§4.2.2–4.2.3 and §4.6 against `src/RV3032.cpp`. Reuse the
existing `BACKUP_ACTIVATION_LEVEL_MS` as the conservative worst-case BSM
settle in exactly these two places shared by typed and queued persistence.

1. In `persistentCleanupReserveMs()`, replace the final
   `EEPROM_WRITE_SETTLE_MS`. Retain `250 ms + 6 × i2cTimeoutMs + 10 ms`.
2. In `processPersistentJob()`, change the `VERIFY_CONTROL1` assignment
   of `op.notBeforeMs` before `SETTLE` to use that same activation constant.
   Keep the existing `nowMs` anchor, unconditional interval, verified
   cleanup evidence, error precedence, deadlines and callback counts.

Explain the independent hardware reasons briefly. Keep the EEPROM command
interval in `persistentPostWriteReserveMs()`, the primary-cell write wait
and the generic wait from `commandCompletedMs`. Preserve the 2 ms Direct
and 10 ms Level activation paths. Inspect the final uses by symbol, since
equal values hide a wrong substitution from runtime tests. Keep independent
numeric expectations in the following native tests. Do not weaken assertions
or add a source-string checker for this refactor.

- `test_persistent_dynamic_cleanup_reserve_admission_is_zero_io`
- `test_smallest_persistent_budgets_execute`
- `test_persistent_default_budgets_execute_across_transport_limits`
- `test_generic_persistence_minimum_write_wait_has_no_early_io`
- `test_persistent_settle_timeout_preserves_proven_cleanup`

## 3. D3 · Clarify EEPROM authorization

Edit the Scope paragraph of [SECURITY.md](../../SECURITY.md#scope).
`Config::enableEepromWrites` defaults to false and gates generic C0–C5
configuration persistence and typed CB–EA user EEPROM writes. A deliberate
`ensurePrimaryCellConfiguration()` invocation is independently authorized
even when that flag is false. It decides from a direct persistent C0 read,
issues zero EEPROM writes when correct and at most one C0 `WRITE_ONE` per
invocation on a proven mismatch. Active mirror repair can still involve
I2C writes. Keep the wear reference. Neither lifecycle nor recovery starts
provisioning.

Verify against `Config.h`, the implementation, both example bindings and
`test_primary_cell_already_correct_is_read_only_and_latched` plus
`test_primary_cell_updates_exact_target_once`. Retain the exact shared CLI
confirmation `primary-cell ensure CONFIRM-PRIMARY-CELL`. Change no
permissions, provisioning code, support policy or reporting contacts.

## Verification and closeout

### Local gate

Run focused checks after each change and the complete local software gate
on the integrated result. Use [the current verification guide](../VERIFICATION.md)
and CI commands. On Windows use only the repository PlatformIO wrapper.
If it cannot find the managed installation, stop and report that dependency
as required by AGENTS.md. Do not install another Core.

```powershell
.\scripts\pio.cmd test -e native
.\scripts\pio.cmd run -e esp32s3dev -e esp32s2dev -e esp32s3hil -e esp32s3hil_persistence
python scripts/generate_version.py check
python tools/check_portability.py
python tools/check_abi.py
python tools/check_idf_example_contract.py
python -m unittest discover -s tools -p 'test_check_*.py'
python -S tools/hil_cli_runner.py --parser-self-test
python -S tools/test_hil_cli_runner.py
python -S tools/test_hil_health_snapshot.py
python -S tools/hil_cli_runner.py --dry-run
python tools/check_package.py source
doxygen Doxyfile
git diff --check
```

Check each exit status. Confirm both `test_native` and `test_native_idf`
ran. The reviewed baseline had 156 combined cases. Compare registrations
and report actual totals. Investigate missing cases instead of relying
on a count. Inspect generated files and manifest drift after builds.

Follow [package and consumer builds](../VERIFICATION.md#package-and-consumer-builds)
using fresh, short output paths. Pack via `.\scripts\pio.cmd pkg pack`,
validate the actual archive with `python tools/check_package.py package`
and verify prompts, tests and temporary files are excluded. Use ESP-IDF
6.0.1 (`C:\esp\idf.cmd 6.0.1` on this Windows host) for the checkout and
extracted example on both ESP32-S2 and ESP32-S3, plus the documented S3
root component consumer. Preserve pre-existing files and local builds.
Separate physical fixture authorization is required. Without it, compile
the harnesses only and report physical work as **NOT RUN**.

### Mandatory self-audit

Read your full diff against the starting SHA, including staged and
untracked work, separately from the subagents' reviews. Check each outcome
in the opening table against an actual code path and test or documented
contract. Answer all of these before declaring completion.

- Can any path write a stale ESYN after consumption, silently cancel an
  unconsumed arm, or turn a refusal into a later write with a larger budget?
- Can a guard return leave the job active, count a false transport failure,
  start EEPROM work or leave either CLI shell without its prompt?
- Does the HIL sequence handle a failed snapshot, a pre-armed fixture,
  EIE initially set, and failure between arm and restoration without
  replaying an unknown one-shot?
- Are both cleanup references tied to backup activation while all command
  waits still use the EEPROM interval? Would the right sites follow each
  constant if the two values diverged?
- Does every affected public explanation agree with the code when generic
  EEPROM writes are disabled? Did unrelated APIs, timings, tests, version
  metadata, build pins and CI checks stay intact?

Resolve each review comment using evidence. Fix confirmed issues at the
source, rerun affected checks and have the reviewers recheck changed paths.
Do not hide failures by relaxing an assertion, changing a workflow trigger
or omitting a target. Keep the scope to these three corrections. No release,
tag, version bump, hand edit to `Version.h` or unrelated refactor.

### Git and handoff

Follow AGENTS.md for each meaningful verified chunk. Stage only owned
files or hunks, inspect `git diff --cached --check` and the staged diff,
commit without AI attribution and push to the existing upstream. Keep the
lead as sole Git writer. Fetch again and confirm branch and upstream SHAs
match with zero divergence. Never force-push.

This implementation changes public behavior and crosses driver, tests
and HIL. Verify the complete CI run for the **exact final pushed SHA**.
On main the push triggers CI. Use `gh run list --commit <sha>` and
`gh run watch <run-id> --exit-status`, then confirm the run's head SHA
and all required jobs. Avoid duplicate dispatch. Diagnose failures, fix
and push verified corrections, then check the new SHA. Report any genuine
blocker and continue independent verification where possible.

Return a concise handoff with the three dispositions, before/after ESYN
transfer evidence, compatibility impact, subagent findings and your own
audit conclusions. Include commands, results, commit IDs, upstream state
and the final CI link. Distinguish **PASS**, **FAIL**, **BLOCKED** and
**NOT RUN** for host tests, static checks, Arduino builds, native IDF builds,
package consumers, hosted CI and physical hardware. Keep logs and run
reports out of `docs/prompts/`.
