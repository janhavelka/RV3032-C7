# RV3032-C7 ESP-IDF integration

The repository root is a C++17 ESP-IDF component. The committed
`idf_component.yml` declares ESP-IDF >=6.0.1 for ESP32-S2 and ESP32-S3 and
matches the version in `library.json`. The core needs only standard headers
and the application's callbacks.

`library.json` lists `espidf` because the package ships the ESP-IDF component
and native example. PlatformIO `framework = espidf` builds are not tested.
Native verification uses only `idf.py` 6.0.1 for `esp32s3` and `esp32s2`.

To use the exported component, unpack the archive into a directory named
`RV3032`. A consumer can declare that directory as a local dependency in
its `main/idf_component.yml` and include `RV3032/RV3032.h`.

```yaml
dependencies:
  RV3032:
    path: C:/esp/build/rv3032-pkg/RV3032
```

## Native bring-up example

Build `examples/esp_idf/basic` for either target using the commands in the
[verification guide](VERIFICATION.md). Its local `components/RV3032` wrapper
registers the same source and public headers under a fixed dependency name,
including when the package is unpacked into an arbitrarily named directory.
The defaults select USB Serial/JTAG on S3 and USB CDC on S2. Both request
no secondary console. ESP-IDF 6.0.1 applies that choice on S3 and omits it
from the generated S2 sdkconfig because S2 lacks the Serial/JTAG peripheral.
[Console Kconfig](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_stdio/Kconfig#L20-L50)

One task owns I2C port 0, SDA GPIO8 and SCL GPIO9 at 400 kHz. Fit external
pull-ups sized for the bus. Internal pull-ups are insufficient at this speed.
Startup releases the open-drain lines, clocks SCL nine times with a bounded
stretch wait, generates STOP and checks both lines before installing the bus
and the 7-bit device at 0x51. Teardown removes the device before the bus and
retains any handle whose removal failed. The task binds the callbacks with
generic EEPROM writes disabled, explicitly probes the Status register, then
polls the same command engine as the Arduino example every 10 ms. Start with
`version`, `drv` and `time`. The example README covers wiring, flash and
monitor commands, and the explicit confirmation for primary-cell ensure.
[Native CLI instructions](https://github.com/janhavelka/RV3032-C7/blob/main/examples/esp_idf/basic/README.md)

The native shell uses unbuffered, nonblocking standard input and preserves
individual CR and LF bytes. At job completion it snapshots the unread byte
count from the installed USB Serial/JTAG driver on S3 or the ROM CDC console
on S2. The S2 adapter uses ESP-IDF 6.0.1's private USB console declarations
for that count and its bounded interrupt poll. These counts let the engine
discard pending-time input even when it spans several loop iterations.
The S2 ROM CDC VFS can report a full write after accepting fewer bytes.
The shell checks the bulk IN endpoint for FIFO space before writing or
flushing an unterminated prompt. The SDK interrupt handler consumes the
transmit-ready event. Each output fragment advances by the accepted byte
count and yields for at most 25 ticks under backpressure. A stalled or
disconnected monitor can miss output.
The main task has an 8192-byte stack. Its high-water mark and physical USB
console behavior have not been measured.

## ESP-IDF 6.0.1 transport behavior

The example uses synchronous transfers with a zero transaction queue depth
and no event callbacks. Each admitted write calls `i2c_master_transmit` once.
Each admitted register read calls `i2c_master_transmit_receive` once.
The adapter never retries, probes the address separately, or requests a bus
reset inside a callback. This also satisfies the single-attempt rule during
`ensurePrimaryCellConfiguration()`. The ordinary callback timeout is
1..100 ms (default 50 ms), and the primary-cell timeout is 1..5 ms.

| SDK transfer result | Callback status before the deadline |
|---|---|
| `ESP_OK` | `OK` |
| `ESP_ERR_TIMEOUT` | `I2C_TIMEOUT` |
| `ESP_ERR_INVALID_RESPONSE` or any other SDK error | `I2C_ERROR`, with the original `esp_err_t` in `detail` |

- The API takes a signed millisecond timeout. Passing `-1` waits forever.
  Internally the driver converts milliseconds to whole RTOS ticks. A positive
  sub-tick interval can become zero. The adapter requires a 1000 Hz tick.
  It reserves the exclusive deadline, skips dispatch with 1 ms or less left,
  and always supplies a positive finite SDK timeout. [Transfer declarations](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/include/driver/i2c_master.h#L167-L215)
  [Tick conversion](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/i2c_master.c#L671-L679)
- A stalled SDK call can consume its timeout more than once. The SDK waits
  for the bus lock, then for each command batch and the completion event.
  Lock expiry returns `ESP_ERR_TIMEOUT`. The adapter measures the whole call
  with `esp_timer_get_time()` and returns `I2C_TIMEOUT` at or after its
  deadline, even for SDK success. It cannot cancel the transfer, undo a write,
  or guarantee the calling task returns within budget on a stalled bus.
  [Bus lock](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/i2c_master.c#L999-L1007)
  [Command and completion waits](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/i2c_master.c#L534-L602)
- Synchronous transfer completion maps every non-DONE state, including NACK
  and controller timeout, to `ESP_ERR_INVALID_RESPONSE`. There is no byte
  count or phase to distinguish address from data NACK. The SDK address-only
  probe has a separate `ESP_ERR_NOT_FOUND` mapping. The library's `probe()`
  uses the ordinary register-read callback. [Completion status](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/i2c_master.c#L715-L724)
  [Address-only probe](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/i2c_master.c#L1389-L1397)
- After a transaction error the SDK resets the controller FSM. At the next
  transaction start, a timeout state or busy bus triggers a reset with bus
  clear. The SDK can also clear the bus during a hardware timeout or stuck
  STOP. These paths do not replay the application transfer. The adapter never
  calls `i2c_master_bus_reset()`. [Error exit](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/i2c_master.c#L1026-L1030)
  [Transaction start](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/i2c_master.c#L675-L680)
  [In-transfer resets](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/i2c_master.c#L545-L595)
  [Explicit bus reset](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_driver_i2c/i2c_master.c#L1241-L1247)

## Adapter boundary

An ESP-IDF integration supplies:

1. `Config::i2cWrite` - one bounded physical mutating attempt;
2. `Config::i2cWriteRead` - one bounded read attempt from the library's point
   of view;
3. `Config::nowMs` - a wrapping monotonic millisecond clock;
4. `Config::waitMs` - a yielding sleep callback, required only if the
   application will call `ensurePrimaryCellConfiguration()`.

The adapter owns I2C installation, pins, pull-ups, locking, per-transfer timeout
enforcement, error mapping, bus recovery, retry policy, and task scheduling.
Never replay a possibly mutating callback. If the application documents a
bounded recovery plus one retry for read-only transfers, that extra physical
attempt must be covered by its timing tests. Both attempts together must finish
inside the one supplied callback timeout and count as one driver instruction.

Both callbacks are synchronous and may retain no buffer pointer after return.
They return only `OK`, `I2C_ERROR`, `I2C_NACK_ADDR`, `I2C_NACK_DATA`,
`I2C_TIMEOUT`, or `I2C_BUS`, with a static-lifetime message. Cooperative
deadlines are exclusive; the core clips the supplied timeout and checks the
callback completion timestamp. The supplied interval is a hard bound on the complete adapter callback,
including application serialization, permitted
read-only recovery, and all physical phases. Arrange an uncontended serialized
owner before dispatch. Without `nowMs`, the driver conservatively charges the
full supplied timeout.

Preserve the backend's actual failure category when available. A zero or short
read alone does not prove an address NACK; report `I2C_ERROR` with the received
byte count when no more specific cause is available. `I2C_NACK_DATA` remains
distinct from `I2C_NACK_ADDR`, which `probe()`/`recover()` map to
`DEVICE_NOT_FOUND`.

The native example binds its initialized bus context and yielding wait callback
as shown below. The context must outlive the driver.
[Example adapter](../examples/esp_idf/basic/main/Rv3032IdfI2c.cpp)

```cpp
RV3032::Config cfg{};
cfg.i2cWrite = rv3032Idf::i2cWrite;
cfg.i2cWriteRead = rv3032Idf::i2cWriteRead;
cfg.i2cUser = &transport;
cfg.nowMs = rv3032Idf::nowMs;
cfg.waitMs = rv3032Idf::waitMs;
cfg.enableEepromWrites = false;

RV3032::RV3032 rtc;
RV3032::Status st = rtc.begin(cfg);  // passive: no I2C
if (st.ok()) {
  st = rtc.probe();                  // address communication, not identity
}
```

A successful probe proves only that address `0x51` answered the Status-register
read for that transaction. It does not prove RV3032 silicon identity and it
does not update health counters or state.

## Cooperative owner loop

Admission methods perform no transfer. The I2C owner advances work explicitly:

```cpp
const uint32_t now = rv3032Idf::nowMs(nullptr);
uint8_t used = 0;
RV3032::Status pollStatus = RV3032::Status::Ok();
if (rtc.isOrdinaryJobBusy()) {
  pollStatus = rtc.pollJob(now, 1, used);
} else if (rtc.isEepromPollable()) {
  pollStatus = rtc.pollEeprom(now, 1, used);
}
// Retain, report, or otherwise handle pollStatus according to product policy.
```

Choose exactly one surface per owner-loop iteration. Do not poll EEPROM in the
same iteration in which an ordinary job terminates and may enqueue persistence.
A budget of one therefore guarantees at most one library transport callback in
that owner pass. `Status tick(uint32_t nowMs)` is only the one-instruction
scheduler for generic persistence. It returns
`NOT_INITIALIZED`, ordinary-job `BUSY`, progress, or cached terminal EEPROM
status; the integration must observe or explicitly discard that result.

Staged timer, periodic-update, backup, CLKOUT, and temperature-event jobs expose
`ConfigurationJobReport`. Keep their exact terminal Status and separate
operation/cleanup evidence together; do not infer success from an ACK or queue
persistence before requested-state readback. A requested mutation is one
physical attempt and is never retried. Backup admission additionally uses
`4 * i2cTimeoutMs + activationMs + 1`, with 2 ms for disabled-to-Direct and
10 ms for disabled-to-Level, and waits after callback completion without I/O.

CLKOUT persistence is a two-surface operation. Active job success proves C0,
C2, and C3 mirrors only. When `enableEepromWrites` is true, keep ownership and
poll the generic EEPROM surface until its separate terminal success. Enable-only
changes queue C0; legacy-frequency and complete-configuration changes queue
C0/C2/C3. On cold power-up, wait for EEbusy to clear before relying on a custom
stored CLKOUT selection; the POR refresh takes approximately 66 ms. The pin is
LOW in VBACKUP regardless of the selected frequency.

Before live reconfiguration, the application owner uses `disable interrupt ->
consume/clear flag if appropriate -> configure -> enable`. The corresponding
TIE/AIE/EIE/BSIE guard ends the job with `BUSY` without mutation. UIE=0
suppresses both new UF and the INT event.

Edge, debounce and explicit ESYN updates require EIE=0. CLKDE accepts either
EIE value. After that check, an armed ESYN makes an edge, debounce or CLKDE
change finish with `BUSY`, or `OK` for a match, without a write. An event
can still consume ESYN with EIE=0 under VDD. Allow consumption or explicitly
disarm, then submit fresh changes and arm last before restoring EIE. Select
work with `isOrdinaryJobBusy()` and `isEepromPollable()` because `BUSY` can
remain cached after the job ends.

The synchronous primary-cell ensure is a deliberate startup-only boundary. Run
it in the serialized I2C owner, with no pending job or persistence work. Its
wait callback must yield the task and must not return before the requested
monotonic duration; never implement it as a spin loop. A relative RTOS tick
delay needs an entry-phase guard tick. The example measures elapsed
microseconds after that delay. If the task woke early, it passes the remaining
time to ESP-IDF's `usleep`, rounded up to at least one tick so it yields and
rechecks the clock after each wake.
[ESP-IDF 6.0.1 sleep implementation](https://github.com/espressif/esp-idf/blob/v6.0.1/components/esp_libc/src/time.c#L201-L233)

## Porting rules

- Keep ESP-IDF types and error codes inside the adapter.
- Map all failures to `RV3032::Status` and honor the supplied timeout.
- Do not add bus recovery, retry, driver installation, or logging to the core.
- Do not treat `OFFLINE` as an admission block.
- Keep generic EEPROM writes disabled unless the product explicitly owns an endurance
  policy and regularly polls the cooperative engine. That authority covers
  only configuration C0..C5 and typed user EEPROM CB..EA.
- Preserve separate persistent `operationStatus`, `cleanupStatus`, durable
  proof, and partial counts. A cleanup failure has semantic terminal precedence
  but does not erase content proof already established by readback.
- Password management is unsupported. Password protection must be disabled;
  a protected part requires out-of-band service.
- Call `end()` before rebinding; a second `begin()` is intentionally `BUSY`.
  `end()` performs zero I/O and abandons active local work. An unproven
  persistent-access state survives rebinding on the same object; explicitly
  run `startPersistentAccessStateRecoveryJob()` with the intended C0 and
  inspect its restoration evidence. `begin()`, `probe()`, and `recover()`
  cannot clear that evidence.
- Keep consumer dependency pins and application-version metadata in the
  consumer project. This repository's generator owns only the RV3032
  `Version.h` and build metadata; an adapter must not turn it into a shared
  application dependency registry.

## Verification

CI links the example for ESP32-S2 and ESP32-S3 from the checkout and from the
validated archive. The packaged builds run without a checkout, so the
example's Git identity is `unknown`. A separate local S3 build exercises
the archive's root CMake registration and component manifest through the
consumer dependency above. Physical console I/O and HIL require an
authorized board and remain **NOT RUN** for the native example.
[Verification commands and hardware test surfaces](VERIFICATION.md)
