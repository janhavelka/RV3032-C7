# RV3032-C7 verification guide

Use this guide to reproduce software checks and plan hardware validation.
API contracts live in the public headers; this document describes how to test
them and interpret the evidence. Completed run reports belong in Git history
or private test artifacts, not in the maintained documentation.

## Software verification

Run from the repository root. On Windows, use the existing current-user
PlatformIO installation through `scripts/pio.cmd`. On other hosts, replace
`.\scripts\pio.cmd` with `pio`. Doxygen 1.9.7 or newer is required.

```powershell
.\scripts\pio.cmd test -e native
.\scripts\pio.cmd run -e esp32s3dev
.\scripts\pio.cmd run -e esp32s2dev
.\scripts\pio.cmd run -e esp32s3hil
.\scripts\pio.cmd run -e esp32s3hil_persistence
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
C:\esp\idf.cmd 6.0.1 --version
C:\esp\idf.cmd 6.0.1 -C examples\esp_idf\basic -B C:\esp\build\rv3032-esp32s3-6.0.1 -D SDKCONFIG=C:\esp\build\rv3032-esp32s3-6.0.1.sdkconfig set-target esp32s3 build
C:\esp\idf.cmd 6.0.1 -C examples\esp_idf\basic -B C:\esp\build\rv3032-esp32s2-6.0.1 -D SDKCONFIG=C:\esp\build\rv3032-esp32s2-6.0.1.sdkconfig set-target esp32s2 build
```

The host suites cover callback budgets, deadlines and wraparound, ambiguous
writes, cleanup, status/result retention, register masks, and example transport
and CLI behavior. Host Python tests exercise contract checkers and serial
framing, payload, and health validation without opening a serial port.
Open `docs/doxygen/html/index.html` to inspect the generated API reference.

### Package and consumer builds

Both source and archive checks require the committed `idf_component.yml` to
match the version in `library.json`, declare `esp32s3` and `esp32s2`, and
contain `idf: ">=6.0.1"`. Both manifests exclude the same generated files.
For a directory tree, PlatformIO uses a trailing `/**` and the pinned IDF
Component Manager uses `/**/*` to include the files in its exclusion.
The archive must contain the root component, shared engine, complete native
example, headers and maintained guides. Vendor PDFs, prompts, tests,
generated documentation, IDF build output and locks are excluded.
Compare `git status --porcelain --ignored` before and after each PlatformIO
build. A missing Arduino framework manifest can cause pioarduino to rewrite
`idf_component.yml` and create an `.orig` file because `src_dir = .`.
Restore the exact pre-build contents and remove only backups created by
this run. Preserve any pre-existing local changes.

Use fresh package and consumer directories. Keep generated
`dependencies.lock` and `managed_components/` out of the example source
when packing. If they predate this run, preserve them and use a clean
source copy. From the repository root, validate the flat archive, unpack
it under the name `RV3032` and build its example on both targets.

```powershell
$packageDir = 'C:\esp\build\rv3032-pkg'
$componentDir = "$packageDir\RV3032"
New-Item -ItemType Directory -Path $componentDir -ErrorAction Stop | Out-Null
.\scripts\pio.cmd pkg pack -o "$packageDir\RV3032-C7.tar.gz" .
if ($LASTEXITCODE) { throw 'PlatformIO pack failed' }
python tools/check_package.py package "$packageDir\RV3032-C7.tar.gz"
if ($LASTEXITCODE) { throw 'Package contract failed' }
tar -xzf "$packageDir\RV3032-C7.tar.gz" -C $componentDir
if ($LASTEXITCODE) { throw 'Package extraction failed' }
foreach ($chip in 'esp32s3', 'esp32s2') {
  $buildDir = "C:\esp\build\rv3032-pkg-$chip-6.0.1"
  C:\esp\idf.cmd 6.0.1 -C "$componentDir\examples\esp_idf\basic" -B $buildDir -D "SDKCONFIG=$buildDir.sdkconfig" set-target $chip build
  if ($LASTEXITCODE) { throw "Packaged $chip build failed" }
}
```

CI runs the same two-target build on the checkout in `esp-idf-basic` and on
the archive from `validate-library` in `esp-idf-package`. The package job
downloads the validated artifact into an empty workspace and builds without
a checkout. The example reports `unknown` for its Git commit and tree status
when built from that extracted copy.

The separate local consumer exercises the root component's CMake registration
and manifest. Create an S3 application with the extracted `RV3032` directory
as a Component Manager path dependency, then link a public driver method.

```powershell
$consumerDir = 'C:\esp\build\rv3032-consumer'
New-Item -ItemType Directory -Path "$consumerDir\main" -ErrorAction Stop | Out-Null
@'
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(rv3032_consumer)
'@ | Set-Content "$consumerDir\CMakeLists.txt" -Encoding ascii
'idf_component_register(SRCS "main.cpp")' | Set-Content "$consumerDir\main\CMakeLists.txt" -Encoding ascii
@'
dependencies:
  RV3032: {path: C:/esp/build/rv3032-pkg/RV3032}
'@ | Set-Content "$consumerDir\main\idf_component.yml" -Encoding ascii
@'
#include "RV3032/RV3032.h"
extern "C" void app_main() {
  RV3032::RV3032 rtc;
  rtc.end();
}
'@ | Set-Content "$consumerDir\main\main.cpp" -Encoding ascii
$buildDir = 'C:\esp\build\rv3032-consumer-esp32s3-6.0.1'
C:\esp\idf.cmd 6.0.1 -C $consumerDir -B $buildDir -D "SDKCONFIG=$buildDir.sdkconfig" set-target esp32s3 build
if ($LASTEXITCODE) { throw 'Root component consumer build failed' }
git diff --check
```

Record the resolved component name and path, then remove the generated
consumer and package scratch trees. A linked image establishes compilation
and linking for that target. Physical HIL, native console input and stack
high-water measurement remain **NOT RUN**. The ESP-IDF gate uses `idf.py`
6.0.1. PlatformIO `framework = espidf` builds remain untested.

## Hardware test surfaces

| Environment or tool | Purpose and execution |
|---|---|
| `esp32s3dev`, `esp32s2dev` | Interactive bring-up CLI; the host runner targets this command protocol. |
| `esp32s3hil` | Autonomous exhaustive harness that runs on boot, changes RTC state, and tests EEPROM wear behavior. A successful full wear sequence intentionally issues four WRITE_ONE commands: changed/restored user byte 31 and changed/restored configuration C1. |
| `esp32s3hil_persistence` | Dedicated interactive two-power-cycle harness that stages alternate C0..C5, verifies retention, restores originals, and verifies the second return. Follow its serial phase prompts. |
| `tools/hil_cli_runner.py` | Host CLI validation and optional stress/soak. `--parser-self-test` and `--dry-run` are device-free; real execution requires an explicit `--port`. |

The pinned platform is PIOArduino `55.03.311`, Arduino-ESP32 `3.3.11`, and
ESP-IDF `5.5.5`. The S3 board definition is `esp32-s3-devkitc1-n16r8` (16 MB
flash, 8 MB octal PSRAM). Example defaults are SDA GPIO8, SCL GPIO9, and 400 kHz;
verify the actual board connections and select serial ports on the command
line. Board configuration belongs to the application, not the library.

Keep EVI quiet throughout the autonomous round trip. Hold it low during
the rising/high test arm so no rising edge can qualify through the 8 Hz
filter (Application Manual §4.11.4). The harness saves the EVI settings
and EIE, disables signaling as needed, and arms ESYN last.
An existing arm skips the mutating subtest. A skip or failed setup preserves
the EVI timestamp and EVF. The harness verifies the saved EVI settings
before resetting the timestamp or re-enabling EIE. If restoration fails,
inspect the reported EVI and interrupt state before reusing the fixture.

The CLI runner's HIL-D009, HIL-D010 and intensive
EVI changes require EIE=0 and ESYN clear before starting. A quiet input
does not disarm ESYN. These steps require terminal success, including after
the CLI accepts the command.

The CLI runner's destructive setup checks the literal diagnostic
`Trickle charger bits: 0x0 (off)`. Use a fixture with persistent TCR=00
for that transcript. TCM=00 disables charging, but the diagnostic includes
both TCR and TCM, and primary-cell ensure preserves TCR.

Before booting the two-cycle harness, check the fixture's user RAM record
(bytes 8..15), disable CLKIE and clear CLKF. The harness accepts `stage`
and `status`. Byte 14 selects the phase. Preserve the entire record through
both cycles and include automatic boot-time writes in the authorized scope.

| Phase | Boot behavior |
|---|---|
| `0xA0` | Recover interrupted staging even with BSF clear. |
| `0xA1` or `0xA2` | With BSF set, verify the first or second power-cycle return. |
| `0xA3` or `0xAF` | Completed or aborted. The harness rejects another `stage`. |

On each power-cycle return, the harness runs primary-cell ensure before
comparing C0. A WRITE_ONE during that ensure fails the test after dispatch.
On the first return, the harness then intentionally writes the saved
configuration back to EEPROM. The second return verifies restoration.

`stage` invokes primary-cell ensure before saving its original C0..C5. It can
therefore persist C0, and its restoration baseline is the durable configuration
after that ensure. The RAM record is not a backup of arbitrary pre-test active
and persistent settings; save those separately outside the device when exact
pre-test restoration is required.

Physical execution, flashing, EEPROM writes, power cycling, and electrical
tests require explicit authorization for the actual fixture. The autonomous
firmware's boot-time mutations are part of that scope. For the CLI runner,
`--destructive-setup` additionally requires `--authorization-port`,
`--authorization-module`, `--authorization-primary-cell-chemistry`,
`--authorization-power-conditions`,
`--authorization-c0-write CONFIRM-POSSIBLE-C0-WRITE`, and
`--authorization-vdd-off-backfeed-scope`. Missing or mismatched fields are
rejected before the serial port opens. Authorize the mutations of
`--intensive-soak` separately. With a positive soak duration it can change
RAM, alarms, the timer, CLKOUT, EVI and flags even without
`--destructive-setup`. See `--help` for stress, soak and output options.

## Interpreting CLI runner results

Start from a freshly reset CLI with its startup prompt available. The runner
requires complete response framing, memory payloads, stress counters, and
every driver health row; a prompt alone does not prove a complete result.
Normal health checks require READY and zero consecutive, total, and EEPROM
write failures. Expected fixture errors cannot conceal unrelated failures.

The runner stops at its first failure. A reboot, missing terminal prompt, or
short serial command write forbids subsequent commands and automatic replay.
With intact framing, `drv` snapshots bracket stress and capture observational
health after a failure without replacing the original error. The retained
`--idle-timeout-s` option is for command-line compatibility; only the hard
command deadline ends a response without its prompt.

Exit status zero means no FAIL was recorded; review `UNKNOWN`, `SKIP`, and
`NOT RUN` outcomes as coverage gaps, not passed tests. Absent temperature or
event stimulus cannot establish interrupt/timestamp behavior.

Serial bytes are flushed to a live transcript under `.pio/hil-runs/`, or a
new path supplied through `--transcript-out`; an existing explicit file is
not overwritten. Keep transcripts and JSON/Markdown outputs in private test
artifacts. They may contain original RAM or EEPROM values. Record commit,
firmware, fixture, authorization, and untested conditions with each run, and
share only reviewed excerpts without those values.

## Persistence and retention validation

Save active mirrors and persistent C0..C5 independently before mutation; they
can legitimately differ. Verify restoration through direct active reads and
indirect persistent readback. The exhaustive harness preserves active and
durable C1 separately, including PORIE/VLIE. Its offset test uses one changed
write and one restoration; preparation, equal-value verification, and final
active restoration add no configuration EEPROM writes.

After controlled main-VDD removal with backup retained, compare elapsed
calendar time, PORF/VLF, BSF, and a known RAM sentinel. BSF is cleared by POR
and reads zero with backup switching disabled, so it cannot independently
prove retention. If the product deliberately invokes primary-cell ensure
after return, finish that operation before comparing active C0. Correct stored
C0 must require no additional WRITE_ONE command.

Functional power-cycle checks do not measure VBACKUP decay, VDD-off backfeed,
switchover timing, oscillator accuracy, EEPROM endurance, long-outage retention,
or field stability. Those require separate fixtures, instruments, and test
scope. Native fault injection and successful embedded builds likewise provide
software evidence only; tie physical claims to the tested revision and setup.
