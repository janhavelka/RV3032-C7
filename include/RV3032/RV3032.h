/**
 * @file RV3032.h
 * @brief Driver for Micro Crystal RV-3032-C7 real-time clock (RTC) module
 * 
 * This library provides a comprehensive interface for the RV-3032-C7, a high-precision
 * real-time clock IC with I2C interface. The RV-3032-C7 features:
 * - Ultra-low power consumption (<1 uA typical)
 * - Built-in temperature compensated crystal oscillator
 * - Battery backup with automatic switchover
 * - Alarm and periodic timer functionality
 * - External event input configuration (edge/debounce/overwrite)
 * - Programmable CLKOUT output
 * - EEPROM for persistent configuration
 * - Temperature sensor for crystal compensation
 * 
 * @par Thread Safety
 * Not thread-safe. External synchronization required for multi-threaded access.
 * 
 * @par Usage Example
 * @code
 * #include "RV3032/RV3032.h"
 * 
 * RV3032::RV3032 rtc;
 * 
 * void setup() {
 *   RV3032::Config cfg;
 *   cfg.i2cWrite = myI2cWrite;
 *   cfg.i2cWriteRead = myI2cWriteRead;
 *   cfg.i2cUser = myI2cContext;
 *   cfg.nowMs = myNowMs;
 *   cfg.enableEepromWrites = false;
 *   
 *   RV3032::Status st = rtc.begin(cfg);
 *   if (!st.ok()) return;
 *   st = rtc.probe();  // Explicit address-communication check; not identity.
 *   if (!st.ok()) return;
 *
 *   RV3032::DateTime observed{};
 *   st = rtc.readTime(observed);  // One strict calendar burst read.
 * }
 * @endcode
 */

#pragma once

#include <stddef.h>
#include "Status.h"
#include "Config.h"
#include "Version.h"

namespace RV3032 {

/**
 * @enum DriverState
 * @brief Driver lifecycle and health state
 * 
 * Reflects current operational health of the device:
 * - UNINIT: begin() never called or end() called
 * - READY: callbacks bound and no tracked failure is outstanding
 * - DEGRADED: one or more consecutive tracked failures below the threshold
 * - OFFLINE: consecutive tracked failures reached the threshold; calls remain allowed
 */
enum class DriverState : uint8_t {
  UNINIT,    ///< Never initialized, begin() not called or end() called
  READY,     ///< Callbacks bound; no current tracked failure
  DEGRADED,  ///< Frequent errors (1 to offlineThreshold-1 consecutive failures)
  OFFLINE    ///< Observational failure threshold reached; operations remain allowed
};

/**
 * @struct DateTime
 * @brief Date and time representation for RTC operations
 * 
 * All values are in decimal (not BCD). Year is full 4-digit value (e.g., 2026).
 */
struct DateTime {
  uint16_t year = 0;     ///< Year (full value, e.g., 2026, range: 2000-2099)
  uint8_t month = 0;     ///< Month (1-12, 1=January)
  uint8_t day = 0;       ///< Day of month (1-31)
  uint8_t hour = 0;      ///< Hour (0-23, 24-hour format)
  uint8_t minute = 0;    ///< Minute (0-59)
  uint8_t second = 0;    ///< Second (0-59)
  uint8_t weekday = 0;   ///< User-assigned weekday value (0-6)
};

/**
 * @enum TimestampSource
 * @brief Hardware timestamp source blocks.
 */
enum class TimestampSource : uint8_t {
  TLow = 0,   ///< Temperature-low event timestamp
  THigh = 1,  ///< Temperature-high event timestamp
  Evi = 2     ///< External event input timestamp
};

/**
 * @struct Timestamp
 * @brief Decoded hardware timestamp block.
 */
struct Timestamp {
  uint8_t count = 0;          ///< Raw timestamp event count
  bool timeValid = false;     ///< False for a reset/empty all-zero block.
  bool hasHundredths = false; ///< True only for EVI timestamps
  uint8_t hundredths = 0;     ///< Hundredths of a second for EVI timestamps
  DateTime time;              ///< Captured date/time, weekday computed from date
};

/**
 * @struct StatusFlags
 * @brief Decoded status register flags
 */
struct StatusFlags {
  bool tempHigh = false;     ///< THF: Temperature high flag
  bool tempLow = false;      ///< TLF: Temperature low flag
  bool update = false;       ///< UF: Periodic time update flag
  bool timer = false;        ///< TF: Periodic countdown timer flag
  bool alarm = false;        ///< AF: Alarm flag
  bool event = false;        ///< EVF: External event flag
  bool powerOnReset = false; ///< PORF: Power-on reset flag
  bool voltageLow = false;   ///< VLF: Voltage low flag
};

/**
 * @struct ValidityFlags
 * @brief Power and validity-related flags
 */
struct ValidityFlags {
  bool powerOnReset = false;   ///< PORF: Power-on reset flag
  bool voltageLow = false;     ///< VLF: Voltage low flag
  /// BSF: backup switchover flag. Always reads 0 while switchover is
  /// disabled (BSM=00/11), and is cleared automatically at POR, so it
  /// cannot evidence a switchover across a power cycle.
  bool backupSwitched = false;
  bool timeInvalid = false;    ///< True when PORF or VLF indicates invalid time
};

/**
 * @struct AlarmConfig
 * @brief Configuration for RTC alarm functionality
 * 
 * Each time component can be individually enabled for matching.
 */
struct AlarmConfig {
  uint8_t minute = 0;       ///< Alarm minute (0-59)
  uint8_t hour = 0;         ///< Alarm hour (0-23)
  uint8_t date = 0;         ///< Alarm date (1-31), or 0 for the documented inactive POR state
  bool matchMinute = false; ///< Enable minute matching
  bool matchHour = false;   ///< Enable hour matching
  bool matchDate = false;   ///< Enable date matching (day of month)
};

/**
 * @enum ClkoutFrequency
 * @brief Clock output frequencies available on CLKOUT pin
 */
enum class ClkoutFrequency : uint8_t {
  Hz32768 = 0,  ///< 32.768 kHz (crystal frequency)
  Hz1024 = 1,   ///< 1024 Hz
  Hz64 = 2,     ///< 64 Hz
  Hz1 = 3       ///< 1 Hz (one pulse per second)
};

/**
 * @enum TimerFrequency
 * @brief Periodic timer countdown frequencies
 */
enum class TimerFrequency : uint8_t {
  Hz4096 = 0,   ///< 4096 Hz (clock source for timer)
  Hz64 = 1,     ///< 64 Hz
  Hz1 = 2,      ///< 1 Hz (one tick per second)
  Hz1_60 = 3    ///< 1/60 Hz (one tick per minute)
};

/**
 * @enum EviDebounce
 * @brief External event input edge/level qualification settings (EVI ET bits)
 *
 * The vendor ET field always detects the selected edge. Nonzero values also
 * sample the selected high/low level at the stated frequency, providing the
 * documented debounce/level qualification.
 */
enum class EviDebounce : uint8_t {
  None = 0,   ///< Selected edge only; no level detection
  Hz256 = 1,  ///< Edge plus selected-level detection sampled at 256 Hz
  Hz64 = 2,   ///< Edge plus selected-level detection sampled at 64 Hz
  Hz8 = 3     ///< Edge plus selected-level detection sampled at 8 Hz
};

/**
 * @struct EviConfig
 * @brief Configuration for external event input functionality
 */
struct EviConfig {
  bool rising = false;              ///< Rising edge/high level vs falling edge/low level
  EviDebounce debounce = EviDebounce::None;  ///< ET edge/level qualification
  bool overwrite = false;           ///< Allow overwriting previous event timestamp
  bool synchronized = false;        ///< ESYN resets subsecond prescalers on the next event, then self-clears.
  bool clkoutStopDelay = false;      ///< CLKDE delays CLKOUT switch-off after I2C STOP
};

/** @brief Periodic update-event cadence selected by Control 1 USEL. */
enum class PeriodicUpdateFrequency : uint8_t {
  SECOND = 0, ///< Generate the periodic update event every second.
  MINUTE = 1, ///< Generate the periodic update event every minute.
};

/** @brief Trickle charger voltage mode selected by PMU TCM. */
enum class TrickleChargeMode : uint8_t {
  CHARGER_DISABLED = 0, ///< Charger disabled.
  V1_75 = 1,    ///< 1.75 V regulated mode in level switching; direct VDD charging in direct switching.
  V3_0 = 2,     ///< 3.0 V regulated mode under the vendor's level-mode/VDD conditions.
  V4_5 = 3,     ///< 4.5 V regulated mode under the vendor's level-mode/VDD conditions.
};

/** @brief Trickle charger series resistance selected by PMU TCR. */
enum class TrickleChargeResistance : uint8_t {
  OHM_600 = 0, ///< 600 ohms.
  KOHM_2 = 1,  ///< 2 kohms.
  KOHM_7 = 2,  ///< 7 kohms.
  KOHM_12 = 3, ///< 12 kohms.
};

/**
 * @brief Complete active CLKOUT oscillator/frequency configuration.
 * @note The value-initialized object matches the factory-delivery C0/C2/C3
 *       selection: direct output enabled, XTAL mode at 32.768 kHz, and a
 *       stored HF divider of 1 (8.192 kHz when HF mode is later selected).
 *       It is a request value, not evidence of the current chip state.
 */
struct ClkoutConfig {
  bool enabled = true; ///< Direct NCLKE enable; interrupt-selected CLKOUT may still activate when false.
  bool highFrequencyMode = false; ///< True for programmable high-frequency mode.
  ClkoutFrequency xtalFrequency = ClkoutFrequency::Hz32768; ///< Crystal-derived selection.
  uint16_t highFrequencyDivider = 1; ///< Stored range 1..8192; output = value * 8192 Hz.
};

/** @brief CLKOUT delay and interrupt-controlled source selection. */
struct ClockInterruptMaskConfig {
  bool longStopDelay = false; ///< 75 ms rather than 1.4 ms after I2C STOP.
  bool interruptDelayEnabled = false; ///< Add the documented 3.9..5.9 ms delay.
  bool eventSource = false; ///< Select external-event interrupt EI.
  bool alarmSource = false; ///< Select alarm interrupt AI.
  bool timerSource = false; ///< Select countdown-timer interrupt TI.
  bool updateSource = false; ///< Select periodic-update interrupt UI.
  bool tempHighSource = false; ///< Select high-temperature interrupt THI.
  bool tempLowSource = false; ///< Select low-temperature interrupt TLI.
};

/** @brief Temperature threshold, event latch, and interrupt configuration. */
struct TemperatureEventConfig {
  int8_t lowThresholdC = 0; ///< Signed low threshold in whole degrees C.
  int8_t highThresholdC = 0; ///< Signed high threshold in whole degrees C.
  bool lowEventEnabled = false; ///< Enable low-temperature event capture.
  bool highEventEnabled = false; ///< Enable high-temperature event capture.
  bool lowInterruptEnabled = false; ///< Enable low-temperature interrupt.
  bool highInterruptEnabled = false; ///< Enable high-temperature interrupt.
  bool lowTimestampOverwrite = false; ///< Allow low timestamp overwrite.
  bool highTimestampOverwrite = false; ///< Allow high timestamp overwrite.
};

/** @brief Result from two matching calibrated temperature samples. */
struct CoherentTemperatureResult {
  int16_t raw = 0; ///< Signed 12-bit TEMP value in 1/16 degree C units.
  float celsius = 0.0f; ///< Calibrated temperature in degrees C.
};

/** @brief Result of a status-first cooperative calendar snapshot. */
struct TimeSnapshot {
  DateTime time{}; ///< Decoded time when timeValid is true.
  StatusFlags statusFlags{}; ///< Typed flags decoded from the same Status callback.
  uint8_t statusRaw = 0; ///< Status byte observed before calendar access.
  bool statusValid = false; ///< True after the Status read succeeded.
  bool timeValid = false; ///< False when PORF/VLF prevented calendar access.
};

/** @brief Evidence from the verified calendar-set and invalid-flag-clear job. */
struct VerifiedTimeSetReport {
  DateTime requested{}; ///< Requested calendar, including its user-assigned weekday.
  DateTime verified{}; ///< Last accepted calendar readback.
  Status calendarWriteStatus = Status::Ok(); ///< Exact normalized callback result; meaningful only when calendarWriteAttempted is true.
  Status statusWriteStatus = Status::Ok(); ///< Exact normalized callback result; meaningful only when statusWriteAttempted is true.
  uint8_t statusBefore = 0; ///< Status observed before any mutation.
  uint8_t statusBeforeClear = 0; ///< Fresh pre-clear Status retained as side-effect evidence.
  uint8_t statusAfter = 0; ///< Status read back after the W0C write.
  bool calendarWriteAttempted = false; ///< True after the sole calendar write callback was invoked.
  bool statusWriteAttempted = false; ///< True after the sole Status write callback was invoked.
  bool calendarWriteAmbiguous = false; ///< Effective write instruction failed after dispatch and may have committed.
  bool statusWriteAmbiguous = false; ///< Effective write instruction failed after dispatch and may have committed.
  bool verifiedAfterAmbiguousWrite = false; ///< Readback proved at least one ambiguous write committed as intended.
  bool verifiedValid = false; ///< `verified` contains an accepted calendar readback.
  bool statusBeforeValid = false; ///< `statusBefore` was read successfully.
  bool statusBeforeClearValid = false; ///< `statusBeforeClear` was read successfully.
  bool statusAfterValid = false; ///< `statusAfter` was read successfully.
  bool temperatureHighWasSetBeforeClear = false; ///< THF was set immediately before its unavoidable clear.
  bool temperatureLowWasSetBeforeClear = false; ///< TLF was set immediately before its unavoidable clear.
};

/** @brief Typed address selector for persistent configuration inspection. */
enum class ConfigurationEepromRegister : uint8_t {
  PMU = 0xC0, ///< Persistent PMU byte.
  OFFSET = 0xC1, ///< Persistent frequency-offset byte.
  CLKOUT1 = 0xC2, ///< Persistent CLKOUT divider low byte.
  CLKOUT2 = 0xC3, ///< Persistent CLKOUT mode/divider high byte.
  TEMPERATURE_REFERENCE0 = 0xC4, ///< Persistent temperature reference low byte.
  TEMPERATURE_REFERENCE1 = 0xC5, ///< Persistent temperature reference high byte.
};

static constexpr uint8_t USER_EEPROM_SIZE = 32; ///< Persistent user EEPROM size.
static constexpr uint8_t USER_EEPROM_JOB_MAX_BYTES = 16; ///< Per-job byte bound.
static constexpr uint32_t READ_TIME_OPERATION_TIMEOUT_MS = 200; ///< Default snapshot deadline.
static constexpr uint32_t SET_TIME_OPERATION_TIMEOUT_MS = 700; ///< Default verified-set deadline.
static constexpr uint32_t BACKUP_SWITCH_OPERATION_TIMEOUT_MS = 500;
static constexpr uint32_t BACKUP_SWITCH_OPERATION_TIMEOUT_MAX_MS = 1000;
static constexpr uint32_t PERSISTENT_ACCESS_RECOVERY_OPERATION_TIMEOUT_MS = 1000;
/// Reserved post-mutation verification interval; admission also needs margin.
static constexpr uint32_t MIN_SET_TIME_OPERATION_BUDGET_MS = 125;

/** @brief Verified terminal hardware state for a staged configuration job. */
enum class ConfigurationFinalState : uint8_t {
  UNCHANGED = 0, ///< No forward mutation was dispatched.
  REQUESTED_VERIFIED = 1, ///< Exact requested implemented bits were read back.
  SAFE_DISABLED_VERIFIED = 2, ///< The operation failed, but its safe gate was proven off.
  UNKNOWN = 3 ///< Neither requested nor safe terminal state could be proven.
};

/**
 * @brief Separate forward-operation and safe-state evidence.
 *
 * The first forward failure and first cleanup failure are retained separately.
 * A failed or ambiguous requested write is never replayed. `mutationAttempted`
 * means a forward mutating transport callback was actually dispatched; a
 * cleanup write does not set it.
 */
struct ConfigurationJobReport {
  Status operationStatus = Status::Ok(); ///< First forward-operation failure.
  Status cleanupStatus = Status::Ok(); ///< First safe-state/reconciliation failure.
  ConfigurationFinalState finalState = ConfigurationFinalState::UNCHANGED; ///< Proven terminal state.
  bool mutationAttempted = false; ///< A forward mutating callback was dispatched.
};

/** @brief Typed result from persistent configuration or user EEPROM reads. */
struct PersistentReadResult {
  uint8_t eepromAddress = 0; ///< First indirect EEPROM address read.
  uint8_t data[USER_EEPROM_JOB_MAX_BYTES] = {}; ///< Durably proven bytes.
  uint8_t length = 0; ///< Number of durably proven result bytes.
  Status operationStatus = Status::Ok(); ///< First forward operation failure.
  Status cleanupStatus = Status::Ok(); ///< First access-state cleanup failure.
  bool persistentVerified = false; ///< True when every requested byte was proven, even if cleanup later failed.
  bool cleanupVerified = false; ///< True when access-state cleanup was proven.
};

/** @brief Partial-progress and cleanup evidence for a user EEPROM write job. */
struct UserEepromWriteReport {
  uint8_t offset = 0; ///< User EEPROM offset requested.
  uint8_t requestedLength = 0; ///< Number of bytes requested.
  uint8_t completedBytes = 0; ///< Bytes whose requested operation completed.
  uint8_t durablyVerifiedBytes = 0; ///< Bytes proven through READ_ONE.
  Status operationStatus = Status::Ok(); ///< First forward operation failure.
  Status cleanupStatus = Status::Ok(); ///< First access-state cleanup failure.
  bool cleanupVerified = false; ///< True when access-state cleanup was proven.
};

/** @brief Terminal semantic outcome of primary-cell provisioning. */
enum class PrimaryCellConfigurationOutcome : uint8_t {
  NOT_ATTEMPTED = 0,
  ALREADY_CONFIGURED = 1,
  EEPROM_UPDATED = 2,
  FAILED = 3,
};

/** @brief Operation phase responsible for a primary-cell ensure failure. */
enum class PrimaryCellFailureStage : uint8_t {
  NONE = 0,
  PRECONDITION = 1, ///< Reserved compatibility value; admission failures do not mutate the report.
  PREPARE_ACCESS = 2,
  READ_PERSISTENT = 3,
  WRITE_PERSISTENT = 4,
  VERIFY_PERSISTENT = 5,
  CLEANUP = 6,
  SETTLE = 7,
};

/** @brief Detailed operation and cleanup evidence from primary-cell ensure. */
struct PrimaryCellConfigurationReport {
  /// High-level terminal outcome.
  PrimaryCellConfigurationOutcome outcome =
      PrimaryCellConfigurationOutcome::NOT_ATTEMPTED;
  /// Failure phase, including cleanup or settling after forward success.
  PrimaryCellFailureStage failureStage = PrimaryCellFailureStage::NONE;
  /// First forward-path failure, or OK when forward work succeeded.
  Status operationStatus = Status::Ok();
  /// Access-state cleanup result, independent of operationStatus.
  Status cleanupStatus = Status::Ok();
  /// Persistent C0 observed before any EEPROM write.
  uint8_t persistentBefore = 0;
  /// Exact persistent C0 value derived from primary-cell policy.
  uint8_t persistentTarget = 0;
  /// Persistent C0 value observed during final verification.
  uint8_t persistentAfter = 0;
  /// Active C0 value observed during final verification.
  uint8_t activeAfter = 0;
  /// Control 1 value observed during final cleanup verification.
  uint8_t control1After = 0;
  /// persistentBefore contains direct EEPROM-read evidence.
  bool persistentBeforeValid = false;
  /// persistentAfter contains direct EEPROM-read evidence.
  bool persistentAfterValid = false;
  bool persistentTargetVerified = false; ///< Direct EEPROM read proved the exact derived primary-cell target.
  bool activeTargetVerified = false; ///< Active-C0 readback proved the exact derived persistent target.
  /// Exactly one wear-limited WRITE_ONE command was dispatched.
  bool writeCommandAttempted = false;
  /// Direct persistent readback proved the dispatched write durable.
  bool writeDurablyVerified = false;
  /// Access-state cleanup was verified or no mutation required cleanup.
  bool cleanupVerified = false;
  /// This attempt held EERD at 1 to prevent refresh from untrusted EEPROM.
  /// Check cleanupVerified for proof. The same object remembers the hold
  /// across end()/begin() even if a later attempt fails before cleanup.
  bool autoRefreshHeldDisabledForSafety = false;
};

/**
 * @struct SettingsSnapshot
 * @brief Cached configuration and runtime state that can be read without I2C.
 */
struct SettingsSnapshot {
  bool initialized = false;                   ///< True after begin() succeeds
  DriverState state = DriverState::UNINIT;     ///< Current driver state
  uint8_t i2cAddress = 0x51;                   ///< Active 7-bit address
  uint32_t i2cTimeoutMs = 0;                   ///< Active I2C timeout
  uint8_t offlineThreshold = 0;                ///< Failure threshold for OFFLINE
  bool hasNowMsHook = false;                   ///< True when Config::nowMs is set
  bool hasWaitMsHook = false;                  ///< True when Config::waitMs is set

  bool enableEepromWrites = false;             ///< Generic EEPROM writes enabled
  uint32_t eepromTimeoutMs = 0;                ///< Post-settle EEPROM busy-poll window
  bool eepromBusy = false;                     ///< True while generic persistence is active or queued
  Status eepromLastStatus = Status::Ok();      ///< Last EEPROM state-machine status
  Status eepromOperationStatus = Status::Ok(); ///< First forward failure in the current batch
  Status eepromCleanupStatus = Status::Ok();   ///< First cleanup failure in the current batch
  uint32_t eepromWriteCount = 0;               ///< Successful generic queue items since begin()
  uint32_t eepromWriteFailures = 0;            ///< Failed generic queue items since begin()
  uint8_t eepromQueueDepth = 0;                ///< Pending EEPROM queue depth
  bool jobBusy = false;                        ///< Ordinary or active generic EEPROM work
  bool primaryCellEnsureAttempted = false;     ///< Ensure latch for this lifecycle
  uint32_t lastOkMs = 0;                       ///< Timestamp of last successful tracked callback
  uint32_t lastErrorMs = 0;                    ///< Timestamp of last failed tracked callback
  Status lastError = Status::Ok();             ///< Most recent tracked callback failure
  uint8_t consecutiveFailures = 0;             ///< Consecutive tracked callback failures
  uint32_t totalFailures = 0;                  ///< Tracked failures this lifecycle
  uint32_t totalSuccess = 0;                   ///< Tracked successes this lifecycle
  /// Primary ensure callback timeout; appended for aggregate compatibility.
  uint32_t primaryCellI2cTimeoutMs = 0;
  /// EERD/C0 cleanup needs explicit recovery; appended for compatibility.
  /// Retained across end()/begin() on this object, including a callback rebind.
  /// Lifecycle reset and a raw PORF observation do not prove access cleanup.
  /// Cleared only by verified access-state recovery/cleanup.
  bool persistentAccessStateUnproven = false;
};

/** @brief Hardware EEPROM support flags read from TEMP_LSB. */
struct EepromHardwareFlags {
  bool busy = false;         ///< EEbusy: a command is still executing.
  bool writeFailed = false;  ///< Sticky EEF: a prior EEPROM write failed.
};

/**
 * @brief Typed driver for the supported RV-3032-C7 functions
 * 
 * begin() and end() are passive, zero-I/O lifecycle operations. probe() is
 * an explicit diagnostic read. Ordinary multi-transfer work advances through
 * pollJob(); queued generic persistence advances through pollEeprom() or
 * tick(). ensurePrimaryCellConfiguration() is the sole bounded synchronous
 * multi-callback operation and is never invoked by the lifecycle.
 * Password management is deliberately unsupported. Calendar and Unix
 * conversions cover 2000..2099; timezone and DST policy belong to the caller.
 * 
 * @par Threading Model
 * Not thread-safe. The application must serialize both this instance and the
 * shared device. The driver creates no task or lock.
 *
 * @par Persistence-producing setter admission
 * When generic persistence is enabled and only queued entries are pending, a
 * supported active-configuration setter may admit its cooperative job. Exact
 * queue capacity is checked after read/compute and before active mutation, so
 * pollJob() can return QUEUE_FULL without writing the active mirror. Exact
 * duplicates coalesce only against the newest pending value for that address.
 * The EEPROM engine never advances concurrently; unrelated jobs return BUSY.
 * 
 * @par Timing
 * pollJob() and pollEeprom() invoke at most maxInstructions transport callbacks;
 * a zero budget performs no I/O. tick() selects the generic surface with a
 * budget of one. Use isOrdinaryJobBusy() and isEepromPollable() to select the
 * surface that can advance. No-wait jobs have fixed callback bounds; jobs with
 * vendor waits also have exclusive, wrap-safe phase and operation deadlines.
 * Caller scheduling gaps are additional to no-wait callback bounds and consume
 * the elapsed-time budgets of deadline-driven jobs. The application must poll
 * often enough to leave time for verification and cleanup.
 * 
 * @par Resource Ownership
 * Config supplies synchronous transport callbacks and borrowed user contexts.
 * The application owns pins, bus setup, interrupts, recovery, and scheduling.
 * Callback code and user contexts must remain valid through end(); callbacks
 * must not re-enter this instance.
 * 
 * @par Memory
 * The driver uses only fixed-capacity storage and performs no heap allocation.
 * 
 * @par Error Handling
 * Status::inProgress() means work was admitted or remains pending, not that
 * the requested mutation is complete. Preserve terminal Status and inspect
 * the matching typed report for partial progress and cleanup evidence.
 */
class RV3032 {
 public:
  /** @name Lifecycle and configuration
   * @{
   */
  /**
   * @brief The driver object is neither copyable nor movable.
   * @details It owns live fixed-capacity cooperative state and a borrowed
   *          transport binding. Duplicating either could duplicate an
   *          in-flight wear-limited mutation.
   */
  RV3032() = default;
  RV3032(const RV3032&) = delete;
  RV3032& operator=(const RV3032&) = delete;
  RV3032(RV3032&&) = delete;
  RV3032& operator=(RV3032&&) = delete;

  /**
   * @brief Passively bind and validate configuration
   * 
   * @param config Hardware and behavior configuration
   * @return OK when callbacks are bound, BUSY on a second lifecycle begin, or
   *         INVALID_CONFIG when a callback, address, timeout, EEPROM window,
   *         or offline threshold violates Config's documented contract.
   * @note Performs zero transport/wait callbacks and does not prove presence,
   *       apply PMU policy, clear flags, or queue persistence. Call probe()
   *       explicitly when address-communication evidence is required.
   *       Retains any persistentAccessStateUnproven evidence across lifecycles.
   */
  Status begin(const Config& config);

  /**
   * @brief Advance generic EEPROM persistence by at most one instruction
   * 
   * @param nowMs Current monotonic time in milliseconds
   * @return NOT_INITIALIZED before begin(), BUSY while an ordinary job owns
   *         the engine, or the exact progress/terminal result from
   *         pollEeprom(nowMs, 1, ...).
   * @note Performs no work before begin(). It never advances an ordinary job,
   *       probes or recovers the device, or invokes primary-cell provisioning.
   *       A cached terminal EEPROM failure is returned again until a new batch
   *       or lifecycle reset; callers may explicitly discard the Status.
   */
  Status tick(uint32_t nowMs);

  /**
   * @brief End the lifecycle unconditionally with zero callbacks
   * 
   * @note Queued and active work is abandoned. An already issued silicon write
   *       cannot be undone. Abandoning persistent cleanup discards the saved
   *       C0/Control 1 restoration snapshot. Abandoned access cleanup retains
   *       SettingsSnapshot::persistentAccessStateUnproven across rebinding.
   *       After a new begin(), explicitly start and poll
   *       startPersistentAccessStateRecoveryJob() with the application's
   *       intended C0, then inspect the restoration report. Neither begin(),
   *       probe(), nor recover() proves access cleanup or clears this latch.
   */
  void end();

  /**
   * @brief Check if library is initialized
   * 
   * @return true if begin() succeeded
   */
  bool isInitialized() const { return _initialized; }

  /**
   * @brief Get current configuration
   * 
   * @return Reference to active configuration
   */
  const Config& getConfig() const { return _config; }

  /** @} */

  /** @name Driver State and Health
   * @{
   */

  /**
   * @brief Probe address response and Status-register communication
   * 
   * Performs exactly one raw Status-register read.
   * Requires begin() so I2C callbacks are configured.
   * Does NOT modify configuration or initialize the driver.
   * Does NOT update health tracking or driver state.
   * Can be called anytime after begin().
   * 
   * @note A successful read proves communication for this transaction only.
   *       It cannot prove silicon identity because another device may respond
   *       at address 0x51 with readable register 0x0D.
   * @return OK on address response and communication, DEVICE_NOT_FOUND on address NACK,
   *         or the original timeout/data-NACK/bus error on other failures.
   */
  Status probe();

  /**
   * @brief Perform one tracked read-only health re-probe
   * @return The tracked Status-register callback result; address NACK maps to
   *         DEVICE_NOT_FOUND.
   * @note Does not recover the physical bus, reapply configuration, provision
   *       primary-cell policy, start persistence, or reset the ensure latch.
   */
  Status recover();

  /**
   * @brief Get current driver state
   * @return UNINIT, READY, DEGRADED, or OFFLINE
   */
  DriverState state() const { return _driverState; }

  /**
   * @brief Alias for state() for cross-driver diagnostics
   * @return UNINIT, READY, DEGRADED, or OFFLINE
   */
  DriverState driverState() const { return state(); }

  /**
   * @brief Get cached configuration and runtime state without performing I2C.
   * @param[out] out Snapshot of the current cached state.
   * @return Status::Ok() always.
   */
  Status getSettings(SettingsSnapshot& out) const;

  /**
   * @brief Get cached configuration and runtime state without performing I2C.
   * @return Snapshot of the current cached state.
   */
  SettingsSnapshot getSettings() const {
    SettingsSnapshot out;
    (void)getSettings(out);
    return out;
  }

  /**
   * @brief Get timestamp of the last successful tracked transport callback
   * @return Milliseconds timestamp from driver timebase
   */
  uint32_t lastOkMs() const { return _lastOkMs; }

  /**
   * @brief Get the most recent tracked transport callback error
   * @return Status with error code, detail, and message
   */
  Status lastError() const { return _lastError; }

  /**
   * @brief Get consecutive tracked transport callback failure count
   * @return Number of callback failures since the last tracked success
   */
  uint8_t consecutiveFailures() const { return _consecutiveFailures; }

  /**
   * @brief Get total failure count
   * @return Tracked callback failures since begin() (wraps after UINT32_MAX)
   */
  uint32_t totalFailures() const { return _totalFailures; }

  /**
   * @brief Get total success count
   * @return Tracked callback successes since begin() (wraps after UINT32_MAX)
   */
  uint32_t totalSuccess() const { return _totalSuccess; }

  /**
   * @brief Get timestamp of the last tracked transport callback error
   * @return Milliseconds timestamp from driver timebase, 0 if no error yet
   */
  uint32_t lastErrorMs() const { return _lastErrorMs; }

  /** @} */

  /** @name EEPROM Status
   * @{
   */

  /**
   * @brief Check whether generic configuration persistence is active or queued.
   * 
   * @return true if the generic EEPROM engine is active or queue entries are pending
   * @note Explicit configuration/user EEPROM jobs use isOrdinaryJobBusy()
   *       and pollJob().
   */
  bool isEepromBusy() const;

  /**
   * @brief Check whether generic EEPROM work can advance on its own surface.
   * @return true when initialized, generic work is queued/active, and no
   *         ordinary job owns the device. Select pollEeprom()/tick() with this
   *         predicate; otherwise advance isOrdinaryJobBusy() via pollJob().
   */
  bool isEepromPollable() const;

  /**
   * @brief Get status of the current or last generic persistence batch.
   * 
   * @return IN_PROGRESS while generic work is active; otherwise semantic
   *         EEPROM_CLEANUP_FAILED when cleanup failed, the first forward item
   *         error, or OK. Cleanup has terminal precedence.
   * @note An ordinary item failure is returned at that item boundary and later
   *       queued items remain available for a subsequent poll. Starting a new
   *       batch after the queue becomes idle clears the prior batch status.
   *       SettingsSnapshot::eepromOperationStatus and eepromCleanupStatus
   *       retain the exact independent first causes until that reset.
   */
  Status getEepromStatus() const;

  /**
   * @brief Get count of successful generic configuration-persistence items.
   * @return Completed queue items, including compare-equal no-write outcomes;
   *         wraps to zero after UINT32_MAX.
   * @note Does not count explicit user-EEPROM jobs or primary ensure.
   */
  uint32_t eepromWriteCount() const { return _eepromWriteCount; }

  /**
   * @brief Get count of failed generic configuration-persistence items.
   * @return Failed generic queue items; wraps to zero after UINT32_MAX.
   * @note Does not count explicit user-EEPROM jobs or primary ensure.
   */
  uint32_t eepromWriteFailures() const { return _eepromWriteFailures; }

  /**
   * @brief Get current generic configuration-persistence queue depth.
   * @return Number of pending queue items, excluding an active item
   */
  uint8_t eepromQueueDepth() const { return _eeprom.queueCount; }

  /**
   * @brief Advance generic configuration persistence with an instruction budget.
   *
   * @param now_ms Current monotonic time in milliseconds
   * @param maxInstructions Maximum backend I2C instructions to execute
   * @param[out] instructionsUsed Number of I2C instructions attempted
   * @return NOT_INITIALIZED before begin(), BUSY while an ordinary job owns
   *         the engine, an item error on failure, IN_PROGRESS while work
   *         continues, otherwise the cached terminal batch status.
   * @note BUSY can also be a terminal item error if the EEPROM was busy
   *       before a command. Select pollJob() with isOrdinaryJobBusy() and
   *       pollEeprom()/tick() with isEepromPollable().
   * @note The method may use the full supplied budget. tick(now_ms) delegates
   *       with a budget of one instruction. A zero budget performs no I2C and
   *       returns the current progress or terminal status.
   * @note An ordinary item failure is returned immediately, retains the
   *       remaining queue, and remains the batch status while later items are
   *       advanced by subsequent calls.
   * @warning Unproven C0/Control 1 cleanup cancels the queue and reports
   *          EEPROM_CLEANUP_FAILED. With verified access, an auxiliary cleanup
   *          error leaves later items queued. Expiry of the whole-item deadline
   *          always discards remaining items, even during the final settle.
   */
  Status pollEeprom(uint32_t now_ms, uint8_t maxInstructions, uint8_t& instructionsUsed);

  /** @} */

  /** @name Budgeted Job Operations
   * @{
   */

  /**
   * @brief Check whether budgeted job processing is active.
   *
   * @return true while an ordinary job or an active generic EEPROM item is
   *         using its independent fixed storage.
   * @note Pending generic queue entries that have not started are reported by
   *       isEepromBusy() but do not make this method true. Continue through the
   *       polling surface that admitted the work.
   */
  bool isJobBusy() const;

  /**
   * @brief Check whether an ordinary budgeted job is active.
   *
   * @return true only for work advanced through pollJob().
   * @note Use this predicate to select the polling surface. isJobBusy()
   *       retains its legacy combined behavior and also reports an active
   *       generic EEPROM item; isEepromBusy() reports generic active or queued
   *       work. isEepromPollable() selects the available generic surface.
   */
  bool isOrdinaryJobBusy() const;

  /**
   * @brief Get the current or last shared job status.
   *
   * @return IN_PROGRESS while an ordinary job is active, BUSY while an active
   *         generic EEPROM item owns its separate polling surface, otherwise
   *         the last terminal ordinary-job status.
   * @note BUSY can also be the cached terminal result of a guard refusal.
   *       Use isOrdinaryJobBusy() and isEepromPollable() to select work.
   *       Completed typed get*JobResult() accessors retain their terminal
   *       Status and saved report while generic EEPROM work runs.
   */
  Status getJobStatus() const;

  /**
   * @brief Copy the completed timer configuration report.
   * @param[out] out Completed report; unchanged when no result is available.
   * @return IN_PROGRESS or JOB_RESULT_UNAVAILABLE without changing `out`;
   *         otherwise the exact terminal job Status after copying `out`.
   */
  Status getSetTimerJobResult(ConfigurationJobReport& out) const;
  /**
   * @brief Copy the completed periodic-update configuration report.
   * @param[out] out Completed report; unchanged when no result is available.
   * @return IN_PROGRESS or JOB_RESULT_UNAVAILABLE without changing `out`;
   *         otherwise the exact terminal job Status after copying `out`.
   */
  Status getSetPeriodicUpdateJobResult(ConfigurationJobReport& out) const;
  /**
   * @brief Copy the completed backup-switch configuration report.
   * @param[out] out Completed report; unchanged when no result is available.
   * @return IN_PROGRESS or JOB_RESULT_UNAVAILABLE without changing `out`;
   *         otherwise the exact terminal job Status after copying `out`.
   */
  Status getSetBackupSwitchModeJobResult(ConfigurationJobReport& out) const;
  /**
   * @brief Copy the completed CLKOUT configuration report.
   * @param[out] out Completed report; unchanged when no result is available.
   * @return IN_PROGRESS or JOB_RESULT_UNAVAILABLE without changing `out`;
   *         otherwise the exact terminal job Status after copying `out`.
   */
  Status getSetClkoutConfigJobResult(ConfigurationJobReport& out) const;
  /**
   * @brief Copy the completed temperature-event configuration report.
   * @param[out] out Completed report; unchanged when no result is available.
   * @return IN_PROGRESS or JOB_RESULT_UNAVAILABLE without changing `out`;
   *         otherwise the exact terminal job Status after copying `out`.
   */
  Status getSetTemperatureEventConfigJobResult(
      ConfigurationJobReport& out) const;

  /**
   * @brief Start a budgeted periodic countdown timer configuration job.
   *
   * @param ticks Timer preset (0-4095). The vendor defines 0 as a non-running
   *              value; it is accepted only when enable is false so a valid
   *              inactive hardware state can be restored exactly.
   * @param freq Timer clock frequency
   * @param enable Start timer immediately if true
   * @return IN_PROGRESS if the job was accepted, BUSY if another job is active,
   *         INVALID_PARAM for invalid values, or NOT_INITIALIZED before begin().
   * @note Timer High writes bits 3:0 and writes reserved bits 7:4 as zero.
   *       Requires TIE=0 before any write. Use this caller sequence: disable
   *       interrupt -> consume/clear flag if appropriate -> configure ->
   *       enable. One register read or write is one instruction.
   */
  Status startSetTimerJob(uint16_t ticks, TimerFrequency freq, bool enable);

  /**
   * @brief Start a budgeted volatile user-RAM read-modify-write job.
   *
   * @param reg Direct user-RAM address in `0x40..0x4F`
   * @param clearMask Bits to clear in the read value
   * @param setMask Bits to set after clearMask is applied
   * @return IN_PROGRESS if the job was accepted, BUSY if another job is active,
   *         INVALID_PARAM outside user RAM, or NOT_INITIALIZED before begin().
   * @note Computes `(current & ~clearMask) | setMask`, then writes the result through
   *       pollJob(). Status, control, calendar, unsupported password ranges,
   *       EEPROM-command, and reserved registers are deliberately not accepted.
   */
  Status startRegisterUpdateJob(uint8_t reg, uint8_t clearMask, uint8_t setMask);

  /**
   * @brief Start a budgeted volatile user RAM write job.
   *
   * @param offset Offset inside user RAM (0-15)
   * @param buf Source buffer copied into the driver's fixed job buffer
   * @param len Number of bytes to write
   * @return IN_PROGRESS if the job was accepted, BUSY if another job is active,
   *         INVALID_PARAM for invalid ranges, or NOT_INITIALIZED before begin().
   * @note Writes larger than the single-transfer limit are chunked by pollJob().
   */
  Status startWriteUserRamJob(uint8_t offset, const uint8_t* buf, size_t len);

  /**
   * @brief Advance the active explicit job with an instruction budget.
   *
   * @param now_ms Current monotonic time in milliseconds
   * @param maxInstructions Maximum backend I2C instructions to execute
   * @param[out] instructionsUsed Number of I2C instructions attempted
   * @return NOT_INITIALIZED before begin(), BUSY when generic EEPROM work owns
   *         the engine, IN_PROGRESS while the active job remains, otherwise
   *         the cached terminal job status. A hard deadline never permits
   *         another callback; if persistent cleanup was still required, the
   *         terminal status is EEPROM_CLEANUP_FAILED rather than an
   *         unqualified timeout.
   * @note A zero budget performs no I2C and returns the current progress or
   *       terminal status.
   * @note A guard can end the job with BUSY, cached until the next job.
   *       Choose pollJob() with isOrdinaryJobBusy() and pollEeprom()/tick()
   *       with isEepromPollable(). BUSY alone does not imply EEPROM work.
   * @warning If INTERNAL_STATE_ERROR follows an already-issued staged
   *          mutation and no existing reconciliation path applies, the final
   *          hardware state is unverified. Reinspect and reinitialize the
   *          affected product policy before deployment.
   */
  Status pollJob(uint32_t now_ms, uint8_t maxInstructions, uint8_t& instructionsUsed);

  /**
   * @brief Start a status-first calendar snapshot job.
   *
   * Admission performs zero I2C and stores a wrap-safe operation deadline.
   * Each pollJob() instruction invokes at most one transport callback. Typed
   * PORF or VLF evidence from that Status read short-circuits the job with
   * `timeValid=false`.
   *
   * @param nowMs Current application monotonic time.
   * @param operationTimeoutMs Whole-operation timeout through `1000` ms. The
   *        minimum is 2 ms with a clock hook. Without one it is derived from
   *        the two callback bounds so every admitted job can dispatch both.
   * @return IN_PROGRESS when admitted, or a zero-I/O validation/admission error.
   */
  Status startReadTimeSnapshotJob(
      uint32_t nowMs,
      uint32_t operationTimeoutMs = READ_TIME_OPERATION_TIMEOUT_MS);
  /**
   * @brief Copy the completed status-first calendar snapshot result.
   * @return IN_PROGRESS while this job is active, JOB_RESULT_UNAVAILABLE before
   *         a matching completion or after another job, otherwise the exact
   *         terminal status of the matching job.
   * @note On IN_PROGRESS or JOB_RESULT_UNAVAILABLE, `out` is unchanged. Results
   *       remain available until another job is admitted.
   */
  Status getReadTimeSnapshotJobResult(TimeSnapshot& out) const;

  /**
   * @brief Start a verified calendar set followed by the named PORF/VLF clear.
   *
   * The caller's user-assigned weekday is range-validated and written exactly.
   * Admission performs zero I2C. Calendar and Status writes are each attempted
   * at most once and ambiguous callback failures are reconciled by later
   * readback. The Status payload is the fixed value 0xFC, preserving
   * UF/TF/AF/EVF even if they become set between the pre-clear read and write.
   * Clearing PORF/VLF necessarily also clears THF/TLF; the completed report
   * records their fresh pre-clear state.
   *
   * @param value Requested calendar value; `weekday` must be in 0..6.
   * @param nowMs Current application monotonic time.
   * @param operationTimeoutMs Whole-operation timeout through `1000` ms. The
   *        minimum is 127 ms with a clock hook. Without one it is derived from
   *        the seven callback bounds and the shared mutation cutoff so every
   *        admitted job can dispatch both forward writes.
   * @return IN_PROGRESS when admitted, or a zero-I/O validation/admission error.
   */
  Status startSetTimeAndClearInvalidFlagsVerifiedJob(
      const DateTime& value,
      uint32_t nowMs,
      uint32_t operationTimeoutMs = SET_TIME_OPERATION_TIMEOUT_MS);
  /**
   * @brief Copy the completed verified calendar-set result and mutation evidence.
   * @return IN_PROGRESS while this job is active, JOB_RESULT_UNAVAILABLE before
   *         a matching completion or after another job, otherwise the exact
   *         terminal status of the matching job.
   * @note On IN_PROGRESS or JOB_RESULT_UNAVAILABLE, `out` is unchanged. A
   *       terminal failure after mutation still copies the complete report.
   */
  Status getSetTimeAndClearInvalidFlagsVerifiedJobResult(
      VerifiedTimeSetReport& out) const;

  /**
   * @brief Start an explicit, directly verified configuration EEPROM read.
   * @param reg Typed C0..C5 configuration EEPROM selector. Password registers
   *            are unsupported and deliberately excluded.
   * @param nowMs Current monotonic time.
   * @param operationTimeoutMs Whole-operation timeout in the derived minimum
   *       through `10000` ms. The minimum reserves cleanup, two 1 ms READ_ONE
   *       settles, a 1 ms deadline margin, and one callback timeout with a
   *       clock hook (21 without one). This admits one byte with fast callbacks;
   *       allow extra time for slow callbacks, more bytes, an initially busy
   *       device, and owner scheduling gaps.
   * @return IN_PROGRESS when admitted, or a zero-I/O validation/admission error.
   * @note The start call performs zero I2C. Reads remain available when generic
   *       writes are disabled. Direct access temporarily changes EERD and
   *       active C0. Success requires verified C0 restoration and EERD clear.
   */
  Status startReadConfigurationEepromJob(
      ConfigurationEepromRegister reg,
      uint32_t nowMs,
      uint32_t operationTimeoutMs = 4000);
  /**
   * @brief Start an indirect, directly verified user EEPROM read job.
   * @param offset Public user EEPROM offset in `0..31`.
   * @param length Byte count in `1..16`; the range must not cross offset 31.
   * @param nowMs Current monotonic time.
   * @param operationTimeoutMs Whole-operation timeout in the derived minimum
   *       through `10000` ms.
   * @return IN_PROGRESS when admitted, or a zero-I/O validation/admission error.
   * @note The start call performs zero I2C. Each reported byte is proven by an
   *       adaptive two-READ_ONE sequence; cleanup is also verified.
   */
  Status startReadUserEepromJob(
      uint8_t offset,
      uint8_t length,
      uint32_t nowMs,
      uint32_t operationTimeoutMs = 4000);
  /**
   * @brief Start a compare-before-write, directly verified user EEPROM write.
   * @param offset Public user EEPROM offset in `0..31`.
   * @param data Source bytes; copied into fixed driver storage on admission.
   * @param length Byte count in `1..16`; the range must not cross offset 31.
   * @param nowMs Current monotonic time.
   * @param operationTimeoutMs Whole-operation timeout in the derived minimum
   *       through `10000` ms.
   * @return IN_PROGRESS when admitted, or a zero-I/O validation/admission error.
   * @note Requires Config::enableEepromWrites. Every changed byte permits at
   *       most one WRITE_ONE command and requires direct persistent readback.
   *       The minimum reserves post-write proof/cleanup, two 1 ms READ_ONE
   *       settles, a 1 ms deadline margin, and one callback timeout with a
   *       clock hook (27 without one). This admits the first byte with fast
   *       callbacks. Allow extra time for slow callbacks, more bytes, an
   *       initially busy device, and owner scheduling gaps.
   *       A failure stops before later bytes and the report retains verified
   *       partial progress.
   */
  Status startWriteUserEepromJob(
      uint8_t offset,
      const uint8_t* data,
      uint8_t length,
      uint32_t nowMs,
      uint32_t operationTimeoutMs = 6000);
  /**
   * @brief Copy the completed persistent-read result without consuming it.
   * @return IN_PROGRESS while the matching job is active,
   *         JOB_RESULT_UNAVAILABLE before a matching completion or after a
   *         different job, otherwise the exact terminal job status.
   * @note Performs zero I2C. On IN_PROGRESS or JOB_RESULT_UNAVAILABLE, `out`
   *       is unchanged. `length` counts only bytes positively proven.
   */
  Status getPersistentReadJobResult(PersistentReadResult& out) const;
  /**
   * @brief Copy the completed user EEPROM write report without consuming it.
   * @return IN_PROGRESS while the matching job is active,
   *         JOB_RESULT_UNAVAILABLE before a matching completion or after a
   *         different job, otherwise the exact terminal job status.
   * @note Performs zero I2C and leaves `out` unchanged when unavailable.
   */
  Status getUserEepromWriteJobResult(UserEepromWriteReport& out) const;

  /**
   * @brief Recover an unproven EEPROM access state or release a primary-cell safety hold.
   * @param desiredC0 Exact implemented active-PMU value to restore. Bit 7 and
   *        all reserved bits must be zero.
   * @param nowMs Current monotonic time.
   * @param operationTimeoutMs Exclusive whole-operation deadline. Admission
   *        derives the executable minimum from the EEPROM busy window, five
   *        callbacks, and the selected backup activation settle.
   * @param chargePolicy Safe default rejects a nonzero TCM combined with
   *        Direct/Level BSM. ALLOW_BACKUP_CHARGING explicitly permits it.
   * @return IN_PROGRESS when admitted, or a zero-I/O admission error.
   * @note The job waits for EEbusy to clear, writes and verifies desiredC0,
   *       clears and verifies EERD while preserving every other implemented
   *       Control 1 bit, then honors the backup activation settle. It never
   *       issues an EEPROM command. Exact C0/Control 1 proof clears
   *       SettingsSnapshot::persistentAccessStateUnproven; a later settle
   *       timeout remains an operation timeout without re-latching it.
   *       This explicit recovery remains available with generic writes disabled
   *       and after end()/begin() on the same object. The caller supplies the
   *       intended C0 because end() discards the former restoration snapshot.
   *       A failed EEbusy read or ready-phase timeout is retained as the
   *       operation error while bounded direct restoration still proceeds.
   * @warning Proof of active C0 and Control 1 releases the safety hold.
   *          Clearing EERD lets the next automatic refresh load the stored C0
   *          that ensure could not verify. Prefer a later primary-cell ensure
   *          when possible, or run it soon after recovery.
   */
  Status startPersistentAccessStateRecoveryJob(
      uint8_t desiredC0,
      uint32_t nowMs,
      uint32_t operationTimeoutMs =
          PERSISTENT_ACCESS_RECOVERY_OPERATION_TIMEOUT_MS,
      BackupChargePolicy chargePolicy =
          BackupChargePolicy::REQUIRE_CHARGER_OFF);

  /** @brief Copy the last persistent-access recovery report. */
  Status getPersistentAccessStateRecoveryJobResult(
      ConfigurationJobReport& out) const;

  /** @} */

  /** @name Time/Date Operations
   * @{
   */

  /**
   * @brief Read current time and date in one strict calendar burst.
   * 
   * @param[out] out Structure to receive current date/time
   * @return OK on success, INVALID_DATETIME on invalid BCD, error on I2C failure
   * @note This helper does not read Status or clear flags. Use
   *       startReadTimeSnapshotJob() when validity flags must be checked first.
   *       This single coherent read remains available while cooperative work is
   *       pending; the application must still serialize transport ownership.
   * @warning The hardware stores only a two-digit year and has no century bit.
   *          After 2099 it wraps to `00`, which this API necessarily reports as
   *          2000. The application must enforce its own century policy.
   */
  Status readTime(DateTime& out);

  /**
   * @brief Read the current hundredths-of-a-second counter.
   * @param[out] hundredths Strictly decoded BCD value in the range 0..99.
   * @return OK on success, INVALID_DATETIME on malformed BCD, or transport error.
   * @note This is one independent read. Use it only when the application can
   *       tolerate rollover relative to a separate readTime() call.
   *       It remains available while cooperative work is pending; the
   *       application must still serialize transport ownership.
   */
  Status readHundredths(uint8_t& hundredths);

  /**
   * @brief Set RTC time and date in one calendar burst.
   * 
   * @param time Date/time structure with values to set
   * @return Status::Ok() on success, error on validation or I2C failure
   * @return BUSY while ordinary work or queued/active persistence is pending.
   * @note Weekday is user-assigned: values 0..6 are accepted without requiring
   *       agreement with the date and are written unchanged. Writing Seconds resets the
   *       chip's hundredths counter and the 4096 Hz through 1 Hz prescalers.
   *       This helper does not verify readback or clear Status flags. Use
   *       startSetTimeAndClearInvalidFlagsVerifiedJob() for that contract.
   *       The calendar mutation is active-only and does not use EEPROM.
   */
  Status setTime(const DateTime& time);

  /**
   * @brief Read current time as Unix timestamp
   * 
   * @param[out] out Unix timestamp (seconds since Jan 1, 1970 00:00:00 UTC)
   * @return Status::Ok() on success, error otherwise
   * @note RTC does not store timezone information. Interprets time as UTC. The
   *       hardware has no century bit; after 2099 its `00` year is necessarily
   *       reported as 2000.
   */
  Status readUnix(uint32_t& out);

  /**
   * @brief Set RTC time from Unix timestamp
   * 
   * @param ts Unix timestamp (seconds since epoch)
   * @return Status::Ok() on success, error otherwise
   * @return BUSY while ordinary work or queued/active persistence is pending.
   * @note Active-only calendar mutation; no EEPROM is involved.
   */
  Status setUnix(uint32_t ts);

  /** @} */

  /** @name Alarm Operations
   * @{
   */

  /**
   * @brief Set alarm time values
   * 
   * @param minute Alarm minute (0-59)
   * @param hour Alarm hour (0-23)
   * @param date Alarm date (day of month, 1-31), or 0 to restore the vendor
   *             deactivated comparator state (Date Alarm 00 with AE_D=0).
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note Requires AIE=0 and performs zero writes when AIE is set. Use this
   *       caller sequence: disable interrupt -> consume/clear flag if
   *       appropriate -> configure -> enable. Active-only; no EEPROM is
   *       involved. Does not enable matching or interrupt. Use setAlarmMatch()
   *       and enableAlarmInterrupt().
   */
  Status setAlarmTime(uint8_t minute, uint8_t hour, uint8_t date);

  /**
   * @brief Configure which alarm components are matched
   * 
   * @param matchMinute Enable minute matching
   * @param matchHour Enable hour matching
   * @param matchDate Enable date matching
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note Requires AIE=0 and performs zero writes when AIE is set. Use this
   *       caller sequence: disable interrupt -> consume/clear flag if
   *       appropriate -> configure -> enable. Active-only; no EEPROM is
   *       involved.
   * @warning Passing false for all three fields sets every AE bit. Per the
   *          vendor truth table this generates an alarm event every minute; it
   *          does not deactivate the comparator. Use setAlarmTime(..., ..., 0)
   *          for the deactivated AF-never-sets state.
   */
  Status setAlarmMatch(bool matchMinute, bool matchHour, bool matchDate);

  /**
   * @brief Read complete alarm configuration
   * 
   * @param[out] out Structure to receive alarm configuration
   * @return Status::Ok() on success, error otherwise.
   */
  Status getAlarmConfig(AlarmConfig& out);

  /**
   * @brief Check if alarm has triggered
   * 
   * @param[out] triggered true if alarm triggered since last clear
   * @return Status::Ok() on success, error otherwise.
   * @note Flag remains set until cleared with clearAlarmFlag()
   */
  Status getAlarmFlag(bool& triggered);

  /**
   * @brief Clear alarm triggered flag
   * 
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note Active-only Status W0C operation.
   * @warning Any Status-register write clears THF and TLF in silicon.
   *          If no requested flag is set, the job succeeds without writing.
   *          Otherwise, a set THF or TLF omitted from the request causes
   *          INVALID_PARAM without a write. A temperature flag that asserts
   *          after the guard read can still be lost.
   */
  Status clearAlarmFlag();

  /**
   * @brief Enable or disable alarm interrupt output
   * 
   * @param enable true to enable INT pin output, false to disable
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note Active-only Control 2 mutation.
   */
  Status enableAlarmInterrupt(bool enable);

  /**
   * @brief Check if alarm interrupt is enabled
   * 
   * @param[out] enabled true if alarm interrupt enabled
   * @return Status::Ok() on success, error otherwise
   */
  Status getAlarmInterruptEnabled(bool& enabled);

  /** @} */

  /** @name Timer Operations
   * @{
   */

  /**
   * @brief Configure periodic countdown timer
   * 
   * @param ticks Timer preset (0-4095). The vendor defines 0 as a non-running
   *              value; it is accepted only when enable is false so a valid
   *              inactive hardware state can be restored exactly.
   * @param freq Timer clock frequency
   * @param enable Start timer immediately if true
   * @return IN_PROGRESS when admitted; INVALID_PARAM for invalid input.
   *         pollJob() returns the terminal transport result.
   * @note Timer period = ticks / freq. Example: 60 ticks at Hz1 = 60 seconds
   *       Timer configuration is active-only. It requires TIE=0; use this
   *       caller sequence: disable interrupt -> consume/clear flag if
   *       appropriate -> configure -> enable. Success is verified within six
   *       callbacks; bounded safe-disable reconciliation uses at most nine.
   *       Inspect getSetTimerJobResult() for exact terminal-state evidence.
   */
  Status setTimer(uint16_t ticks, TimerFrequency freq, bool enable);

  /**
   * @brief Read the configured timer preset, frequency, and enable state
   * 
   * @param[out] ticks Configured timer preset; hardware does not expose the
   *                   remaining countdown value
   * @param[out] freq Timer frequency setting
   * @param[out] enabled Timer enable status
   * @return Status::Ok() on success, error otherwise
   */
  Status getTimer(uint16_t& ticks, TimerFrequency& freq, bool& enabled);

  /** @brief Cooperatively set the active-only timer-interrupt enable bit. */
  Status setTimerInterruptEnabled(bool enabled);
  /** @brief Read the timer-interrupt enable bit in one transfer. */
  Status getTimerInterruptEnabled(bool& enabled);
  /** @brief Read the timer flag without clearing it. */
  Status getTimerFlag(bool& triggered);
  /**
   * @brief Cooperatively clear TF; active-only.
   * @warning Any Status-register write clears THF and TLF in silicon.
   *          If no requested flag is set, the job succeeds without writing.
   *          Otherwise, a set THF or TLF omitted from the request causes
   *          INVALID_PARAM without a write. A temperature flag that asserts
   *          after the guard read can still be lost.
   */
  Status clearTimerFlag();

  /**
   * @brief Cooperatively configure periodic update-event generation.
   * @param frequency One-second or one-minute cadence.
   * @param updateEventEnabled UIE state. False suppresses both new UF flags
   *        and the INT event; the device has no UF-polling-only mode.
   * @note The requested controls are read back exactly before persistence is
   *       admitted. Success uses at most five callbacks; bounded safe-disable
   *       reconciliation uses at most eight. Inspect
   *       getSetPeriodicUpdateJobResult() for terminal-state evidence.
   */
  Status setPeriodicUpdate(
      PeriodicUpdateFrequency frequency, bool updateEventEnabled);
  /** @brief Read periodic update cadence and update-event enable state. */
  Status getPeriodicUpdate(
      PeriodicUpdateFrequency& frequency, bool& updateEventEnabled);
  /**
   * @brief Read UF without clearing it.
   * @note A newly generated UF cannot be observed while UIE=0 because UIE
   *       disables update-event generation as well as the INT event.
   */
  Status getPeriodicUpdateFlag(bool& triggered);
  /**
   * @brief Cooperatively clear UF; active-only.
   * @warning Any Status-register write clears THF and TLF in silicon.
   *          If no requested flag is set, the job succeeds without writing.
   *          Otherwise, a set THF or TLF omitted from the request causes
   *          INVALID_PARAM without a write. A temperature flag that asserts
   *          after the guard read can still be lost.
   */
  Status clearPeriodicUpdateFlag();

  /** @} */

  /** @name Power Management / Backup Operations
   * @{
   */

  /**
   * @brief Start a verified cooperative backup-switchover configuration.
   * @param mode Off (`00`), Direct (`01`), or Level (`10`). Hardware `11`
   *        is also observed as disabled.
   * @param nowMs Current monotonic time.
   * @param operationTimeoutMs Exclusive whole-operation deadline. Admission
   *        requires `4 * i2cTimeoutMs + activationMs + 1`, through 1000 ms.
   *        The requested mode sets activationMs (Off 0, Direct 2, Level 10).
   * @return IN_PROGRESS when admitted or a zero-I/O admission error.
   * @note Requires BSIE=0, preserves all implemented non-BSM PMU bits, issues
   *       at most one PMU write, verifies active readback, then waits 2 ms for
   *       disabled-to-Direct or 10 ms for disabled-to-Level. Persistence is
   *       queued only after verified requested state and activation settle.
   *       Use this caller sequence: disable interrupt -> consume/clear flag if
   *       appropriate -> configure -> enable.
   *       The complete job uses at most four callbacks. After a write attempt
   *       it reconciles by readback only; it never issues a cleanup PMU write
   *       or replays the requested mutation. Inspect
   *       getSetBackupSwitchModeJobResult() for exact evidence.
   * @warning Register proof does not prove retention, electrical topology, or
   *          voltage safety. Follow the vendor backup-source restrictions.
   * @warning The trickle charger is gated by BSM *and* TCM together: it is
   *          active only when TCM != 00 AND BSM selects Direct or Level
   *          (App. Manual Rev. 1.3 section 4.3). Because this job preserves
   *          the existing TCM, the safe legacy method rejects a nonzero TCM
   *          when changing to an enabled BSM. An already-selected mode succeeds
   *          without an active PMU write; it cannot newly enable charging.
   *          Use startSetBackupSwitchModeJobWithChargePolicy() only with a
   *          compatible rechargeable source.
   */
  Status startSetBackupSwitchModeJob(
      BackupSwitchMode mode,
      uint32_t nowMs,
      uint32_t operationTimeoutMs = BACKUP_SWITCH_OPERATION_TIMEOUT_MS);

  /**
   * @brief Start backup-switchover configuration with explicit charge policy.
   * @param mode Requested backup-switch mode.
   * @param nowMs Current monotonic time.
   * @param operationTimeoutMs Exclusive whole-operation deadline.
   * @param chargePolicy ALLOW_BACKUP_CHARGING explicitly confirms that the
   *        installed backup source may be charged; REQUIRE_CHARGER_OFF keeps
   *        the safe legacy behavior.
   * @return Same contract and result surface as startSetBackupSwitchModeJob().
   * @note This distinct name preserves the exact legacy member-function type.
   */
  Status startSetBackupSwitchModeJobWithChargePolicy(
      BackupSwitchMode mode,
      uint32_t nowMs,
      uint32_t operationTimeoutMs,
      BackupChargePolicy chargePolicy);

  /**
   * @brief Read backup switchover mode from the active PMU mirror.
   *
   * @param[out] mode Decoded backup mode. Both disabled PMU encodings map to Off.
   * @return Status::Ok() on success, error otherwise
   * @note Active-only. The RAM mirror can differ from persistent EEPROM until
   *       the next refresh; use a persistent read job or the primary-cell
   *       report for durable C0 evidence.
   */
  Status getBackupSwitchMode(BackupSwitchMode& mode);

  /**
   * @brief Cooperatively set PMU trickle-charge voltage mode.
   * @param mode Requested voltage mode; CHARGER_DISABLED clears TCM.
   * @note The electrical meaning depends on BSM and supply topology. When
   *       Config::enableEepromWrites is true, this queues a wear-limited C0
   *       update that must be advanced through tick()/pollEeprom().
   */
  Status setTrickleChargeMode(
      TrickleChargeMode mode);
  /**
   * @brief Set TCM with an explicit backup-charge policy.
   * @param mode Requested voltage mode.
   * @param chargePolicy ALLOW_BACKUP_CHARGING explicitly confirms a compatible
   *        rechargeable source; REQUIRE_CHARGER_OFF retains the safe default.
   * @return Same cooperative contract as setTrickleChargeMode().
   * @note This distinct name preserves the exact legacy member-function type.
   */
  Status setTrickleChargeModeWithChargePolicy(
      TrickleChargeMode mode, BackupChargePolicy chargePolicy);
  /** @brief Read active PMU trickle-charge voltage mode. */
  Status getTrickleChargeMode(TrickleChargeMode& mode);
  /**
   * @brief Cooperatively set PMU trickle-charge resistance.
   * @note TCR is stored independently even while charging is disabled. When
   *       Config::enableEepromWrites is true, this queues a wear-limited C0
   *       update that must be advanced through tick()/pollEeprom().
   */
  Status setTrickleChargeResistance(TrickleChargeResistance resistance);
  /** @brief Read active PMU trickle-charge resistance. */
  Status getTrickleChargeResistance(TrickleChargeResistance& resistance);
  /**
   * @brief Cooperatively set active-only backup-switch interrupt enable.
   * @note Clear BSF first with clearBackupSwitchFlag(). Enabling BSIE while
   *       BSF is already set asserts INT immediately (App. Manual Rev. 1.3
   *       section 4.14.1).
   */
  Status setBackupSwitchInterruptEnabled(bool enabled);
  /** @brief Read backup-switch interrupt enable. */
  Status getBackupSwitchInterruptEnabled(bool& enabled);

  /// Sole synchronous multi-callback API. Requires nowMs/waitMs and may be
  /// invoked at most once per successful begin/end lifecycle. It is independent
  /// of enableEepromWrites, returns a terminal status (never IN_PROGRESS), and
  /// can dispatch at most one EEPROM WRITE_ONE command.
  /// @note Rejected preconditions perform zero callbacks, leave report unchanged,
  ///       and do not consume the lifecycle attempt. operationStatus preserves
  ///       the forward-path result while cleanupStatus reports safety cleanup.
  ///       persistentTargetVerified and activeTargetVerified are set at their
  ///       direct-readback proof points and remain set if a later cleanup or
  ///       settle step fails. A safe BSM00/TCM00 hold is not active-target proof.
  /// @note A cached unproven persistent-access state rejects this operation
  ///       with zero I/O until startPersistentAccessStateRecoveryJob() proves
  ///       recovery. Failure to prove this operation's own C0/Control 1 cleanup
  ///       sets that cached state; an activation-settle failure after proof does
  ///       not.
  /// @note A safety hold alone allows another ensure in a later lifecycle.
  ///       The same object remembers the hold across end()/begin(). It refuses
  ///       EEPROM reads, user EEPROM writes and setters that request persistence.
  ///       It returns EEPROM_CLEANUP_FAILED before I/O. Active-only setters still work.
  ///       Proof of the stored target and cleanup releases the hold even if
  ///       activation then times out. Explicit access-state recovery can also
  ///       release it.
  /// @warning A new driver object cannot recognize a previous hold. Ordinary
  ///          EEPROM cleanup clears pre-existing EERD. Run ensure before any
  ///          other persistent access, including after a host restart.
  /// @warning The application transport owner must place both i2cWrite and
  ///          i2cWriteRead in scoped single-physical-attempt mode for the whole
  ///          call. No ensure read or write may recover or retry internally.
  /// @note Each ensure callback uses Config::primaryCellI2cTimeoutMs rather
  ///       than the ordinary Config::i2cTimeoutMs bound.
  /// @warning The caller must prove stable VDD >=1.6 V for EEPROM writing,
  ///          VDD >=2.0 V when using 400 kHz, and VDD safely above the maximum
  ///          2.2 V LSM threshold through activation and the measured 10 ms
  ///          settle, plus the board's backup/backfeed conditions. A failed
  ///          safety hold is volatile and does not survive POR; the module is
  ///          not deployment-ready until an explicit ensure in a later complete
  ///          lifecycle succeeds.
  Status ensurePrimaryCellConfiguration(
      PrimaryCellConfigurationReport& report);

  /** @} */

  /** @name Clock Output Operations
   * @{
   */

  /**
   * @brief Enable or disable direct clock output through PMU.NCLKE
   * 
   * @param enabled true to directly enable CLKOUT, false to disable direct
   *                output. Interrupt-selected CLKOUT can still activate while
   *                direct output is disabled.
   * @return IN_PROGRESS when the active update is admitted. pollJob() returns
   *         its terminal result and may then queue generic persistence.
   * @note With Config::enableEepromWrites, a successful C0 write callback
   *       queues the requested C0 without active readback. C2/C3 are unchanged.
   * @warning When EEPROM persistence is enabled, this schedules a wear-limited,
   *          deadline-driven EEPROM commit. Call tick() or pollEeprom() until
   *          getEepromStatus() reports a terminal status.
   */
  Status setClkoutEnabled(bool enabled);

  /**
   * @brief Check whether direct CLKOUT is enabled through PMU.NCLKE
   * 
   * @param[out] enabled true if direct CLKOUT is enabled. This does not report
   *                     interrupt-selected output activity.
   * @return Status::Ok() on success, error otherwise
   */
  Status getClkoutEnabled(bool& enabled);

  /**
   * @brief Set clock output frequency
   * 
   * @param freq Desired output frequency
   * @return IN_PROGRESS when the active update is admitted. pollJob() returns
   *         its terminal result and may then queue generic persistence.
   * @note When Config::enableEepromWrites is true, exact requested C0, C2,
   *       and C3 targets are queued after active readback proof. Persistent
   *       compare/readback avoids writing an already-equal EEPROM byte.
   * @note This legacy helper selects crystal-derived mode (OS=0). Use
   *       setClkoutConfig() for high-frequency OS/HFD configuration.
   * @note Returns BUSY without mutation while interrupt-controlled CLKOUT is
   *       enabled or active; disable CLKIE and clear CLKF explicitly first.
   * @warning When EEPROM persistence is enabled, this schedules a wear-limited,
   *          deadline-driven EEPROM commit. Call tick() or pollEeprom() until
   *          getEepromStatus() reports a terminal status.
   */
  Status setClkoutFrequency(ClkoutFrequency freq);

  /**
   * @brief Read the crystal-derived clock output frequency selection
   * 
   * @param[out] freq Crystal-derived output frequency setting
   * @return Status::Ok() on success, INVALID_PARAM when high-frequency mode is
   *         active, or a transport/precondition error otherwise.
   * @note Use getClkoutConfig() to inspect high-frequency OS/HFD configuration.
   */
  Status getClkoutFrequency(ClkoutFrequency& freq);

  /**
   * @brief Cooperatively configure the complete active CLKOUT state.
   * @note Queues exact C0, C2, and C3 targets for wear-limited generic
   *       persistence when Config::enableEepromWrites is true; finish with
   *       tick()/pollEeprom(). C1 is only preserved during the active burst.
   * @note Both crystal FD and high-frequency HFD fields are stored regardless
   *       of which OS mode is active, so later mode changes retain both values.
   * @note The cooperative sequence first proves interrupt-controlled CLKOUT is
   *       disabled/inactive, stops direct output, changes C2/C3, then restores
   *       the requested direct NCLKE state. Otherwise it returns BUSY before mutation.
   *       The safe gate is the exact preserved PMU byte with NCLKE=1. Success
   *       uses at most five callbacks; bounded safe-disable reconciliation
   *       uses at most eight. Persistence is admitted only after exact active
   *       readback proof. Inspect getSetClkoutConfigJobResult().
   * @warning The register encodes dividers through 8192 (67.108864 MHz), but
   *          the vendor guarantees CLKOUT electrical characteristics only
   *          through 52 MHz. Board/application design must enforce that limit.
   */
  Status setClkoutConfig(const ClkoutConfig& config);
  /**
   * @brief Read complete active CLKOUT state in one burst.
   * @note This reads RAM mirrors C0..C3, not durable EEPROM proof.
   */
  Status getClkoutConfig(ClkoutConfig& config);
  /** @brief Cooperatively set active-only clock-output interrupt enable. */
  Status setClockInterruptEnabled(bool enabled);
  /** @brief Read clock-output interrupt enable. */
  Status getClockInterruptEnabled(bool& enabled);
  /** @brief Cooperatively configure active-only CLKOUT delay and interrupt sources. */
  Status setClockInterruptMaskConfig(const ClockInterruptMaskConfig& config);
  /** @brief Read CLKOUT delay and interrupt source selection. */
  Status getClockInterruptMaskConfig(ClockInterruptMaskConfig& config);
  /** @brief Read the latched clock-output interrupt flag (CLKF). */
  Status getClockOutputFlag(bool& triggered);
  /**
   * @brief Cooperatively clear active-only CLKF while preserving EEF and BSF.
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note Returns BUSY without writing if EEPROM is currently busy.
   */
  Status clearClockOutputFlag();

  /** @} */

  /** @name Calibration Operations
   * @{
   */

  /**
   * @brief Set frequency offset in parts-per-million
   * 
   * @param ppm Signed measured frequency error in ppm, quantized to the nearest
   *            0.238418579 ppm step (range -7.6293945 to +7.3909760 ppm).
   * @return IN_PROGRESS when the active update is admitted. pollJob() returns
   *         its terminal result and may then queue generic persistence.
   * @note Follow the vendor calibration convention: pass the signed measured
   *       frequency error (for example, a measured +1.2 ppm error is encoded as
   *       approximately +5 steps). Persistent if Config::enableEepromWrites is true.
   * @warning When EEPROM persistence is enabled, this schedules a wear-limited,
   *          deadline-driven EEPROM commit. Call tick() or pollEeprom() until
   *          getEepromStatus() reports a terminal status.
   */
  Status setOffsetPpm(float ppm);

  /**
   * @brief Read frequency offset in parts-per-million
   * 
   * @param[out] ppm Current offset in ppm
   * @return Status::Ok() on success, error otherwise.
   */
  Status getOffsetPpm(float& ppm);

  /**
   * @brief Cooperatively set the Power-On-Reset interrupt enable (PORIE).
   * @note When Config::enableEepromWrites is true, this queues a wear-limited
   *       EEPROM item that the caller must advance through tick()/pollEeprom().
   * @warning An active-only change cannot control the next power-on reset. PORIE
   *          must be durably provisioned beforehand when that behavior is required.
   */
  Status setPowerOnResetInterruptEnabled(bool enabled);
  /** @brief Read the active Power-On-Reset interrupt enable (PORIE). */
  Status getPowerOnResetInterruptEnabled(bool& enabled);
  /**
   * @brief Cooperatively set the Voltage-Low interrupt enable (VLIE).
   * @note When Config::enableEepromWrites is true, this queues a wear-limited
   *       EEPROM item that the caller must advance through tick()/pollEeprom().
   * @warning Persist this setting beforehand when it must survive a refresh or
   *          reset; an active-only change is volatile.
   */
  Status setVoltageLowInterruptEnabled(bool enabled);
  /** @brief Read the active Voltage-Low interrupt enable (VLIE). */
  Status getVoltageLowInterruptEnabled(bool& enabled);

  /** @} */

  /** @name Temperature Sensor
   * @{
   */

  /**
   * @brief Read die temperature
   * 
   * @param[out] celsius Temperature in degrees Celsius
   * @return Status::Ok() on success, error otherwise.
   * @note Typical accuracy: +/-3 C. Not intended as precision thermometer.
   *       This one-transfer convenience read is not coherent across a 1 Hz
   *       temperature update because the device has no shadow latch. Use
   *       startReadCoherentTemperatureJob() when coherence matters.
   */
  Status readTemperatureC(float& celsius);

  /**
   * @brief Cooperatively set temperature thresholds/events/interrupts.
   * @note TLT and THT are independent signed-byte comparators; either ordering
   *       is vendor-valid and is preserved exactly.
   * @note Active-only. The job disables temperature detection/interrupts before
   *       changing overwrite/threshold fields, then enables interrupts before
   *       detection. It does not implicitly clear flags or reset timestamps.
   *       Its safe gate proves THE/TLE/THIE/TLIE all zero. Success uses at most
   *       seven callbacks; bounded safe-disable reconciliation uses at most
   *       ten. Inspect getSetTemperatureEventConfigJobResult().
   */
  Status setTemperatureEventConfig(const TemperatureEventConfig& config);
  /** @brief Read temperature thresholds/events/interrupts in one burst. */
  Status getTemperatureEventConfig(TemperatureEventConfig& config);
  /**
   * @brief Cooperatively set the signed 16-bit raw TREF correction value.
   * @note One raw step is 1/128 degree C (0.0078125 C). This shifts only the
   *       readable thermometer value in registers 0x0E/0x0F; per the vendor
   *       Application Manual it has no effect on the RTC's own temperature
   *       compensation, and is not a replacement for factory calibration.
   * @note Queues wear-limited generic persistence when
   *       Config::enableEepromWrites is true; finish with tick()/pollEeprom().
   */
  Status setTemperatureReference(int16_t referenceRaw);
  /** @brief Read the signed 16-bit raw TREF correction value in one burst. */
  Status getTemperatureReference(int16_t& referenceRaw);
  /** @brief Read the low/high temperature event flags without clearing them. */
  Status getTemperatureFlags(bool& lowTriggered, bool& highTriggered);
  /** @brief Cooperatively clear both active-only THF and TLF together. */
  Status clearTemperatureFlags();
  /**
   * @brief Start a two-sample coherent temperature-read job.
   * @note The timeout maximum is 1000 ms. The minimum is 2 ms with a clock
   *       hook; without one it is derived from the two callback bounds.
   */
  Status startReadCoherentTemperatureJob(
      uint32_t nowMs,
      uint32_t operationTimeoutMs = READ_TIME_OPERATION_TIMEOUT_MS);
  /** @brief Copy the completed coherent temperature result. */
  Status getReadCoherentTemperatureJobResult(
      CoherentTemperatureResult& result) const;

  /** @} */

  /** @name External Event Input
   * @{
   */

  /**
   * @brief Set external event input edge sensitivity
   * 
   * @param rising true for rising edge, false for falling edge
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note EIE=1 ends the job with BUSY even if the edge matches. With EIE=0
   *       and ESYN armed, a change returns BUSY and a match returns OK,
   *       both without writing. Configure before arming via
   *       setEventSynchronizationEnabled(). Active only.
   */
  Status setEviEdge(bool rising);

  /**
   * @brief Set external event input debounce filter
   * 
   * @param debounce Debounce filter setting
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note EIE=1 ends the job with BUSY even if the filter matches. With EIE=0
   *       and ESYN armed, a change returns BUSY and a match returns OK,
   *       both without writing. Configure before arming via
   *       setEventSynchronizationEnabled(). Active only.
   */
  Status setEviDebounce(EviDebounce debounce);

  /**
   * @brief Enable overwriting of event timestamps
   * 
   * @param enable true to allow overwrite, false to preserve first event
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note Requires EIE=0. Use this caller sequence: disable interrupt ->
   *       consume/clear flag if appropriate -> configure -> enable.
   *       EIE=0 suppresses signaling but does not stop timestamp capture, so
   *       an external edge can still occur during configuration. This is
   *       vendor-recommended hardening, not physically reproduced-fault proof.
   *       Active-only; no EEPROM is involved.
   */
  Status setEviOverwrite(bool enable);

  /**
   * @brief Read complete EVI configuration
   * 
   * @param[out] out Structure to receive EVI configuration
   * @return Status::Ok() on success, error otherwise.
   */
  Status getEviConfig(EviConfig& out);

  /** @brief Cooperatively set the active-only external-event interrupt enable. */
  Status setEventInterruptEnabled(bool enabled);
  /** @brief Read the external-event interrupt enable. */
  Status getEventInterruptEnabled(bool& enabled);
  /** @brief Read EVF without clearing it. */
  Status getEventFlag(bool& triggered);
  /**
   * @brief Cooperatively clear EVF.
   * @warning Any Status-register write clears THF and TLF in silicon.
   *          If no requested flag is set, the job succeeds without writing.
   *          Otherwise, a set THF or TLF omitted from the request causes
   *          INVALID_PARAM without a write. A temperature flag that asserts
   *          after the guard read can still be lost.
   */
  Status clearEventFlag(); ///< Active-only Status W0C operation.
  /**
   * @brief Explicitly arm or cancel one-shot event synchronization (ESYN).
   * @return IN_PROGRESS when admitted. pollJob() ends with BUSY if EIE=1.
   * @note Under VDD a qualifying event consumes the arm even with EIE=0.
   *       Disable EIE, allow consumption or explicitly cancel an existing
   *       arm if appropriate, then submit fresh configuration requests.
   *       Arm last before restoring EIE. A quiet input leaves ESYN armed.
   */
  Status setEventSynchronizationEnabled(bool enabled); ///< Active-only ESYN arm/disarm.
  /** @brief Read event-input synchronization enable (ESYN). */
  Status getEventSynchronizationEnabled(bool& enabled);
  /**
   * @brief Cooperatively enable CLKOUT switch-off delay after I2C STOP.
   * @return IN_PROGRESS when admitted. With ESYN armed, pollJob() returns
   *         BUSY for a change or OK for a match, both without writing.
   * @note Either EIE value is allowed. Set CLKDE before arming ESYN.
   */
  Status setClkoutStopDelayEnabled(bool enabled); ///< Active-only EVI CLKDE update.
  /** @brief Read CLKOUT switch-off delay enable (CLKDE). */
  Status getClkoutStopDelayEnabled(bool& enabled);

  /**
   * @brief Cooperatively set the RTC STOP bit.
   * @note STOP=1 resets the hundredths counter and 4096 Hz through 1 Hz
   *       prescalers, stops the calendar, timer, periodic update, EVI
   *       filtering, and temperature measurement until restarted. It stops
   *       only the XTAL-derived 1024 Hz / 64 Hz / 1 Hz CLKOUT selections;
   *       32.768 kHz and all HF-mode outputs are unaffected.
   */
  Status setStopEnabled(bool enabled); ///< Active-only STOP update.
  /** @brief Read the RTC STOP bit. */
  Status getStopEnabled(bool& enabled);
  /** @brief Cooperatively set Control 1 GP0 and Control 2 GP1. */
  Status setGeneralPurposeBits(bool gp0, bool gp1); ///< Active-only GP0/GP1 update.
  /** @brief Read Control 1 GP0 and Control 2 GP1 in one burst. */
  Status getGeneralPurposeBits(bool& gp0, bool& gp1);

  /**
   * @brief Read and decode a hardware timestamp block.
   *
   * @param source Timestamp source to read
   * @param[out] out Decoded timestamp data
   * @return Status::Ok() on success, error otherwise
   * @note A reset all-zero block returns OK with out.timeValid=false. Non-empty
   *       blocks are decoded strictly, including reserved-bit validation.
   */
  Status readTimestamp(TimestampSource source, Timestamp& out);

  /**
   * @brief Reset one hardware timestamp block.
   *
   * @param source Timestamp source to reset
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @warning Clears the selected captured timestamp/count. Call only after the
   *          application has consumed the event data. Resetting TLow also
   *          clears TLF; resetting THigh also clears THF. Resetting EVI does
   *          not clear EVF. Because EVR may remain set and another written 1
   *          may not reset again, the cooperative EVI path emits a preserved
   *          0-to-1 pulse when necessary.
   * @note For the EVI source, EIE must be zero. Use this caller sequence:
   *       disable interrupt -> consume/clear flag if appropriate -> configure
   *       -> enable. EIE=0 suppresses signaling but does not stop capture; an
   *       external edge can still occur. This is vendor-recommended hardening,
   *       not physically reproduced-fault proof.
   */
  Status resetTimestamp(TimestampSource source); ///< Active-only timestamp reset.

  /** @} */

  /** @name Status Operations
   * @{
   */

  /**
   * @brief Read RTC status register
   * 
   * @param[out] status Status register value
   * @return Status::Ok() on success, error otherwise
   */
  Status readStatus(uint8_t& status);

  /**
   * @brief Clear status register flags
   * 
   * @param mask Bit mask of flags to clear (1=clear, 0=leave unchanged)
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note This is an active-only Status W0C operation.
   * @warning Any Status-register write clears THF and TLF in silicon.
   *          If no requested flag is set, the job succeeds without writing.
   *          Otherwise, a set THF or TLF omitted from the request causes
   *          INVALID_PARAM without a write. A temperature flag that asserts
   *          after the guard read can still be lost. Call only after the
   *          application handled the corresponding fault/event state.
   */
  Status clearStatus(uint8_t mask);

  /**
   * @brief Read decoded status register flags
   * 
   * @param[out] out Decoded status flags
   * @return Status::Ok() on success, error otherwise
   */
  Status readStatusFlags(StatusFlags& out);

  /**
   * @brief Read validity-related flags (PORF, VLF, BSF)
   * 
   * @param[out] out Validity flags
   * @return Status::Ok() on success, error otherwise
   * @note timeInvalid is true when PORF or VLF indicates invalid time.
   */
  Status readValidity(ValidityFlags& out);

  /**
   * @brief Clear power-on reset flag (PORF)
   * 
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note PORF indicates a power-up event occurred. Once confirmed the time is correct,
   *       clear this active-only flag to indicate time validity.
   * @warning Any Status-register write clears THF and TLF in silicon.
   *          If no requested flag is set, the job succeeds without writing.
   *          Otherwise, a set THF or TLF omitted from the request causes
   *          INVALID_PARAM without a write. A temperature flag that asserts
   *          after the guard read can still be lost.
   */
  Status clearPowerOnResetFlag();

  /**
   * @brief Clear voltage low flag (VLF)
   * 
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note VLF is set when a low-voltage event occurs. Once verified, clear this
   *       active-only flag.
   * @warning Any Status-register write clears THF and TLF in silicon.
   *          If no requested flag is set, the job succeeds without writing.
   *          Otherwise, a set THF or TLF omitted from the request causes
   *          INVALID_PARAM without a write. A temperature flag that asserts
   *          after the guard read can still be lost.
   */
  Status clearVoltageLowFlag();

  /**
   * @brief Clear backup switchover flag (BSF)
   * 
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note Must be cleared while VDD is present (per datasheet). Returns BUSY
   *       without writing only while EEbusy is set. The fixed W0C payload
   *       preserves EEF, CLKF, and the temperature fraction.
   *       This is an active-only TEMP_LSB W0C operation.
   */
  Status clearBackupSwitchFlag();

  /**
   * @brief Read the chip's EEbusy and sticky EEF hardware flags.
   * @note This is distinct from isEepromBusy(), which reports library-owned
   *       cooperative work rather than the chip's EEbusy bit.
   */
  Status getEepromHardwareFlags(EepromHardwareFlags& out);

  /**
   * @brief Cooperatively clear the chip's sticky EEPROM failure flag (EEF).
   * @return IN_PROGRESS when admitted; pollJob() returns the terminal result.
   * @note Returns BUSY without writing while hardware EEbusy is set and
   *       preserves CLKF, BSF, and the read-only temperature fraction.
   *       This is an active-only TEMP_LSB W0C operation.
   * @warning Clearing EEF acknowledges diagnostic evidence; it does not make a
   *          failed or unverified EEPROM write durable.
   */
  Status clearEepromErrorFlag();

  /** @} */

  /** @name User RAM Operations
   * @{
   */

  /**
   * @brief Read the 16-byte volatile user RAM area.
   *
   * @param offset Offset inside user RAM (0-15)
   * @param[out] buf Destination buffer
   * @param len Number of bytes to read
   * @return Status::Ok() on success, error otherwise
   */
  Status readUserRam(uint8_t offset, uint8_t* buf, size_t len);

  /**
   * @brief Write the 16-byte volatile user RAM area.
   *
   * @param offset Offset inside user RAM (0-15)
   * @param buf Source buffer
   * @param len Number of bytes to write
   * @return OK after one burst for lengths up to 15; IN_PROGRESS for the full
   *         16-byte cooperative job, whose terminal result is returned by
   *         pollJob(); or a validation/transport error.
   * @return BUSY while ordinary work or queued/active persistence is pending.
   * @note User RAM is volatile; this operation never uses EEPROM.
   */
  Status writeUserRam(uint8_t offset, const uint8_t* buf, size_t len);

  /** @} */

  /** @name Low-Level Diagnostic Register Operations
   * @{
   */

  /**
   * @brief Read single RTC register
   * 
   * @param reg Register address
   * @param[out] value Register value read
   * @return Status::Ok() on success, error otherwise
   * @note Validates that reg is in a reviewed direct read range. Unsupported password,
   *       EEPROM staging/command, indirect EEPROM, and reserved gaps are rejected.
   *       This is a diagnostic/control helper using tracked I2C bounded by
   *       Config::i2cTimeoutMs; prefer typed APIs for normal time, alarm,
   *       timer, status, and EEPROM flows.
   * @warning Direct register access can disrupt RTC operation if misused
   */
  Status readRegister(uint8_t reg, uint8_t& value);

  /**
   * @brief Write single RTC register
   * 
   * @param reg Register address
   * @param value Value to write
   * @return Status::Ok() on success, error otherwise
   * @return BUSY while ordinary work or queued/active persistence is pending.
   * @note Uses a reviewed per-register direct-write allowlist. Status,
   *       control, unsupported password, EEPROM staging/command, indirect EEPROM,
   *       read-only, and reserved registers are rejected before I2C.
   *       This is a diagnostic/control helper using one tracked I2C write
   *       bounded by Config::i2cTimeoutMs; it is not the managed EEPROM
   *       persistence path.
   * @warning Direct writes are limited to temperature thresholds and volatile
   *          user RAM; prefer typed APIs where available.
   */
  Status writeRegister(uint8_t reg, uint8_t value);

  /**
   * @brief Read a contiguous register block using tracked I2C.
   *
   * @param reg Start register address
   * @param[out] buf Destination buffer
   * @param len Number of bytes to read
   * @return Status::Ok() on success, error otherwise
   * @note Rejects zero length, oversized reads, wraparound, and blocks that
   *       cross undocumented address gaps. This is a diagnostic/control helper
   *       using tracked I2C bounded by Config::i2cTimeoutMs; prefer typed APIs
   *       for normal application flows.
   * @warning Direct block access can disrupt RTC operation if misused.
   */
  Status readRegisters(uint8_t reg, uint8_t* buf, size_t len);

  /**
   * @brief Write a contiguous register block using tracked I2C.
   *
   * @param reg Start register address
   * @param buf Source buffer
   * @param len Number of bytes to write
   * @return Status::Ok() on success, error otherwise
   * @note Rejects zero length, writes larger than the fixed stack buffer,
   *       wraparound, and blocks that cross undocumented address gaps. This is
   *       a diagnostic/control helper using tracked I2C bounded by
   *       Config::i2cTimeoutMs; it is not the managed EEPROM persistence path.
   * @return BUSY while ordinary work or queued/active persistence is pending.
   * @warning Every byte must pass the reviewed direct-write allowlist. Only
   *          temperature thresholds and volatile user RAM are writable.
   */
  Status writeRegisters(uint8_t reg, const uint8_t* buf, size_t len);

  /** @} */

  /** @name Static Utility Functions
   * @{
   */

  /**
   * @brief Validate date/time structure
   * 
   * @param time Date/time structure to validate
   * @return true if all values valid, false otherwise
   */
  static bool isValidDateTime(const DateTime& time);

  /**
   * @brief Compute day of week from date
   * 
   * @param year Full year (e.g., 2026)
   * @param month Month (1-12)
   * @param day Day of month (1-31)
   * @param[out] weekday Weekday (0-6, where 0=Sunday)
   * @return OK on success; INVALID_DATETIME without changing weekday on failure
   */
  static Status computeWeekday(
      uint16_t year, uint8_t month, uint8_t day, uint8_t& weekday);

  /**
   * @brief Parse compiler build date/time into DateTime
   * 
   * @param[out] out Structure to receive parsed date/time
   * @return OK on success; INVALID_DATETIME without changing out on failure
   * @warning Compiler macros contain build-environment time with no timezone
   *          indication. Apply product timezone policy explicitly.
   */
  static Status parseBuildTime(DateTime& out);

  /**
   * @brief Convert Unix timestamp to DateTime
   * 
   * @param timestamp Unix timestamp (seconds since epoch)
   * @param[out] out DateTime result
   * @return OK on success; INVALID_DATETIME without changing out on failure
   * @note Accepts exactly 946684800..4102444799 UTC: 2000-01-01 00:00:00
   *       through 2099-12-31 23:59:59.
   */
  static Status unixToDateTime(uint32_t timestamp, DateTime& out);

  /**
   * @brief Convert DateTime to Unix timestamp
   * 
   * @param time DateTime to convert
   * @param[out] timestamp Unix timestamp result
   * @return OK on success; INVALID_DATETIME without changing timestamp on failure
   * @note Accepts exactly 2000-01-01 00:00:00 through
   *       2099-12-31 23:59:59 in the library's UTC conversion domain.
   */
  static Status dateTimeToUnix(const DateTime& time, uint32_t& timestamp);

  /** @} */

 private:
  // Defined only by native tests to inject otherwise unreachable state faults.
  friend struct NativeTestAccess;

  enum class EepromState : uint8_t {
    IDLE,
    READ_CONTROL1,
    ENABLE_EERD,
    VERIFY_EERD,
    WAIT_READY,
    READ_ACTIVE_C0,
    WRITE_SAFE_C0,
    VERIFY_SAFE_C0,
    WRITE_ADDR,
    VERIFY_ADDR,
    WRITE_SENTINEL1,
    VERIFY_SENTINEL1,
    PRE_READ_BUSY1,
    READ_CMD1,
    WAIT_READ1,
    POLL_READ1,
    READ_DATA1,
    WRITE_SENTINEL2,
    VERIFY_SENTINEL2,
    PRE_READ_BUSY2,
    READ_CMD2,
    WAIT_READ2,
    POLL_READ2,
    READ_DATA2,
    CLEAR_EEF,
    VERIFY_EEF,
    WRITE_DATA,
    VERIFY_DATA,
    WAIT_READY_PRE_CMD,
    WRITE_CMD,
    WAIT_WRITE_SETTLE,
    WAIT_READY_POST_CMD,
    CLEANUP_WAIT_READY,
    RESTORE_SELECTED_ACTIVE,
    VERIFY_SELECTED_ACTIVE,
    RESTORE_ACTIVE,
    VERIFY_ACTIVE,
    RESTORE_CONTROL1,
    VERIFY_CONTROL1,
    SETTLE
  };

  enum class JobKind : uint8_t {
    NONE,
    SET_TIMER,
    SET_PERIODIC_UPDATE,
    SET_BACKUP_SWITCH_MODE,
    SET_CLKOUT_CONFIG,
    SET_TEMPERATURE_EVENT_CONFIG,
    REGISTER_UPDATE,
    TEMP_LSB_FLAG_CLEAR,
    WRITE_USER_RAM,
    READ_COHERENT_TEMPERATURE,
    READ_TIME_SNAPSHOT,
    SET_TIME_VERIFIED,
    PERSISTENT_READ,
    USER_EEPROM_WRITE,
    PERSISTENT_ACCESS_RECOVERY
  };

  // Indexed by JobKind. Nonzero entries bound the complete acyclic no-wait
  // job, including safe-state cleanup: callback time <= cap * i2cTimeoutMs.
  // Caller scheduling gaps are additional. Zero marks an idle kind or a job
  // with its own explicit operation deadline. Native fault matrices check
  // these bounds; adding a transfer requires reviewing the table and docs.
  static constexpr uint8_t NO_WAIT_JOB_CALLBACK_CAPS[] = {
      0,   // NONE
      9,   // SET_TIMER: 6 forward + 3 cleanup
      8,   // SET_PERIODIC_UPDATE: 5 forward + 3 cleanup
      0,   // SET_BACKUP_SWITCH_MODE: deadline plus vendor activation wait
      8,   // SET_CLKOUT_CONFIG: 5 forward + 3 cleanup
      10,  // SET_TEMPERATURE_EVENT_CONFIG: 7 forward + 3 cleanup
      4,   // REGISTER_UPDATE: optional guard plus reset edge
      2,   // TEMP_LSB_FLAG_CLEAR
      2,   // WRITE_USER_RAM: at most two chunks
      0,   // READ_COHERENT_TEMPERATURE: deadline
      0,   // READ_TIME_SNAPSHOT: deadline
      0,   // SET_TIME_VERIFIED: deadline
      0,   // PERSISTENT_READ: deadline and waits
      0,   // USER_EEPROM_WRITE: deadline and waits
      0,   // PERSISTENT_ACCESS_RECOVERY: deadline and waits
  };
  static_assert(sizeof(NO_WAIT_JOB_CALLBACK_CAPS) /
                    sizeof(NO_WAIT_JOB_CALLBACK_CAPS[0]) ==
                static_cast<size_t>(JobKind::PERSISTENT_ACCESS_RECOVERY) + 1U,
                "Every JobKind needs an explicit timing classification");

  enum class JobState : uint8_t {
    IDLE,
    TIMER_READ_CONTROL2_GUARD,
    TIMER_READ_CONTROL1,
    TIMER_WRITE_SAFE_CONTROL1,
    TIMER_WRITE_PRESET,
    TIMER_WRITE_FINAL_CONTROL1,
    TIMER_VERIFY,
    TIMER_CLEANUP_READ,
    TIMER_CLEANUP_WRITE,
    TIMER_CLEANUP_VERIFY,
    PERIODIC_READ_CONTROLS,
    PERIODIC_WRITE_SAFE_CONTROL2,
    PERIODIC_WRITE_USEL,
    PERIODIC_WRITE_FINAL_CONTROL2,
    PERIODIC_VERIFY,
    PERIODIC_CLEANUP_READ,
    PERIODIC_CLEANUP_WRITE,
    PERIODIC_CLEANUP_VERIFY,
    BACKUP_READ_CONTROL3,
    BACKUP_READ_PMU,
    BACKUP_WRITE_PMU,
    BACKUP_VERIFY_PMU,
    BACKUP_WAIT_ACTIVATION,
    REGISTER_UPDATE_READ,
    REGISTER_UPDATE_WRITE,
    REGISTER_UPDATE_READ_QUIESCENCE,
    TEMP_LSB_CLEAR_READ,
    TEMP_LSB_CLEAR_WRITE,
    EVI_RESET_READ,
    EVI_RESET_WRITE_CLEAR,
    EVI_RESET_WRITE_SET,
    REGISTER_BLOCK_UPDATE_READ,
    REGISTER_BLOCK_UPDATE_WRITE,
    CLKOUT_READ_ACTIVE,
    CLKOUT_READ_GUARDS,
    CLKOUT_WRITE_SAFE_CONFIG,
    CLKOUT_WRITE_FINAL_PMU,
    CLKOUT_VERIFY,
    CLKOUT_CLEANUP_READ,
    CLKOUT_CLEANUP_WRITE,
    CLKOUT_CLEANUP_VERIFY,
    TEMPERATURE_READ_CONFIG,
    TEMPERATURE_WRITE_SAFE_CONTROL3,
    TEMPERATURE_WRITE_TIMESTAMP_CONTROL,
    TEMPERATURE_WRITE_THRESHOLDS,
    TEMPERATURE_WRITE_INTERRUPTS,
    TEMPERATURE_WRITE_DETECTION,
    TEMPERATURE_VERIFY,
    TEMPERATURE_CLEANUP_READ,
    TEMPERATURE_CLEANUP_WRITE,
    TEMPERATURE_CLEANUP_VERIFY,
    WRITE_USER_RAM_CHUNK,
    READ_TEMPERATURE_FIRST,
    READ_TEMPERATURE_SECOND,
    READ_TIME_STATUS,
    READ_TIME_CALENDAR,
    SET_TIME_READ_STATUS_BEFORE,
    SET_TIME_WRITE_CALENDAR,
    SET_TIME_VERIFY_CALENDAR,
    SET_TIME_READ_STATUS_BEFORE_CLEAR,
    SET_TIME_WRITE_STATUS,
    SET_TIME_READ_STATUS_AFTER,
    SET_TIME_READ_FINAL_CALENDAR,
    PERSISTENT,
    RECOVERY_WAIT_READY,
    RECOVERY_READ_CONTROL1,
    RECOVERY_WRITE_PMU,
    RECOVERY_VERIFY_PMU,
    RECOVERY_WRITE_CONTROL1,
    RECOVERY_VERIFY_CONTROL1,
    RECOVERY_WAIT_ACTIVATION
  };

  struct EepromWrite {
    uint8_t reg = 0;
    uint8_t value = 0;
  };

  struct QuiescenceGuard {
    uint8_t reg = 0;
    uint8_t forbiddenMask = 0;
  };

  static constexpr size_t kEepromQueueSize = 8;  // Fixed-size queue (no heap allocation)
  static constexpr size_t kJobUserRamBufferSize = 16;

  struct PersistentOp {
    EepromState state = EepromState::IDLE;
    Status operationStatus = Status::Ok();
    Status cleanupStatus = Status::Ok();
    uint32_t deadlineMs = 0;
    uint32_t mutationCutoffMs = 0;
    uint32_t phaseDeadlineMs = 0;
    uint32_t notBeforeMs = 0;
    bool deadlineActive = false;
    bool mutationCutoffActive = false;
    uint8_t address = 0;
    uint8_t length = 0;
    uint8_t index = 0;
    uint8_t sentinel = 0;
    uint8_t firstRead = 0;
    uint8_t control1 = 0;
    uint8_t activeC0 = 0;
    uint8_t safeC0 = 0;
    uint8_t desired = 0;
    uint16_t readyChecks = 0;
    bool control1Valid = false;
    bool activeC0Valid = false;
    bool safeC0Verified = false;
    bool writeMode = false;
    bool writeAttempted = false;
    bool cleanupRequired = false;
    bool accessProofPossible = true;
    bool queueOwned = false;
    uint8_t data[kJobUserRamBufferSize] = {0};
    PersistentReadResult readResult{};
    UserEepromWriteReport writeReport{};
  };

  struct EepromOp {
    PersistentOp persistent{};
    uint8_t reg = 0;
    uint8_t value = 0;

    // Circular buffer queue
    EepromWrite queue[kEepromQueueSize];
    uint8_t queueHead = 0;  // Next write position
    uint8_t queueTail = 0;  // Next read position
    uint8_t queueCount = 0; // Number of items in queue
  };

  struct JobOp {
    JobState state = JobState::IDLE;
    JobKind activeKind = JobKind::NONE;
    JobKind completedKind = JobKind::NONE;
    Status lastStatus = Status::Ok();
    ConfigurationJobReport configurationReport{};
    bool configurationCleanupWriteAttempted = false;
    uint32_t deadlineMs = 0;
    uint32_t mutationCutoffMs = 0;
    bool deadlineActive = false;
    bool mutationCutoffActive = false;
    uint8_t timerOriginalControl1 = 0;
    uint8_t timerSafeControl1 = 0;
    uint8_t timerTargetControl1 = 0;
    uint8_t timerTargetPreset[2] = {};
    uint8_t periodicOriginal[2] = {};
    uint8_t periodicTarget[2] = {};
    uint8_t periodicSafeControl2 = 0;
    uint8_t backupOriginalPmu = 0;
    uint8_t backupTargetPmu = 0;
    BackupChargePolicy backupChargePolicy =
        BackupChargePolicy::REQUIRE_CHARGER_OFF;
    uint32_t backupActivationNotBeforeMs = 0;
    bool backupActivationRequired = false;
    uint8_t recoveryControl1Target = 0;
    uint32_t recoveryReadyDeadlineMs = 0;
    uint32_t recoveryNotBeforeMs = 0;
    uint16_t recoveryReadyChecks = 0;
    bool recoveryPmuVerified = false;
    bool recoveryControl1Verified = false;
    uint8_t registerUpdateReg = 0;
    uint8_t registerUpdateImplementedMask = 0xFF;
    uint8_t registerUpdateClearMask = 0;
    uint8_t registerUpdateSetMask = 0;
    uint8_t registerUpdateValue = 0;
    bool enforceBackupChargePolicy = false;
    bool persistRegisterUpdate = false;
    QuiescenceGuard quiescenceGuard{};
    JobState quiescenceNextState = JobState::IDLE;
    uint8_t tempLsbClearMask = 0;
    uint8_t registerBlockReg = 0;
    uint8_t registerBlockLen = 0;
    uint8_t registerBlockValues[8] = {0};
    uint8_t registerBlockClear[8] = {0};
    uint8_t registerBlockSet[8] = {0};
    uint8_t registerBlockImplemented[8] = {0};
    uint8_t clkoutOriginal[4] = {};
    uint8_t clkoutTarget[4] = {};
    uint8_t clkoutSafePmu = 0;
    bool clkoutLegacyFrequency = false;
    uint8_t temperatureOriginal[6] = {};
    uint8_t temperatureTarget[6] = {};
    uint8_t temperatureSafeControl3 = 0;
    uint8_t userRamOffset = 0;
    uint8_t userRamLen = 0;
    uint8_t userRamWritten = 0;
    uint8_t userRamBuf[kJobUserRamBufferSize] = {0};
    uint8_t firstTemperature[2] = {0};
    CoherentTemperatureResult coherentTemperature{};
    TimeSnapshot timeSnapshot{};
    VerifiedTimeSetReport verifiedSet{};
    uint8_t calendarBuf[7] = {0};
    PersistentOp persistent{};
  };

  Config _config;
  bool _initialized = false;
  EepromOp _eeprom;
  JobOp _job;
  Status _eepromOperationStatus = Status::Ok();
  Status _eepromCleanupStatus = Status::Ok();
  uint32_t _eepromWriteCount = 0;
  uint32_t _eepromWriteFailures = 0;
  // Object-lifetime evidence: passive lifecycle changes cannot prove chip state.
  bool _persistentAccessStateUnproven = false;
  bool _primaryCellSafetyHold = false;
  bool _primaryCellEnsureAttempted = false;

  // Driver state and health tracking
  DriverState _driverState = DriverState::UNINIT;
  uint32_t _lastOkMs = 0;              ///< Last successful tracked callback
  Status _lastError = Status::Ok();    ///< Most recent tracked callback error
  uint32_t _lastErrorMs = 0;           ///< Last failed tracked callback
  uint8_t _consecutiveFailures = 0;    ///< Callback failures since success
  uint32_t _totalFailures = 0;         ///< Tracked failures since begin()
  uint32_t _totalSuccess = 0;          ///< Tracked successes since begin()
  
  struct RawTransferResult {
    Status status = Status::Ok();
    bool callbackInvoked = false;
  };

  struct TimedTransferResult {
    Status status = Status::Ok();
    Status callbackStatus = Status::Ok();
    uint32_t completedAtMs = 0;
    bool callbackInvoked = false;
  };

  static Status normalizeTransportResult(const Status& status);
  static bool intersectsUnsupportedPasswordRange(uint8_t reg, size_t len);

  // Raw I2C transport (no health tracking). Probe uses it directly; tracked
  // wrappers delegate through it before updating health.
  RawTransferResult _i2cWriteReadRaw(
      const uint8_t* txBuf, size_t txLen, uint8_t* rxBuf, size_t rxLen);
  RawTransferResult _i2cWriteRaw(const uint8_t* buf, size_t len);
  RawTransferResult _i2cWriteReadRaw(
      const uint8_t* txBuf, size_t txLen, uint8_t* rxBuf, size_t rxLen,
      uint32_t timeoutMs);
  RawTransferResult _i2cWriteRaw(
      const uint8_t* buf, size_t len, uint32_t timeoutMs);

  // Tracked I2C transport (with health tracking) - for normal operations
  Status _i2cWriteReadTracked(const uint8_t* txBuf, size_t txLen, uint8_t* rxBuf, size_t rxLen);
  Status _i2cWriteTracked(const uint8_t* buf, size_t len);
  Status _i2cWriteReadTrackedTimeout(const uint8_t* txBuf, size_t txLen,
                                     uint8_t* rxBuf, size_t rxLen,
                                     uint32_t timeoutMs);
  Status _i2cWriteTrackedTimeout(const uint8_t* buf, size_t len,
                                 uint32_t timeoutMs);
  Status _i2cWriteReadPresenceTracked(
      const uint8_t* tx, size_t txLen, uint8_t* rx, size_t rxLen);
  TimedTransferResult _i2cWriteReadTrackedBefore(
      const uint8_t* txBuf, size_t txLen, uint8_t* rxBuf, size_t rxLen,
      uint32_t& nowMs, uint32_t deadlineMs);
  TimedTransferResult _i2cWriteTrackedBefore(
      const uint8_t* buf, size_t len,
      uint32_t& nowMs, uint32_t deadlineMs);
  Status prepareTrackedTransferBefore(
      uint32_t& nowMs, uint32_t deadlineMs,
      uint32_t& callbackStartedAt, uint32_t& timeoutMs);
  TimedTransferResult finishTrackedTransferBefore(
      const RawTransferResult& raw, uint32_t callbackStartedAt,
      uint32_t timeoutMs, uint32_t& nowMs, uint32_t deadlineMs);

  static bool remainingBefore(uint32_t nowMs, uint32_t deadlineMs,
                              uint32_t& remainingMs);
  static uint32_t earlierDeadline(uint32_t nowMs, uint32_t first,
                                  uint32_t second);
  TimedTransferResult readRegsBefore(
      uint8_t reg, uint8_t* buf, size_t len,
      uint32_t& nowMs, uint32_t deadlineMs);
  TimedTransferResult writeRegsBefore(
      uint8_t reg, const uint8_t* buf, size_t len,
      uint32_t& nowMs, uint32_t deadlineMs);

  // Register-level I2C helpers (use tracked transport internally)
  Status validateReadRegsRequest(
      uint8_t reg, const uint8_t* buf, size_t len) const;
  Status validateWriteRegsRequest(
      uint8_t reg, const uint8_t* buf, size_t len) const;
  Status readRegs(uint8_t reg, uint8_t* buf, size_t len);
  Status writeRegs(uint8_t reg, const uint8_t* buf, size_t len);

  // EEPROM operations
  Status processEeprom(uint32_t now_ms, uint8_t maxInstructions, uint8_t& instructionsUsed);
  Status eepromTerminalStatus() const;
  bool eepromQueueContains(uint8_t reg, uint8_t value) const;
  bool eepromQueuePush(uint8_t reg, uint8_t value);
  bool eepromQueuePop(uint8_t& reg, uint8_t& value);
  Status processPersistentJob(PersistentOp& op, uint32_t& nowMs,
                              bool& callbackUsed);
  Status checkPersistentAccess() const;
  Status startPersistentReadJob(uint8_t address, uint8_t length,
                                uint32_t nowMs, uint32_t timeoutMs);
  Status getConfigurationJobResult(
      JobKind kind, const char* inProgressMessage,
      const char* unavailableMessage, ConfigurationJobReport& out) const;
  uint32_t twoTransferJobMinimumTimeoutMs() const;
  static void exposePersistentEvidence(PersistentOp& op);
  Status finishJob(const Status& status);
  bool workIdle() const;

  // Health tracking (called only by tracked transport wrappers)
  Status _updateHealth(const Status& st);
  uint32_t _nowMs() const;
  void _resetRuntimeState();

  Status updateRegisterSingle(uint8_t reg, uint8_t implementedMask,
                              uint8_t clearMask, uint8_t setMask,
                              const QuiescenceGuard& quiescenceGuard,
                              bool enforceBackupChargePolicy = false,
                              BackupChargePolicy chargePolicy =
                                  BackupChargePolicy::REQUIRE_CHARGER_OFF);
  Status updateRegisterBit(uint8_t reg, uint8_t implementedMask,
                           uint8_t bitMask, bool enabled,
                           const QuiescenceGuard& quiescenceGuard);
  Status readRegisterBit(uint8_t reg, uint8_t bitMask, bool& value);
  Status startTempLsbFlagClear(uint8_t targetMask);
  Status updateRegisterBlock(uint8_t reg, uint8_t length,
                             const uint8_t* implementedMasks,
                             const uint8_t* clearMasks,
                             const uint8_t* setMasks,
                             const QuiescenceGuard& quiescenceGuard);
  static constexpr int32_t registerMismatchDetail(
      uint8_t expected, uint8_t observed) {
    return (static_cast<int32_t>(expected) << 8) |
           static_cast<int32_t>(observed);
  }
  Status readPersistentC0ForEnsure(uint32_t operationStart,
                                   uint8_t& value,
                                   bool& callbackReturnedLate);
  Status cleanupPrimaryCellEnsure(uint32_t operationStart,
                                  uint8_t control1Before,
                                  bool control1WriteAttempted,
                                  bool accessStateVerified,
                                  bool activeValid,
                                  uint8_t safeActive,
                                  bool safeValid,
                                  bool safeActiveWriteAmbiguous,
                                  bool persistenceTrusted,
                                  uint8_t target,
                                  PrimaryCellConfigurationReport& report,
                                  bool& callbackReturnedLate);
  Status ensureRead(uint8_t reg, uint8_t* data, size_t len,
                    uint32_t operationStart, uint32_t phaseDeadlineMs,
                    bool requireCleanupReserve = false,
                    bool* callbackReturnedLate = nullptr);
  Status ensureWrite(uint8_t reg, const uint8_t* data, size_t len,
                     uint32_t operationStart, uint32_t phaseDeadlineMs,
                     bool requireCleanupReserve = false,
                     bool* callbackAttempted = nullptr,
                     bool* callbackReturnedLate = nullptr);
  Status ensureWait(uint32_t delayMs, uint32_t operationStart);
  Status ensureWaitReady(uint32_t operationStart, uint32_t phaseTimeoutMs,
                         uint16_t checkCap, uint8_t& tempLsb,
                         bool requireCleanupReserve = false,
                         bool* callbackReturnedLate = nullptr);
  static StatusFlags decodeStatusFlags(uint8_t raw);
  static bool decodeCalendar(const uint8_t* data, DateTime& out);
  static bool acceptedVerifiedTime(const DateTime& requested,
                                   const DateTime& observed);

  // Conversion helpers
  static bool isValidBcd(uint8_t v);
  static uint8_t bcdToBin(uint8_t v);
  static uint8_t binToBcd(uint8_t v);
  static bool isLeapYear(uint16_t year);
  static uint8_t daysInMonth(uint16_t year, uint8_t month);
  static uint32_t dateToDays(uint16_t year, uint8_t month, uint8_t day);
  static bool unixToDate(uint32_t ts, DateTime& out);
  static uint8_t weekdayFromValidDate(
      uint16_t year, uint8_t month, uint8_t day);
};

}  // namespace RV3032
