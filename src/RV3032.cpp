/**
 * @file RV3032.cpp
 * @brief Implementation of RV-3032-C7 RTC driver
 */

#include "RV3032/RV3032.h"
#include "RV3032/CommandTable.h"
#include <cmath>
#include <cstring>

namespace RV3032 {

// Implementation-only constants (not part of public API)
namespace {
constexpr uint32_t EEPROM_READ_SETTLE_MS = 1;
constexpr uint32_t EEPROM_WRITE_SETTLE_MS = 10;
// tSWA, backup switchover activation (App. Manual 4.2.2/4.2.3, Table 7.5).
// Disabled -> DSM needs 2 ms; disabled -> LSM needs 10 ms. Deliberately
// separate from EEPROM_WRITE_SETTLE_MS: the two happen to share a value but
// encode unrelated vendor requirements.
constexpr uint32_t BACKUP_ACTIVATION_DIRECT_MS = 2;
constexpr uint32_t BACKUP_ACTIVATION_LEVEL_MS = 10;
constexpr uint32_t EEPROM_BUSY_POLL_INTERVAL_MS = 1;
constexpr uint32_t EEPROM_READY_TIMEOUT_MS = 250;
constexpr uint32_t EEPROM_READ_TIMEOUT_MS = 25;
constexpr uint32_t EEPROM_WRITE_TIMEOUT_MS = 100;
constexpr uint32_t EEPROM_CLEANUP_READY_TIMEOUT_MS = 250;
constexpr uint32_t GENERIC_EEPROM_OPERATION_TIMEOUT_MS = 4000;
constexpr uint32_t PRIMARY_CELL_OPERATION_TIMEOUT_MS = 1000;
constexpr uint32_t PRIMARY_CELL_WRITE_START_CUTOFF_MS = 500;
constexpr uint32_t PRIMARY_CELL_MIN_CLEANUP_RESERVE_MS = 300;
constexpr uint32_t PRIMARY_CELL_I2C_TIMEOUT_MAX_MS = 5;
constexpr uint32_t TWO_TRANSFER_JOB_CALLBACK_CAP = 2;
constexpr uint32_t VERIFIED_SET_JOB_CALLBACK_CAP = 7;
constexpr uint32_t VERIFIED_SET_STATUS_WRITE_PREFIX_CAP = 4;
constexpr uint16_t EEPROM_READY_CHECK_CAP = 256;
constexpr uint16_t EEPROM_READ_CHECK_CAP = 32;
constexpr uint16_t PRIMARY_CELL_WRITE_CHECK_CAP = 101;
constexpr uint16_t EEPROM_CLEANUP_CHECK_CAP = 256;
constexpr uint8_t kMaxTimerFrequency = static_cast<uint8_t>(TimerFrequency::Hz1_60);
constexpr uint8_t kMaxClkoutFrequency = static_cast<uint8_t>(ClkoutFrequency::Hz1);
constexpr uint8_t kMaxEviDebounce = static_cast<uint8_t>(EviDebounce::Hz8);
constexpr uint32_t kEpoch2000 = 946684800UL;  // 2000-01-01 00:00:00 UTC
constexpr uint32_t kEndOf2099 = 4102444799UL; // 2099-12-31 23:59:59 UTC
constexpr float kOffsetPpmPerStep =
    1000000.0f / (32768.0f * 128.0f);
constexpr uint8_t kUserRamSize =
    static_cast<uint8_t>(cmd::REG_USER_RAM_END - cmd::REG_USER_RAM_START + 1U);
constexpr size_t REGISTER_WRITE_BUFFER_CAPACITY = 16;
constexpr size_t REGISTER_WRITE_PAYLOAD_CAPACITY =
    REGISTER_WRITE_BUFFER_CAPACITY - 1U;
constexpr uint8_t CLKOUT_PERSIST_INDEXES[] = {0, 2, 3};

// Reserve the longest BSM activation after restoring backup switching.
constexpr uint32_t persistentCleanupReserveMs(uint32_t i2cTimeoutMs) {
  return EEPROM_CLEANUP_READY_TIMEOUT_MS +
         6U * i2cTimeoutMs + BACKUP_ACTIVATION_LEVEL_MS;
}

// Once WRITE_ONE is dispatched it is never replayed. Reserve the complete
// post-command busy window, adaptive two-read proof, and final access cleanup.
constexpr uint32_t persistentPostWriteReserveMs(
    uint32_t i2cTimeoutMs, uint32_t eepromTimeoutMs) {
  return EEPROM_WRITE_SETTLE_MS + eepromTimeoutMs +
         12U * i2cTimeoutMs + 2U * EEPROM_READ_TIMEOUT_MS +
         persistentCleanupReserveMs(i2cTimeoutMs);
}

// Allow one byte to make forward progress before the cleanup/write cutoff:
// seven access callbacks, fourteen comparison callbacks, and (for a changed
// byte) six write callbacks. The comparison also needs two READ_ONE settles.
// A clock hook measures actual callback time, so fast callbacks may share a
// smaller forward window. Without one every callback is charged its timeout.
// Longer requests can still return partial progress when their budget expires.
constexpr uint32_t persistentForwardMinimumMs(uint32_t i2cTimeoutMs,
                                              bool writeMode, bool hasClock) {
  const uint32_t callbacks = hasClock ? 1U : (writeMode ? 27U : 21U);
  return callbacks * i2cTimeoutMs +
         2U * EEPROM_READ_SETTLE_MS + 1U;
}

// Keep the established four-second budget for ordinary configurations, but
// also admit one changed byte when every callback consumes its full timeout.
// The initial ready window is additional to the comparison/write prefix.
constexpr uint32_t genericEepromOperationTimeoutMs(
    uint32_t i2cTimeoutMs, uint32_t eepromTimeoutMs) {
  const uint32_t executableMs = persistentPostWriteReserveMs(
      i2cTimeoutMs, eepromTimeoutMs) + persistentForwardMinimumMs(
      i2cTimeoutMs, true, false) + EEPROM_READY_TIMEOUT_MS;
  return executableMs > GENERIC_EEPROM_OPERATION_TIMEOUT_MS
      ? executableMs : GENERIC_EEPROM_OPERATION_TIMEOUT_MS;
}

int16_t decodeTemperatureRaw(const uint8_t* bytes) {
  const uint16_t raw = static_cast<uint16_t>(
      (static_cast<uint16_t>(bytes[1]) << 4) | (bytes[0] >> 4));
  return (raw & 0x0800u) != 0
      ? static_cast<int16_t>(raw | 0xF000u)
      : static_cast<int16_t>(raw);
}

/// @brief Check if deadline has passed, with wraparound-safe comparison.
/// Uses signed arithmetic to handle 32-bit millisecond wraparound (~49 days).
bool hasDeadlinePassed(uint32_t now_ms, uint32_t deadline_ms) {
  return static_cast<int32_t>(now_ms - deadline_ms) >= 0;
}

Status mapPresenceError(const Status& st) {
  if (st.code == Err::I2C_NACK_ADDR) {
    return Status::Error(Err::DEVICE_NOT_FOUND, "RTC not responding", st.detail);
  }
  return st;
}

bool isKnownRegisterAddress(uint8_t reg) {
  return reg <= cmd::REG_USER_RAM_END ||
         (reg >= cmd::CONFIG_EEPROM_START && reg <= cmd::CONFIG_EEPROM_END);
}

bool validRegisterSpan(uint8_t reg, size_t len) {
  return len != 0 && len <= 256U - static_cast<size_t>(reg);
}

bool validPersistentSpan(uint8_t address, uint8_t length) {
  if (!validRegisterSpan(address, length)) {
    return false;
  }
  const uint16_t end = static_cast<uint16_t>(address) + length - 1U;
  return (address >= cmd::CONFIG_EEPROM_START &&
          end <= cmd::REG_ACTIVE_TREFERENCE1) ||
         (address >= cmd::USER_EEPROM_START && end <= cmd::USER_EEPROM_END);
}

bool isPublicReadableAddress(uint8_t reg) {
  return reg <= cmd::REG_TS_EVI_YEAR ||
         (reg >= cmd::REG_USER_RAM_START && reg <= cmd::REG_USER_RAM_END) ||
         (reg >= cmd::REG_ACTIVE_PMU && reg <= cmd::REG_ACTIVE_TREFERENCE1);
}

bool isRawWritableAddress(uint8_t reg) {
  return reg == cmd::REG_TLOW_THRESHOLD || reg == cmd::REG_THIGH_THRESHOLD ||
         (reg >= cmd::REG_USER_RAM_START && reg <= cmd::REG_USER_RAM_END);
}

bool isKnownRegisterBlock(uint8_t reg, size_t len) {
  if (!validRegisterSpan(reg, len)) {
    return false;
  }

  const uint16_t start = reg;
  const uint16_t end = static_cast<uint16_t>(start + len - 1);
  return end <= cmd::REG_USER_RAM_END ||
         (start >= cmd::CONFIG_EEPROM_START &&
          end <= cmd::CONFIG_EEPROM_END);
}

bool timestampBlock(TimestampSource source, uint8_t& startReg, size_t& len) {
  switch (source) {
    case TimestampSource::TLow:
      startReg = cmd::REG_TS_TLOW_COUNT;
      len = 7;
      return true;
    case TimestampSource::THigh:
      startReg = cmd::REG_TS_THIGH_COUNT;
      len = 7;
      return true;
    case TimestampSource::Evi:
      startReg = cmd::REG_TS_EVI_COUNT;
      len = 8;
      return true;
    default:
      return false;
  }
}

bool timestampResetBit(TimestampSource source, uint8_t& bit) {
  switch (source) {
    case TimestampSource::TLow:
      bit = cmd::TS_TLOW_RESET_BIT;
      return true;
    case TimestampSource::THigh:
      bit = cmd::TS_THIGH_RESET_BIT;
      return true;
    case TimestampSource::Evi:
      bit = cmd::TS_EVI_RESET_BIT;
      return true;
    default:
      return false;
  }
}
}  // namespace

// ===== Lifecycle Functions =====

Status RV3032::begin(const Config& config) {
  if (_initialized) {
    return Status::Error(Err::BUSY, "Driver already initialized");
  }
  if (!config.i2cWrite || !config.i2cWriteRead) {
    return Status::Error(Err::INVALID_CONFIG, "I2C transport callbacks are null");
  }
  if (config.i2cAddress != cmd::I2C_ADDR_7BIT) {
    return Status::Error(Err::INVALID_CONFIG, "RV3032 I2C address must be 0x51");
  }
  if (config.i2cTimeoutMs == 0 || config.i2cTimeoutMs > 100) {
    return Status::Error(Err::INVALID_CONFIG, "I2C timeout must be 1..100 ms");
  }
  if (config.primaryCellI2cTimeoutMs == 0 ||
      config.primaryCellI2cTimeoutMs > PRIMARY_CELL_I2C_TIMEOUT_MAX_MS) {
    return Status::Error(
        Err::INVALID_CONFIG,
        "Primary-cell I2C timeout must be 1..5 ms");
  }
  if (config.eepromTimeoutMs < 10 || config.eepromTimeoutMs > 250) {
    return Status::Error(Err::INVALID_CONFIG, "EEPROM timeout must be 10..250 ms");
  }
  if (config.offlineThreshold < 1) {
    return Status::Error(Err::INVALID_CONFIG, "Offline threshold must be at least 1");
  }
  _resetRuntimeState();
  _config = config;
  _initialized = true;
  _driverState = DriverState::READY;
  return Status::Ok();
}

Status RV3032::tick(uint32_t nowMs) {
  uint8_t instructionsUsed = 0;
  return pollEeprom(nowMs, 1, instructionsUsed);
}

void RV3032::end() {
  _resetRuntimeState();
}

bool RV3032::isEepromBusy() const {
  return _eeprom.persistent.state != EepromState::IDLE ||
         _eeprom.queueCount > 0;
}

Status RV3032::getEepromStatus() const {
  if (isEepromBusy()) {
    return Status::Error(Err::IN_PROGRESS, "EEPROM update in progress");
  }
  return eepromTerminalStatus();
}

Status RV3032::eepromTerminalStatus() const {
  if (!_eepromCleanupStatus.ok()) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "EEPROM cleanup could not be verified",
                         _eepromCleanupStatus.detail);
  }
  if (!_eepromOperationStatus.ok()) return _eepromOperationStatus;
  return Status::Ok();
}

Status RV3032::pollEeprom(uint32_t now_ms, uint8_t maxInstructions, uint8_t& instructionsUsed) {
  instructionsUsed = 0;
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (isOrdinaryJobBusy()) {
    return Status::Error(Err::BUSY, "Cooperative job owns the device");
  }
  return processEeprom(now_ms, maxInstructions, instructionsUsed);
}

bool RV3032::isJobBusy() const {
  return isOrdinaryJobBusy() ||
         _eeprom.persistent.state != EepromState::IDLE;
}

bool RV3032::isOrdinaryJobBusy() const {
  return _job.state != JobState::IDLE;
}

bool RV3032::isEepromPollable() const {
  return _initialized && isEepromBusy() && !isOrdinaryJobBusy();
}

Status RV3032::getJobStatus() const {
  if (isOrdinaryJobBusy()) {
    return Status::Error(Err::IN_PROGRESS, "Job in progress");
  }
  if (_eeprom.persistent.state != EepromState::IDLE) {
    return Status::Error(Err::BUSY,
                         "Generic EEPROM work uses its separate status");
  }
  return _job.lastStatus;
}

Status RV3032::getConfigurationJobResult(
    JobKind kind, const char* inProgressMessage,
    const char* unavailableMessage, ConfigurationJobReport& out) const {
  if (_job.activeKind == kind) {
    return Status::Error(Err::IN_PROGRESS, inProgressMessage);
  }
  if (_job.completedKind != kind) {
    return Status::Error(Err::JOB_RESULT_UNAVAILABLE, unavailableMessage);
  }
  out = _job.configurationReport;
  return _job.lastStatus;
}

Status RV3032::getSetTimerJobResult(ConfigurationJobReport& out) const {
  return getConfigurationJobResult(
      JobKind::SET_TIMER, "Timer configuration in progress",
      "Timer configuration result unavailable", out);
}

Status RV3032::getSetPeriodicUpdateJobResult(
    ConfigurationJobReport& out) const {
  return getConfigurationJobResult(
      JobKind::SET_PERIODIC_UPDATE,
      "Periodic update configuration in progress",
      "Periodic update result unavailable", out);
}

Status RV3032::getSetBackupSwitchModeJobResult(
    ConfigurationJobReport& out) const {
  return getConfigurationJobResult(
      JobKind::SET_BACKUP_SWITCH_MODE,
      "Backup configuration in progress",
      "Backup configuration result unavailable", out);
}

Status RV3032::getSetClkoutConfigJobResult(
    ConfigurationJobReport& out) const {
  return getConfigurationJobResult(
      JobKind::SET_CLKOUT_CONFIG,
      "CLKOUT configuration in progress",
      "CLKOUT configuration result unavailable", out);
}

Status RV3032::getSetTemperatureEventConfigJobResult(
    ConfigurationJobReport& out) const {
  return getConfigurationJobResult(
      JobKind::SET_TEMPERATURE_EVENT_CONFIG,
      "Temperature configuration in progress",
      "Temperature configuration result unavailable", out);
}

Status RV3032::startSetTimerJob(uint16_t ticks, TimerFrequency freq, bool enable) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  if (ticks > 0x0FFF) {
    return Status::Error(Err::INVALID_PARAM, "Timer ticks out of range");
  }
  if (ticks == 0 && enable) {
    return Status::Error(Err::INVALID_PARAM,
                         "Timer zero preset requires disabled state");
  }
  const uint8_t freqRaw = static_cast<uint8_t>(freq);
  if (freqRaw > kMaxTimerFrequency) {
    return Status::Error(Err::INVALID_PARAM, "Timer frequency out of range");
  }

  _job = JobOp{};
  _job.timerTargetPreset[0] = static_cast<uint8_t>(ticks & 0xFFu);
  _job.timerTargetPreset[1] = static_cast<uint8_t>((ticks >> 8) & 0x0Fu);
  _job.timerTargetControl1 = static_cast<uint8_t>(freqRaw & cmd::CTRL1_TD_MASK);
  if (enable) {
    _job.timerTargetControl1 = static_cast<uint8_t>(
        _job.timerTargetControl1 | (1u << cmd::CTRL1_TE_BIT));
  }
  _job.activeKind = JobKind::SET_TIMER;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS, "Job in progress");
  _job.state = JobState::TIMER_READ_CONTROL2_GUARD;
  return _job.lastStatus;
}

Status RV3032::startRegisterUpdateJob(uint8_t reg, uint8_t clearMask, uint8_t setMask) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  if (reg < cmd::REG_USER_RAM_START || reg > cmd::REG_USER_RAM_END) {
    return Status::Error(Err::INVALID_PARAM, "Register update is not allowlisted");
  }

  _job = JobOp{};
  _job.registerUpdateReg = reg;
  _job.registerUpdateImplementedMask = 0xFF;
  _job.registerUpdateClearMask = clearMask;
  _job.registerUpdateSetMask = setMask;
  _job.activeKind = JobKind::REGISTER_UPDATE;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS, "Job in progress");
  _job.state = JobState::REGISTER_UPDATE_READ;
  return _job.lastStatus;
}

Status RV3032::startWriteUserRamJob(uint8_t offset, const uint8_t* buf, size_t len) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  if (buf == nullptr || len == 0) {
    return Status::Error(Err::INVALID_PARAM, "Invalid user RAM write buffer");
  }
  if (offset >= kUserRamSize || len > static_cast<size_t>(kUserRamSize - offset) ||
      len > kJobUserRamBufferSize) {
    return Status::Error(Err::INVALID_PARAM, "User RAM write out of range");
  }

  _job = JobOp{};
  _job.userRamOffset = offset;
  _job.userRamLen = static_cast<uint8_t>(len);
  std::memcpy(_job.userRamBuf, buf, len);
  _job.activeKind = JobKind::WRITE_USER_RAM;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS, "Job in progress");
  _job.state = JobState::WRITE_USER_RAM_CHUNK;
  return _job.lastStatus;
}

Status RV3032::pollJob(uint32_t now_ms, uint8_t maxInstructions, uint8_t& instructionsUsed) {
  instructionsUsed = 0;
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  const auto isConfigurationKind = [&](JobKind kind) -> bool {
    return kind == JobKind::SET_TIMER ||
           kind == JobKind::SET_PERIODIC_UPDATE ||
           kind == JobKind::SET_BACKUP_SWITCH_MODE ||
           kind == JobKind::SET_CLKOUT_CONFIG ||
           kind == JobKind::SET_TEMPERATURE_EVENT_CONFIG;
  };
  const auto configurationRecoveryState = [&](JobKind kind) -> JobState {
    switch (kind) {
      case JobKind::SET_TIMER:
        return JobState::TIMER_CLEANUP_READ;
      case JobKind::SET_PERIODIC_UPDATE:
        return JobState::PERIODIC_CLEANUP_READ;
      case JobKind::SET_BACKUP_SWITCH_MODE:
        return JobState::BACKUP_VERIFY_PMU;
      case JobKind::SET_CLKOUT_CONFIG:
        return JobState::CLKOUT_CLEANUP_READ;
      case JobKind::SET_TEMPERATURE_EVENT_CONFIG:
        return JobState::TEMPERATURE_CLEANUP_READ;
      default:
        return JobState::IDLE;
    }
  };
  if (!isOrdinaryJobBusy() &&
      _eeprom.persistent.state != EepromState::IDLE) {
    return Status::Error(Err::BUSY, "Generic EEPROM work owns the device");
  }
  if (!isOrdinaryJobBusy()) {
    if (_job.activeKind != JobKind::NONE) {
      const Status internal = Status::Error(
          Err::INTERNAL_STATE_ERROR, "Active job has idle state",
          static_cast<int32_t>(_job.activeKind));
      if (_job.activeKind == JobKind::PERSISTENT_ACCESS_RECOVERY) {
        _job.configurationReport.operationStatus = internal;
        _job.configurationReport.finalState =
            _job.configurationReport.mutationAttempted
                ? ConfigurationFinalState::UNKNOWN
                : ConfigurationFinalState::UNCHANGED;
        if (_job.configurationReport.mutationAttempted) {
          _job.configurationReport.cleanupStatus = internal;
          _persistentAccessStateUnproven = true;
          return finishJob(Status::Error(
              Err::CONFIGURATION_CLEANUP_FAILED,
              "Impossible persistent-access recovery state"));
        }
        return finishJob(internal);
      } else if (isConfigurationKind(_job.activeKind)) {
        if (!_job.configurationReport.mutationAttempted) {
          if (_job.configurationReport.operationStatus.ok()) {
            _job.configurationReport.operationStatus = internal;
          }
          _job.configurationReport.finalState =
              ConfigurationFinalState::UNCHANGED;
          return finishJob(_job.configurationReport.operationStatus);
        }
        if (_job.activeKind == JobKind::SET_BACKUP_SWITCH_MODE &&
            _job.configurationReport.finalState ==
                ConfigurationFinalState::REQUESTED_VERIFIED) {
          if (_job.configurationReport.operationStatus.ok()) {
            _job.configurationReport.operationStatus = internal;
          }
          return finishJob(_job.configurationReport.operationStatus);
        }
        const bool cleanupAlreadyEntered =
            !_job.configurationReport.operationStatus.ok() ||
            _job.configurationCleanupWriteAttempted;
        if (cleanupAlreadyEntered) {
          if (_job.configurationReport.cleanupStatus.ok()) {
            _job.configurationReport.cleanupStatus = internal;
          }
          _job.configurationReport.finalState =
              ConfigurationFinalState::UNKNOWN;
          const Status terminal = Status::Error(
              Err::CONFIGURATION_CLEANUP_FAILED,
              "Impossible state during configuration cleanup");
          return finishJob(terminal);
        }
        _job.configurationReport.operationStatus = internal;
        _job.state = configurationRecoveryState(_job.activeKind);
      } else if ((_job.activeKind == JobKind::PERSISTENT_READ ||
                  _job.activeKind == JobKind::USER_EEPROM_WRITE) &&
                 _job.persistent.cleanupRequired) {
        if (_job.persistent.operationStatus.ok()) {
          _job.persistent.operationStatus = internal;
        }
        _job.state = JobState::PERSISTENT;
      } else {
        return finishJob(internal);
      }
    } else {
      return _job.lastStatus;
    }
  }
  if (maxInstructions == 0) {
    return Status::Error(Err::IN_PROGRESS, "Job in progress");
  }

  uint32_t currentNowMs = now_ms;
  while (isOrdinaryJobBusy() && instructionsUsed < maxInstructions) {
    if (_config.nowMs != nullptr) {
      const uint32_t observedNowMs = _nowMs();
      if (static_cast<int32_t>(observedNowMs - currentNowMs) > 0) {
        currentNowMs = observedNowMs;
      }
    }
    const bool persistentJob = _job.state == JobState::PERSISTENT;
    const bool deadlineActive = persistentJob
        ? _job.persistent.deadlineActive : _job.deadlineActive;
    const uint32_t deadlineMs = persistentJob
        ? _job.persistent.deadlineMs : _job.deadlineMs;
    if (deadlineActive && hasDeadlinePassed(currentNowMs, deadlineMs)) {
      Status terminal = Status::Error(Err::TIMEOUT, "Job deadline expired");
      if (_job.activeKind == JobKind::PERSISTENT_ACCESS_RECOVERY) {
        if (_job.configurationReport.operationStatus.ok()) {
          _job.configurationReport.operationStatus = terminal;
        }
        if (_job.recoveryPmuVerified &&
            _job.recoveryControl1Verified) {
          // C0 and EERD are already proven. The remaining activation wait is
          // electrical settling, so an exclusive-deadline timeout must not
          // turn valid access-state evidence into a cleanup failure.
          _job.configurationReport.finalState =
              ConfigurationFinalState::REQUESTED_VERIFIED;
          _persistentAccessStateUnproven = false;
          const Status provenTerminal =
              !_job.configurationReport.cleanupStatus.ok()
                  ? _job.configurationReport.cleanupStatus
                  : _job.configurationReport.operationStatus;
          return finishJob(provenTerminal);
        }
        if (!_job.configurationReport.mutationAttempted) {
          _job.configurationReport.finalState =
              ConfigurationFinalState::UNCHANGED;
          return finishJob(_job.configurationReport.operationStatus);
        }
        if (_job.configurationReport.cleanupStatus.ok()) {
          _job.configurationReport.cleanupStatus = terminal;
        }
        _job.configurationReport.finalState = ConfigurationFinalState::UNKNOWN;
        _persistentAccessStateUnproven = true;
        return finishJob(Status::Error(
            Err::CONFIGURATION_CLEANUP_FAILED,
            "Recovery deadline expired before access-state proof"));
      }
      if (_job.activeKind == JobKind::SET_BACKUP_SWITCH_MODE) {
        if (_job.configurationReport.operationStatus.ok()) {
          _job.configurationReport.operationStatus = terminal;
        }
        if (!_job.configurationReport.mutationAttempted) {
          _job.configurationReport.finalState =
              ConfigurationFinalState::UNCHANGED;
          return finishJob(_job.configurationReport.operationStatus);
        }
        if (_job.configurationReport.finalState ==
            ConfigurationFinalState::REQUESTED_VERIFIED) {
          return finishJob(_job.configurationReport.operationStatus);
        }
        if (_job.configurationReport.cleanupStatus.ok()) {
          _job.configurationReport.cleanupStatus = terminal;
        }
        _job.configurationReport.finalState = ConfigurationFinalState::UNKNOWN;
        terminal = Status::Error(
            Err::CONFIGURATION_CLEANUP_FAILED,
            "Backup deadline expired before PMU reconciliation");
        return finishJob(terminal);
      }
      if (_job.state == JobState::PERSISTENT &&
          _job.persistent.cleanupRequired) {
        if (_job.persistent.cleanupStatus.ok()) {
          _job.persistent.cleanupStatus = Status::Error(
              Err::TIMEOUT,
              "Persistent hard deadline expired before cleanup proof");
        }
        terminal = Status::Error(
            Err::EEPROM_CLEANUP_FAILED,
            "Persistent hard deadline expired before cleanup proof");
        _persistentAccessStateUnproven = true;
        _job.persistent.readResult.cleanupVerified = false;
        _job.persistent.writeReport.cleanupVerified = false;
      } else if (_job.state == JobState::PERSISTENT &&
                 _job.persistent.operationStatus.ok()) {
        _job.persistent.operationStatus = terminal;
      }
      if (_job.state == JobState::PERSISTENT) {
        exposePersistentEvidence(_job.persistent);
      }
      return finishJob(terminal);
    }

    auto callbackBoundary = [&]() -> uint32_t {
      return _job.deadlineActive
          ? _job.deadlineMs
          : currentNowMs + _config.i2cTimeoutMs + 1U;
    };
    auto forwardMutationBoundary = [&]() -> uint32_t {
      const uint32_t boundary = callbackBoundary();
      return _job.mutationCutoffActive
          ? earlierDeadline(currentNowMs, boundary, _job.mutationCutoffMs)
          : boundary;
    };
    auto readJob = [&](uint8_t reg, uint8_t* data, size_t len) -> Status {
      const TimedTransferResult result =
          readRegsBefore(reg, data, len, currentNowMs, callbackBoundary());
      if (result.callbackInvoked) ++instructionsUsed;
      return result.status;
    };
    auto writeJob = [&](uint8_t reg, const uint8_t* data,
                        size_t len) -> Status {
      const TimedTransferResult result =
          writeRegsBefore(reg, data, len, currentNowMs, callbackBoundary());
      if (result.callbackInvoked) ++instructionsUsed;
      return result.status;
    };
    auto writeConfigurationForward = [&](uint8_t reg, const uint8_t* data,
                                         size_t len) -> Status {
      const TimedTransferResult result =
          writeRegsBefore(reg, data, len, currentNowMs, callbackBoundary());
      if (result.callbackInvoked) {
        ++instructionsUsed;
        _job.configurationReport.mutationAttempted = true;
      }
      return result.status;
    };
    auto writeConfigurationCleanup = [&](uint8_t reg, const uint8_t* data,
                                         size_t len) -> Status {
      const TimedTransferResult result =
          writeRegsBefore(reg, data, len, currentNowMs, callbackBoundary());
      if (result.callbackInvoked) {
        ++instructionsUsed;
        _job.configurationCleanupWriteAttempted = true;
      }
      return result.status;
    };
    const Status configurationInProgress = Status::Error(
        Err::IN_PROGRESS, "Configuration job in progress");
    auto rememberConfigurationOperationFailure = [&](const Status& failure) {
      if (_job.configurationReport.operationStatus.ok()) {
        _job.configurationReport.operationStatus = failure;
      }
    };
    auto rememberConfigurationCleanupFailure = [&](const Status& failure) {
      if (_job.configurationReport.cleanupStatus.ok()) {
        _job.configurationReport.cleanupStatus = failure;
      }
    };
    auto failConfiguration = [&](const Status& failure,
                                 JobState recoveryState) -> Status {
      rememberConfigurationOperationFailure(failure);
      if (!_job.configurationReport.mutationAttempted) {
        _job.configurationReport.finalState =
            ConfigurationFinalState::UNCHANGED;
        return finishJob(_job.configurationReport.operationStatus);
      }
      _job.state = recoveryState;
      return configurationInProgress;
    };
    auto markConfigurationRequested = [&]() {
      _job.configurationReport.finalState =
          ConfigurationFinalState::REQUESTED_VERIFIED;
    };
    auto finishConfigurationSuccess = [&]() -> Status {
      markConfigurationRequested();
      return finishJob(_job.configurationReport.operationStatus);
    };
    auto finishConfigurationCleanup = [&](bool safeVerified) -> Status {
      if (safeVerified) {
        _job.configurationReport.finalState =
            ConfigurationFinalState::SAFE_DISABLED_VERIFIED;
        return finishJob(_job.configurationReport.operationStatus);
      }
      _job.configurationReport.finalState = ConfigurationFinalState::UNKNOWN;
      const Status terminal = Status::Error(
          Err::CONFIGURATION_CLEANUP_FAILED,
          "Configuration safe state could not be proven");
      return finishJob(terminal);
    };
    auto finishBackupRequested = [&]() -> Status {
      _job.configurationReport.finalState =
          ConfigurationFinalState::REQUESTED_VERIFIED;
      if (_job.configurationReport.operationStatus.ok() &&
          _job.persistRegisterUpdate &&
          !eepromQueuePush(cmd::REG_ACTIVE_PMU, _job.backupTargetPmu)) {
        rememberConfigurationOperationFailure(Status::Error(
            Err::QUEUE_FULL, "Backup persistence queue full"));
      }
      return finishJob(_job.configurationReport.operationStatus);
    };

    Status st = Status::Ok();
    switch (_job.state) {
      case JobState::TIMER_READ_CONTROL2_GUARD: {
        uint8_t control2 = 0;
        st = readJob(cmd::REG_CONTROL2, &control2, 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::TIMER_CLEANUP_READ);
        }
        if ((control2 & (1u << cmd::CTRL2_TIE_BIT)) != 0) {
          st = Status::Error(
              Err::BUSY, "Disable timer interrupt before configuration");
          return failConfiguration(st, JobState::TIMER_CLEANUP_READ);
        }
        _job.state = JobState::TIMER_READ_CONTROL1;
        break;
      }
      case JobState::TIMER_READ_CONTROL1: {
        st = readJob(cmd::REG_CONTROL1, &_job.timerOriginalControl1, 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::TIMER_CLEANUP_READ);
        }
        const uint8_t timerMask = static_cast<uint8_t>(
            cmd::CTRL1_TD_MASK | (1u << cmd::CTRL1_TE_BIT));
        _job.timerOriginalControl1 = static_cast<uint8_t>(
            _job.timerOriginalControl1 & cmd::CONTROL1_IMPLEMENTED_MASK);
        _job.timerSafeControl1 = static_cast<uint8_t>(
            _job.timerOriginalControl1 & ~(1u << cmd::CTRL1_TE_BIT));
        _job.timerTargetControl1 = static_cast<uint8_t>(
            (_job.timerOriginalControl1 & ~timerMask) |
            (_job.timerTargetControl1 & timerMask));
        _job.state = JobState::TIMER_WRITE_SAFE_CONTROL1;
        break;
      }
      case JobState::TIMER_WRITE_SAFE_CONTROL1:
        st = writeConfigurationForward(
            cmd::REG_CONTROL1, &_job.timerSafeControl1, 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::TIMER_CLEANUP_READ);
        }
        _job.state = JobState::TIMER_WRITE_PRESET;
        break;
      case JobState::TIMER_WRITE_PRESET:
        st = writeConfigurationForward(
            cmd::REG_TIMER_LOW, _job.timerTargetPreset,
            sizeof(_job.timerTargetPreset));
        if (!st.ok()) {
          return failConfiguration(st, JobState::TIMER_CLEANUP_READ);
        }
        _job.state = JobState::TIMER_WRITE_FINAL_CONTROL1;
        break;
      case JobState::TIMER_WRITE_FINAL_CONTROL1:
        st = writeConfigurationForward(
            cmd::REG_CONTROL1, &_job.timerTargetControl1, 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::TIMER_CLEANUP_READ);
        }
        _job.state = JobState::TIMER_VERIFY;
        break;
      case JobState::TIMER_VERIFY: {
        uint8_t observed[6] = {};
        st = readJob(cmd::REG_TIMER_LOW, observed, sizeof(observed));
        const bool matches = st.ok() &&
            (observed[1] & 0xF0u) == 0 &&
            observed[0] == _job.timerTargetPreset[0] &&
            observed[1] == _job.timerTargetPreset[1] &&
            (observed[5] & cmd::CONTROL1_IMPLEMENTED_MASK) ==
                _job.timerTargetControl1;
        if (!matches) {
          if (st.ok()) {
            st = Status::Error(
                Err::REGISTER_WRITE_FAILED, "Timer verification failed",
                registerMismatchDetail(_job.timerTargetControl1,
                    static_cast<uint8_t>(observed[5] &
                                         cmd::CONTROL1_IMPLEMENTED_MASK)));
          }
          return failConfiguration(st, JobState::TIMER_CLEANUP_READ);
        }
        return finishConfigurationSuccess();
      }
      case JobState::TIMER_CLEANUP_READ: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_CONTROL1, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
          return finishConfigurationCleanup(false);
        }
        observed = static_cast<uint8_t>(
            observed & cmd::CONTROL1_IMPLEMENTED_MASK);
        if (observed == _job.timerSafeControl1) {
          return finishConfigurationCleanup(true);
        }
        _job.state = JobState::TIMER_CLEANUP_WRITE;
        break;
      }
      case JobState::TIMER_CLEANUP_WRITE:
        st = writeConfigurationCleanup(
            cmd::REG_CONTROL1, &_job.timerSafeControl1, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
        }
        _job.state = JobState::TIMER_CLEANUP_VERIFY;
        break;
      case JobState::TIMER_CLEANUP_VERIFY: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_CONTROL1, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
          return finishConfigurationCleanup(false);
        }
        observed = static_cast<uint8_t>(
            observed & cmd::CONTROL1_IMPLEMENTED_MASK);
        if (observed != _job.timerSafeControl1) {
          rememberConfigurationCleanupFailure(Status::Error(
              Err::REGISTER_WRITE_FAILED,
              "Configuration safe-state verification failed",
              registerMismatchDetail(_job.timerSafeControl1, observed)));
          return finishConfigurationCleanup(false);
        }
        return finishConfigurationCleanup(true);
      }
      case JobState::PERIODIC_READ_CONTROLS:
        st = readJob(cmd::REG_CONTROL1, _job.periodicOriginal,
                     sizeof(_job.periodicOriginal));
        if (!st.ok()) {
          return failConfiguration(st, JobState::PERIODIC_CLEANUP_READ);
        }
        _job.periodicOriginal[0] = static_cast<uint8_t>(
            _job.periodicOriginal[0] & cmd::CONTROL1_IMPLEMENTED_MASK);
        _job.periodicOriginal[1] = static_cast<uint8_t>(
            _job.periodicOriginal[1] & cmd::CONTROL2_IMPLEMENTED_MASK);
        _job.periodicSafeControl2 = static_cast<uint8_t>(
            _job.periodicOriginal[1] & ~(1u << cmd::CTRL2_UIE_BIT));
        _job.periodicTarget[0] = static_cast<uint8_t>(
            (_job.periodicOriginal[0] & ~(1u << cmd::CTRL1_USEL_BIT)) |
            _job.periodicTarget[0]);
        _job.periodicTarget[1] = static_cast<uint8_t>(
            (_job.periodicOriginal[1] & ~(1u << cmd::CTRL2_UIE_BIT)) |
            _job.periodicTarget[1]);
        _job.state = JobState::PERIODIC_WRITE_SAFE_CONTROL2;
        break;
      case JobState::PERIODIC_WRITE_SAFE_CONTROL2:
        st = writeConfigurationForward(
            cmd::REG_CONTROL2, &_job.periodicSafeControl2, 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::PERIODIC_CLEANUP_READ);
        }
        _job.state = JobState::PERIODIC_WRITE_USEL;
        break;
      case JobState::PERIODIC_WRITE_USEL:
        st = writeConfigurationForward(
            cmd::REG_CONTROL1, &_job.periodicTarget[0], 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::PERIODIC_CLEANUP_READ);
        }
        _job.state = JobState::PERIODIC_WRITE_FINAL_CONTROL2;
        break;
      case JobState::PERIODIC_WRITE_FINAL_CONTROL2:
        st = writeConfigurationForward(
            cmd::REG_CONTROL2, &_job.periodicTarget[1], 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::PERIODIC_CLEANUP_READ);
        }
        _job.state = JobState::PERIODIC_VERIFY;
        break;
      case JobState::PERIODIC_VERIFY: {
        uint8_t observed[2] = {};
        st = readJob(cmd::REG_CONTROL1, observed, sizeof(observed));
        const uint8_t observedControl1 = static_cast<uint8_t>(
            observed[0] & cmd::CONTROL1_IMPLEMENTED_MASK);
        const uint8_t observedControl2 = static_cast<uint8_t>(
            observed[1] & cmd::CONTROL2_IMPLEMENTED_MASK);
        if (!st.ok() || observedControl1 != _job.periodicTarget[0] ||
            observedControl2 != _job.periodicTarget[1]) {
          if (st.ok()) {
            const bool control1Mismatch =
                observedControl1 != _job.periodicTarget[0];
            st = Status::Error(
                Err::REGISTER_WRITE_FAILED,
                "Periodic update verification failed",
                registerMismatchDetail(
                    control1Mismatch ? _job.periodicTarget[0]
                                     : _job.periodicTarget[1],
                    control1Mismatch ? observedControl1 : observedControl2));
          }
          return failConfiguration(st, JobState::PERIODIC_CLEANUP_READ);
        }
        return finishConfigurationSuccess();
      }
      case JobState::PERIODIC_CLEANUP_READ: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_CONTROL2, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
          return finishConfigurationCleanup(false);
        }
        observed = static_cast<uint8_t>(
            observed & cmd::CONTROL2_IMPLEMENTED_MASK);
        if (observed == _job.periodicSafeControl2) {
          return finishConfigurationCleanup(true);
        }
        _job.state = JobState::PERIODIC_CLEANUP_WRITE;
        break;
      }
      case JobState::PERIODIC_CLEANUP_WRITE:
        st = writeConfigurationCleanup(
            cmd::REG_CONTROL2, &_job.periodicSafeControl2, 1);
        if (!st.ok()) rememberConfigurationCleanupFailure(st);
        _job.state = JobState::PERIODIC_CLEANUP_VERIFY;
        break;
      case JobState::PERIODIC_CLEANUP_VERIFY: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_CONTROL2, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
          return finishConfigurationCleanup(false);
        }
        observed = static_cast<uint8_t>(
            observed & cmd::CONTROL2_IMPLEMENTED_MASK);
        if (observed != _job.periodicSafeControl2) {
          rememberConfigurationCleanupFailure(Status::Error(
              Err::REGISTER_WRITE_FAILED,
              "Configuration safe-state verification failed",
              registerMismatchDetail(_job.periodicSafeControl2, observed)));
          return finishConfigurationCleanup(false);
        }
        return finishConfigurationCleanup(true);
      }
      case JobState::BACKUP_READ_CONTROL3: {
        uint8_t control3 = 0;
        st = readJob(cmd::REG_CONTROL3, &control3, 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::BACKUP_VERIFY_PMU);
        }
        if ((control3 & (1u << cmd::CTRL3_BSIE_BIT)) != 0) {
          st = Status::Error(
              Err::BUSY, "Disable backup interrupt before configuration");
          return failConfiguration(st, JobState::BACKUP_VERIFY_PMU);
        }
        _job.state = JobState::BACKUP_READ_PMU;
        break;
      }
      case JobState::BACKUP_READ_PMU: {
        st = readJob(cmd::REG_ACTIVE_PMU, &_job.backupOriginalPmu, 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::BACKUP_VERIFY_PMU);
        }
        _job.backupOriginalPmu = static_cast<uint8_t>(
            _job.backupOriginalPmu & cmd::PMU_IMPLEMENTED_MASK);
        const uint8_t requestedBsm = static_cast<uint8_t>(
            _job.backupTargetPmu & cmd::PMU_BSM_MASK);
        _job.backupTargetPmu = static_cast<uint8_t>(
            (_job.backupOriginalPmu & ~cmd::PMU_BSM_MASK) | requestedBsm);
        const uint8_t observedBsm = static_cast<uint8_t>(
            _job.backupOriginalPmu & cmd::PMU_BSM_MASK);
        const bool requestedOff = requestedBsm == cmd::PMU_BSM_DISABLED;
        const bool alreadyRequested = requestedOff
            ? (observedBsm == cmd::PMU_BSM_DISABLED ||
               observedBsm == cmd::PMU_BSM_DISABLED_ALT)
            : observedBsm == requestedBsm;
        if (!alreadyRequested && !requestedOff &&
            (_job.backupOriginalPmu & cmd::PMU_TCM_MASK) != 0 &&
            _job.backupChargePolicy ==
                BackupChargePolicy::REQUIRE_CHARGER_OFF) {
          st = Status::Error(
              Err::INVALID_PARAM,
              "Clear TCM before enabling backup switching",
              _job.backupOriginalPmu);
          return failConfiguration(st, JobState::BACKUP_VERIFY_PMU);
        }
        if (alreadyRequested) {
          _job.backupTargetPmu = _job.backupOriginalPmu;
        }
        if (_job.persistRegisterUpdate &&
            !eepromQueueContains(cmd::REG_ACTIVE_PMU,
                                 _job.backupTargetPmu) &&
            _eeprom.queueCount >= kEepromQueueSize) {
          st = Status::Error(Err::QUEUE_FULL,
                             "Backup persistence queue full");
          return failConfiguration(st, JobState::BACKUP_VERIFY_PMU);
        }
        if (alreadyRequested) return finishBackupRequested();
        _job.backupActivationRequired =
            (observedBsm == cmd::PMU_BSM_DISABLED ||
             observedBsm == cmd::PMU_BSM_DISABLED_ALT) &&
            (requestedBsm == cmd::PMU_BSM_DIRECT ||
             requestedBsm == cmd::PMU_BSM_LEVEL);
        _job.state = JobState::BACKUP_WRITE_PMU;
        break;
      }
      case JobState::BACKUP_WRITE_PMU: {
        const uint8_t requestedBsm = static_cast<uint8_t>(
            _job.backupTargetPmu & cmd::PMU_BSM_MASK);
        const uint32_t activationMs =
            requestedBsm == cmd::PMU_BSM_DIRECT ? BACKUP_ACTIVATION_DIRECT_MS
            : requestedBsm == cmd::PMU_BSM_LEVEL ? BACKUP_ACTIVATION_LEVEL_MS
            : 0U;
        const uint32_t boundary = forwardMutationBoundary();
        const TimedTransferResult transfer = writeRegsBefore(
            cmd::REG_ACTIVE_PMU, &_job.backupTargetPmu, 1,
            currentNowMs, boundary);
        if (transfer.callbackInvoked) {
          ++instructionsUsed;
          _job.configurationReport.mutationAttempted = true;
          _job.backupActivationNotBeforeMs =
              transfer.completedAtMs + activationMs;
        }
        if (!transfer.status.ok()) {
          rememberConfigurationOperationFailure(transfer.status);
        }
        if (!transfer.callbackInvoked) {
          return failConfiguration(transfer.status,
                                   JobState::BACKUP_VERIFY_PMU);
        }
        _job.state = JobState::BACKUP_VERIFY_PMU;
        break;
      }
      case JobState::BACKUP_VERIFY_PMU: {
        if (!_job.configurationReport.mutationAttempted) {
          return failConfiguration(Status::Error(
              Err::INTERNAL_STATE_ERROR,
              "Backup verification has no mutation evidence"),
              JobState::BACKUP_VERIFY_PMU);
        }
        uint8_t observed = 0;
        st = readJob(cmd::REG_ACTIVE_PMU, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
          _job.configurationReport.finalState =
              ConfigurationFinalState::UNKNOWN;
          const Status terminal = Status::Error(
              Err::CONFIGURATION_CLEANUP_FAILED,
              "Backup PMU reconciliation failed");
          return finishJob(terminal);
        }
        observed = static_cast<uint8_t>(observed & cmd::PMU_IMPLEMENTED_MASK);
        if (observed == _job.backupTargetPmu) {
          _job.configurationReport.finalState =
              ConfigurationFinalState::REQUESTED_VERIFIED;
          if (_job.backupActivationRequired) {
            _job.state = JobState::BACKUP_WAIT_ACTIVATION;
            return configurationInProgress;
          }
          return finishBackupRequested();
        }
        if (observed == _job.backupOriginalPmu) {
          if (_job.configurationReport.operationStatus.ok()) {
            rememberConfigurationOperationFailure(Status::Error(
                Err::REGISTER_WRITE_FAILED,
                "Backup PMU verification failed",
                registerMismatchDetail(_job.backupTargetPmu, observed)));
          }
          _job.configurationReport.finalState =
              ConfigurationFinalState::UNCHANGED;
          return finishJob(_job.configurationReport.operationStatus);
        }
        if (_job.configurationReport.operationStatus.ok()) {
          rememberConfigurationOperationFailure(Status::Error(
              Err::REGISTER_WRITE_FAILED,
              "Backup PMU verification failed",
              registerMismatchDetail(_job.backupTargetPmu, observed)));
        }
        rememberConfigurationCleanupFailure(Status::Error(
            Err::REGISTER_WRITE_FAILED,
            "Backup PMU reconciliation inconclusive",
            registerMismatchDetail(_job.backupTargetPmu, observed)));
        _job.configurationReport.finalState = ConfigurationFinalState::UNKNOWN;
        const Status terminal = Status::Error(
            Err::CONFIGURATION_CLEANUP_FAILED,
            "Backup PMU reconciliation inconclusive");
        return finishJob(terminal);
      }
      case JobState::BACKUP_WAIT_ACTIVATION:
        if (!hasDeadlinePassed(currentNowMs,
                               _job.backupActivationNotBeforeMs)) {
          return configurationInProgress;
        }
        return finishBackupRequested();
      case JobState::REGISTER_UPDATE_READ_QUIESCENCE: {
        uint8_t guard = 0;
        st = readJob(_job.quiescenceGuard.reg, &guard, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        if ((guard & _job.quiescenceGuard.forbiddenMask) != 0) {
          st = Status::Error(
              Err::BUSY, "Disable interrupt before reconfiguration");
          return finishJob(st);
        }
        _job.state = _job.quiescenceNextState;
        break;
      }
      case JobState::REGISTER_UPDATE_READ:
        st = readJob(_job.registerUpdateReg, &_job.registerUpdateValue, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        {
          const uint8_t observedValue = static_cast<uint8_t>(
              _job.registerUpdateValue &
              _job.registerUpdateImplementedMask);
          if (_job.registerUpdateReg == cmd::REG_STATUS) {
            if ((_job.registerUpdateValue &
                 _job.registerUpdateClearMask) == 0) {
              return finishJob(Status::Ok());
            }
            const uint8_t temperatureFlagMask = static_cast<uint8_t>(
                (1u << cmd::STATUS_THF_BIT) |
                (1u << cmd::STATUS_TLF_BIT));
            const uint8_t forbiddenMask = static_cast<uint8_t>(
                temperatureFlagMask &
                static_cast<uint8_t>(~_job.registerUpdateClearMask));
            if ((_job.registerUpdateValue & forbiddenMask) != 0) {
              st = Status::Error(
                  Err::INVALID_PARAM,
                  "Flag clear would have collateral side effects");
              return finishJob(st);
            }
            // Preserve every unnamed lower-six W0C flag even if it asserts
            // after this guard read and before the later write callback.
            _job.registerUpdateValue = static_cast<uint8_t>(
                _job.registerUpdateValue | cmd::STATUS_W0C_PRESERVE_MASK);
          }
          _job.registerUpdateValue = static_cast<uint8_t>(
              ((_job.registerUpdateValue &
                _job.registerUpdateImplementedMask) &
               ~_job.registerUpdateClearMask) |
              _job.registerUpdateSetMask);
          if (_job.registerUpdateReg == cmd::REG_EVI_CONTROL) {
            constexpr uint8_t ESYN_MASK = 1u << cmd::EVI_ESYN_BIT;
            const uint8_t requestedMask = static_cast<uint8_t>(
                _job.registerUpdateClearMask | _job.registerUpdateSetMask);
            // An event can consume ESYN after this read. Copying it could
            // re-arm the next event, while clearing it could cancel a live arm.
            if ((observedValue & ESYN_MASK) != 0 &&
                (requestedMask & ESYN_MASK) == 0) {
              if (_job.registerUpdateValue == observedValue) {
                return finishJob(Status::Ok());
              }
              return finishJob(Status::Error(Err::BUSY, "ESYN is armed"));
            }
          }
          const uint8_t resultingBsm = static_cast<uint8_t>(
              _job.registerUpdateValue & cmd::PMU_BSM_MASK);
          const bool chargingEnabled =
              (_job.registerUpdateValue & cmd::PMU_TCM_MASK) != 0 &&
              (resultingBsm == cmd::PMU_BSM_DIRECT ||
               resultingBsm == cmd::PMU_BSM_LEVEL);
          if (_job.enforceBackupChargePolicy && chargingEnabled &&
              _job.backupChargePolicy ==
                  BackupChargePolicy::REQUIRE_CHARGER_OFF) {
            return finishJob(Status::Error(
                Err::INVALID_PARAM,
                "Disable backup switching before enabling TCM",
                observedValue));
          }
        }
        if (_job.persistRegisterUpdate &&
            !eepromQueueContains(_job.registerUpdateReg,
                                 _job.registerUpdateValue) &&
            _eeprom.queueCount >= kEepromQueueSize) {
          st = Status::Error(Err::QUEUE_FULL,
                             "Configuration persistence queue full");
          return finishJob(st);
        }
        _job.state = JobState::REGISTER_UPDATE_WRITE;
        break;
      case JobState::REGISTER_UPDATE_WRITE:
        st = writeJob(_job.registerUpdateReg, &_job.registerUpdateValue, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        if (_job.persistRegisterUpdate &&
            !eepromQueuePush(_job.registerUpdateReg,
                             _job.registerUpdateValue)) {
          st = Status::Error(Err::QUEUE_FULL,
                             "Configuration persistence queue full");
          return finishJob(st);
        }
        return finishJob(Status::Ok());
      case JobState::TEMP_LSB_CLEAR_READ: {
        uint8_t value = 0;
        st = readJob(cmd::REG_TEMP_LSB, &value, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        if ((value & _job.tempLsbClearMask) == 0) {
          return finishJob(Status::Ok());
        }
        if ((value & cmd::EEPROM_BUSY_MASK) != 0) {
          st = Status::Error(Err::BUSY, "EEPROM engine is busy");
          return finishJob(st);
        }
        _job.registerUpdateValue = static_cast<uint8_t>(
            cmd::TEMP_LSB_W0C_MASK & ~_job.tempLsbClearMask);
        _job.state = JobState::TEMP_LSB_CLEAR_WRITE;
        break;
      }
      case JobState::TEMP_LSB_CLEAR_WRITE:
        st = writeJob(cmd::REG_TEMP_LSB, &_job.registerUpdateValue, 1);
        return finishJob(st);
      case JobState::EVI_RESET_READ: {
        st = readJob(cmd::REG_TS_CONTROL, &_job.registerUpdateValue, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        const uint8_t resetMask = static_cast<uint8_t>(
            1u << cmd::TS_EVI_RESET_BIT);
        const bool resetAlreadySet =
            (_job.registerUpdateValue & resetMask) != 0;
        _job.registerUpdateValue = static_cast<uint8_t>(
            _job.registerUpdateValue & cmd::TS_CONTROL_OVERWRITE_MASK);
        if (resetAlreadySet) {
          _job.state = JobState::EVI_RESET_WRITE_CLEAR;
        } else {
          _job.registerUpdateValue = static_cast<uint8_t>(
              _job.registerUpdateValue | resetMask);
          _job.state = JobState::EVI_RESET_WRITE_SET;
        }
        break;
      }
      case JobState::EVI_RESET_WRITE_CLEAR:
        st = writeJob(cmd::REG_TS_CONTROL, &_job.registerUpdateValue, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        _job.registerUpdateValue = static_cast<uint8_t>(
            _job.registerUpdateValue |
            (1u << cmd::TS_EVI_RESET_BIT));
        _job.state = JobState::EVI_RESET_WRITE_SET;
        break;
      case JobState::EVI_RESET_WRITE_SET:
        st = writeJob(cmd::REG_TS_CONTROL, &_job.registerUpdateValue, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        return finishJob(Status::Ok());
      case JobState::REGISTER_BLOCK_UPDATE_READ:
        st = readJob(_job.registerBlockReg, _job.registerBlockValues,
                      _job.registerBlockLen);
        if (!st.ok()) {
          return finishJob(st);
        }
        for (uint8_t i = 0; i < _job.registerBlockLen; ++i) {
          _job.registerBlockValues[i] = static_cast<uint8_t>(
              ((_job.registerBlockValues[i] &
                _job.registerBlockImplemented[i]) &
               ~_job.registerBlockClear[i]) |
              _job.registerBlockSet[i]);
        }
        if (_job.persistRegisterUpdate) {
          uint8_t requiredCapacity = 0;
          for (uint8_t i = 0; i < _job.registerBlockLen; ++i) {
            if (!eepromQueueContains(
                    static_cast<uint8_t>(_job.registerBlockReg + i),
                    _job.registerBlockValues[i])) {
              ++requiredCapacity;
            }
          }
          if (requiredCapacity >
              static_cast<uint8_t>(kEepromQueueSize - _eeprom.queueCount)) {
            st = Status::Error(
                Err::QUEUE_FULL,
                "Configuration persistence queue lacks capacity");
            return finishJob(st);
          }
        }
        _job.state = JobState::REGISTER_BLOCK_UPDATE_WRITE;
        break;
      case JobState::REGISTER_BLOCK_UPDATE_WRITE:
        st = writeJob(_job.registerBlockReg, _job.registerBlockValues,
                       _job.registerBlockLen);
        if (st.ok() && _job.persistRegisterUpdate) {
          for (uint8_t i = 0; i < _job.registerBlockLen; ++i) {
            if (!eepromQueuePush(
                    static_cast<uint8_t>(_job.registerBlockReg + i),
                    _job.registerBlockValues[i])) {
              st = Status::Error(Err::QUEUE_FULL,
                                 "Configuration persistence queue full");
              break;
            }
          }
        }
        return finishJob(st);
      case JobState::CLKOUT_READ_ACTIVE: {
        st = readJob(cmd::REG_ACTIVE_PMU, _job.clkoutOriginal,
                     sizeof(_job.clkoutOriginal));
        if (!st.ok()) {
          return failConfiguration(st, JobState::CLKOUT_CLEANUP_READ);
        }
        if (_job.clkoutLegacyFrequency) {
          _job.clkoutTarget[0] = static_cast<uint8_t>(
              _job.clkoutOriginal[0] & cmd::PMU_NCLKE_MASK);
          _job.clkoutTarget[2] = _job.clkoutOriginal[2];
          _job.clkoutTarget[3] = static_cast<uint8_t>(
              (_job.clkoutTarget[3] & cmd::CLKOUT_FREQ_MASK) |
              (_job.clkoutOriginal[3] & cmd::CLKOUT_HFD_HIGH_MASK));
        }
        _job.clkoutOriginal[0] = static_cast<uint8_t>(
            _job.clkoutOriginal[0] & cmd::PMU_IMPLEMENTED_MASK);
        _job.clkoutTarget[0] = static_cast<uint8_t>(
            (_job.clkoutOriginal[0] &
             static_cast<uint8_t>(~cmd::PMU_NCLKE_MASK)) |
            (_job.clkoutTarget[0] & cmd::PMU_NCLKE_MASK));
        _job.clkoutTarget[1] = static_cast<uint8_t>(
            _job.clkoutOriginal[1] &
            cmd::OFFSET_REGISTER_IMPLEMENTED_MASK);
        _job.clkoutSafePmu = static_cast<uint8_t>(
            _job.clkoutOriginal[0] | cmd::PMU_NCLKE_MASK);
        if (_job.persistRegisterUpdate) {
          uint8_t requiredCapacity = 0;
          for (uint8_t index : CLKOUT_PERSIST_INDEXES) {
            if (!eepromQueueContains(
                    static_cast<uint8_t>(cmd::REG_ACTIVE_PMU + index),
                    _job.clkoutTarget[index])) {
              ++requiredCapacity;
            }
          }
          if (requiredCapacity >
              static_cast<uint8_t>(kEepromQueueSize - _eeprom.queueCount)) {
            st = Status::Error(
                Err::QUEUE_FULL,
                "CLKOUT persistence queue lacks capacity");
            return failConfiguration(st, JobState::CLKOUT_CLEANUP_READ);
          }
        }
        _job.state = JobState::CLKOUT_READ_GUARDS;
        break;
      }
      case JobState::CLKOUT_READ_GUARDS: {
        uint8_t guard[4] = {};
        st = readJob(cmd::REG_TEMP_LSB, guard, sizeof(guard));
        if (!st.ok()) {
          return failConfiguration(st, JobState::CLKOUT_CLEANUP_READ);
        }
        if ((guard[0] & cmd::TEMP_CLKF_MASK) != 0 ||
            (guard[3] & (1u << cmd::CTRL2_CLKIE_BIT)) != 0) {
          st = Status::Error(
              Err::BUSY,
              "Disable interrupt-controlled CLKOUT before reconfiguration");
          return failConfiguration(st, JobState::CLKOUT_CLEANUP_READ);
        }
        _job.state = JobState::CLKOUT_WRITE_SAFE_CONFIG;
        break;
      }
      case JobState::CLKOUT_WRITE_SAFE_CONFIG: {
        uint8_t safeTarget[4] = {
            _job.clkoutSafePmu, _job.clkoutTarget[1],
            _job.clkoutTarget[2], _job.clkoutTarget[3]};
        st = writeConfigurationForward(
            cmd::REG_ACTIVE_PMU, safeTarget, sizeof(safeTarget));
        if (!st.ok()) {
          return failConfiguration(st, JobState::CLKOUT_CLEANUP_READ);
        }
        _job.state = JobState::CLKOUT_WRITE_FINAL_PMU;
        break;
      }
      case JobState::CLKOUT_WRITE_FINAL_PMU:
        st = writeConfigurationForward(
            cmd::REG_ACTIVE_PMU, &_job.clkoutTarget[0], 1);
        if (!st.ok()) {
          return failConfiguration(st, JobState::CLKOUT_CLEANUP_READ);
        }
        _job.state = JobState::CLKOUT_VERIFY;
        break;
      case JobState::CLKOUT_VERIFY: {
        uint8_t observed[4] = {};
        st = readJob(cmd::REG_ACTIVE_PMU, observed, sizeof(observed));
        observed[0] = static_cast<uint8_t>(
            observed[0] & cmd::PMU_IMPLEMENTED_MASK);
        if (!st.ok()) {
          return failConfiguration(st, JobState::CLKOUT_CLEANUP_READ);
        }
        for (size_t index = 0; index < sizeof(observed); ++index) {
          if (observed[index] != _job.clkoutTarget[index]) {
            st = Status::Error(
                Err::REGISTER_WRITE_FAILED, "CLKOUT verification failed",
                registerMismatchDetail(_job.clkoutTarget[index],
                                       observed[index]));
            return failConfiguration(st, JobState::CLKOUT_CLEANUP_READ);
          }
        }
        markConfigurationRequested();
        if (_job.persistRegisterUpdate &&
            _job.configurationReport.operationStatus.ok()) {
          for (uint8_t index : CLKOUT_PERSIST_INDEXES) {
            if (!eepromQueuePush(
                    static_cast<uint8_t>(cmd::REG_ACTIVE_PMU + index),
                    _job.clkoutTarget[index])) {
              st = Status::Error(Err::QUEUE_FULL,
                                 "CLKOUT persistence queue full");
              rememberConfigurationOperationFailure(st);
              return finishJob(_job.configurationReport.operationStatus);
            }
          }
        }
        return finishJob(_job.configurationReport.operationStatus);
      }
      case JobState::CLKOUT_CLEANUP_READ: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_ACTIVE_PMU, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
          return finishConfigurationCleanup(false);
        }
        observed = static_cast<uint8_t>(observed & cmd::PMU_IMPLEMENTED_MASK);
        if (observed == _job.clkoutSafePmu) {
          return finishConfigurationCleanup(true);
        }
        _job.state = JobState::CLKOUT_CLEANUP_WRITE;
        break;
      }
      case JobState::CLKOUT_CLEANUP_WRITE:
        st = writeConfigurationCleanup(
            cmd::REG_ACTIVE_PMU, &_job.clkoutSafePmu, 1);
        if (!st.ok()) rememberConfigurationCleanupFailure(st);
        _job.state = JobState::CLKOUT_CLEANUP_VERIFY;
        break;
      case JobState::CLKOUT_CLEANUP_VERIFY: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_ACTIVE_PMU, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
          return finishConfigurationCleanup(false);
        }
        observed = static_cast<uint8_t>(observed & cmd::PMU_IMPLEMENTED_MASK);
        if (observed != _job.clkoutSafePmu) {
          rememberConfigurationCleanupFailure(Status::Error(
              Err::REGISTER_WRITE_FAILED,
              "Configuration safe-state verification failed",
              registerMismatchDetail(_job.clkoutSafePmu, observed)));
          return finishConfigurationCleanup(false);
        }
        return finishConfigurationCleanup(true);
      }
      case JobState::TEMPERATURE_READ_CONFIG:
        st = readJob(cmd::REG_CONTROL3, _job.temperatureOriginal,
                     sizeof(_job.temperatureOriginal));
        if (!st.ok()) {
          return failConfiguration(st,
                                   JobState::TEMPERATURE_CLEANUP_READ);
        }
        _job.temperatureOriginal[0] = static_cast<uint8_t>(
            _job.temperatureOriginal[0] & cmd::CONTROL3_IMPLEMENTED_MASK);
        _job.temperatureOriginal[1] = static_cast<uint8_t>(
            _job.temperatureOriginal[1] & cmd::TS_CONTROL_OVERWRITE_MASK);
        {
          const uint8_t requestedControl3 = _job.temperatureTarget[0];
          const uint8_t requestedOverwrite = _job.temperatureTarget[1];
          const uint8_t requestedLowThreshold = _job.temperatureTarget[4];
          const uint8_t requestedHighThreshold = _job.temperatureTarget[5];
          const uint8_t controlMask = static_cast<uint8_t>(
              (1u << cmd::CTRL3_THE_BIT) | (1u << cmd::CTRL3_TLE_BIT) |
              (1u << cmd::CTRL3_THIE_BIT) | (1u << cmd::CTRL3_TLIE_BIT));
          const uint8_t overwriteMask = static_cast<uint8_t>(
              (1u << cmd::TS_TLOW_OVERWRITE_BIT) |
              (1u << cmd::TS_THIGH_OVERWRITE_BIT));
          std::memcpy(_job.temperatureTarget, _job.temperatureOriginal,
                      sizeof(_job.temperatureTarget));
          _job.temperatureTarget[0] = static_cast<uint8_t>(
              (_job.temperatureOriginal[0] & ~controlMask) |
              (requestedControl3 & controlMask));
          _job.temperatureTarget[1] = static_cast<uint8_t>(
              (_job.temperatureOriginal[1] & ~overwriteMask) |
              (requestedOverwrite & overwriteMask));
          _job.temperatureTarget[4] = requestedLowThreshold;
          _job.temperatureTarget[5] = requestedHighThreshold;
          _job.temperatureSafeControl3 = static_cast<uint8_t>(
              _job.temperatureOriginal[0] & ~controlMask);
        }
        _job.state = JobState::TEMPERATURE_WRITE_SAFE_CONTROL3;
        break;
      case JobState::TEMPERATURE_WRITE_SAFE_CONTROL3:
        st = writeConfigurationForward(
            cmd::REG_CONTROL3, &_job.temperatureSafeControl3, 1);
        if (!st.ok()) {
          return failConfiguration(st,
                                   JobState::TEMPERATURE_CLEANUP_READ);
        }
        _job.state = JobState::TEMPERATURE_WRITE_TIMESTAMP_CONTROL;
        break;
      case JobState::TEMPERATURE_WRITE_TIMESTAMP_CONTROL:
        st = writeConfigurationForward(
            cmd::REG_TS_CONTROL, &_job.temperatureTarget[1], 1);
        if (!st.ok()) {
          return failConfiguration(st,
                                   JobState::TEMPERATURE_CLEANUP_READ);
        }
        _job.state = JobState::TEMPERATURE_WRITE_THRESHOLDS;
        break;
      case JobState::TEMPERATURE_WRITE_THRESHOLDS:
        st = writeConfigurationForward(
            cmd::REG_TLOW_THRESHOLD, &_job.temperatureTarget[4], 2);
        if (!st.ok()) {
          return failConfiguration(st,
                                   JobState::TEMPERATURE_CLEANUP_READ);
        }
        _job.state = JobState::TEMPERATURE_WRITE_INTERRUPTS;
        break;
      case JobState::TEMPERATURE_WRITE_INTERRUPTS: {
        const uint8_t detectionMask = static_cast<uint8_t>(
            (1u << cmd::CTRL3_THE_BIT) | (1u << cmd::CTRL3_TLE_BIT));
        const uint8_t interruptsOnly = static_cast<uint8_t>(
            _job.temperatureTarget[0] & ~detectionMask);
        st = writeConfigurationForward(
            cmd::REG_CONTROL3, &interruptsOnly, 1);
        if (!st.ok()) {
          return failConfiguration(st,
                                   JobState::TEMPERATURE_CLEANUP_READ);
        }
        _job.state = JobState::TEMPERATURE_WRITE_DETECTION;
        break;
      }
      case JobState::TEMPERATURE_WRITE_DETECTION:
        st = writeConfigurationForward(
            cmd::REG_CONTROL3, &_job.temperatureTarget[0], 1);
        if (!st.ok()) {
          return failConfiguration(st,
                                   JobState::TEMPERATURE_CLEANUP_READ);
        }
        _job.state = JobState::TEMPERATURE_VERIFY;
        break;
      case JobState::TEMPERATURE_VERIFY: {
        uint8_t observed[6] = {};
        st = readJob(cmd::REG_CONTROL3, observed, sizeof(observed));
        const uint8_t overwriteMask = static_cast<uint8_t>(
            (1u << cmd::TS_TLOW_OVERWRITE_BIT) |
            (1u << cmd::TS_THIGH_OVERWRITE_BIT));
        const bool matches = st.ok() &&
            (observed[0] & cmd::CONTROL3_IMPLEMENTED_MASK) ==
                _job.temperatureTarget[0] &&
            (observed[1] & overwriteMask) ==
                (_job.temperatureTarget[1] & overwriteMask) &&
            observed[4] == _job.temperatureTarget[4] &&
            observed[5] == _job.temperatureTarget[5];
        if (!matches) {
          if (st.ok()) {
            st = Status::Error(
                Err::REGISTER_WRITE_FAILED,
                "Temperature configuration verification failed",
                registerMismatchDetail(_job.temperatureTarget[0],
                    static_cast<uint8_t>(observed[0] &
                                         cmd::CONTROL3_IMPLEMENTED_MASK)));
          }
          return failConfiguration(st,
                                   JobState::TEMPERATURE_CLEANUP_READ);
        }
        return finishConfigurationSuccess();
      }
      case JobState::TEMPERATURE_CLEANUP_READ: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_CONTROL3, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
          return finishConfigurationCleanup(false);
        }
        observed = static_cast<uint8_t>(
            observed & cmd::CONTROL3_IMPLEMENTED_MASK);
        if (observed == _job.temperatureSafeControl3) {
          return finishConfigurationCleanup(true);
        }
        _job.state = JobState::TEMPERATURE_CLEANUP_WRITE;
        break;
      }
      case JobState::TEMPERATURE_CLEANUP_WRITE:
        st = writeConfigurationCleanup(
            cmd::REG_CONTROL3, &_job.temperatureSafeControl3, 1);
        if (!st.ok()) rememberConfigurationCleanupFailure(st);
        _job.state = JobState::TEMPERATURE_CLEANUP_VERIFY;
        break;
      case JobState::TEMPERATURE_CLEANUP_VERIFY: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_CONTROL3, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
          return finishConfigurationCleanup(false);
        }
        observed = static_cast<uint8_t>(
            observed & cmd::CONTROL3_IMPLEMENTED_MASK);
        if (observed != _job.temperatureSafeControl3) {
          rememberConfigurationCleanupFailure(Status::Error(
              Err::REGISTER_WRITE_FAILED,
              "Configuration safe-state verification failed",
              registerMismatchDetail(_job.temperatureSafeControl3, observed)));
          return finishConfigurationCleanup(false);
        }
        return finishConfigurationCleanup(true);
      }
      case JobState::WRITE_USER_RAM_CHUNK: {
        const uint8_t remaining = static_cast<uint8_t>(_job.userRamLen - _job.userRamWritten);
        const uint8_t chunk =
            remaining > REGISTER_WRITE_PAYLOAD_CAPACITY
                ? static_cast<uint8_t>(REGISTER_WRITE_PAYLOAD_CAPACITY)
                : remaining;
        st = writeJob(static_cast<uint8_t>(cmd::REG_USER_RAM_START +
                                            _job.userRamOffset +
                                            _job.userRamWritten),
                       &_job.userRamBuf[_job.userRamWritten],
                       chunk);
        if (!st.ok()) {
          return finishJob(st);
        }
        _job.userRamWritten = static_cast<uint8_t>(_job.userRamWritten + chunk);
        if (_job.userRamWritten >= _job.userRamLen) {
          return finishJob(Status::Ok());
        }
        break;
      }
      case JobState::READ_TEMPERATURE_FIRST:
        st = readJob(cmd::REG_TEMP_LSB, _job.firstTemperature,
                      sizeof(_job.firstTemperature));
        if (!st.ok()) {
          return finishJob(st);
        }
        _job.state = JobState::READ_TEMPERATURE_SECOND;
        break;
      case JobState::READ_TEMPERATURE_SECOND: {
        uint8_t second[2] = {};
        st = readJob(cmd::REG_TEMP_LSB, second, sizeof(second));
        if (!st.ok()) {
          return finishJob(st);
        }
        if ((_job.firstTemperature[0] & 0xF0u) != (second[0] & 0xF0u) ||
            _job.firstTemperature[1] != second[1]) {
          st = Status::Error(Err::INCOHERENT_DATA,
                             "Temperature samples did not agree");
          return finishJob(st);
        }
        _job.coherentTemperature.raw = decodeTemperatureRaw(second);
        _job.coherentTemperature.celsius =
            static_cast<float>(_job.coherentTemperature.raw) / 16.0f;
        return finishJob(Status::Ok());
      }
      case JobState::READ_TIME_STATUS:
        st = readJob(cmd::REG_STATUS, &_job.timeSnapshot.statusRaw, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        _job.timeSnapshot.statusFlags =
            decodeStatusFlags(_job.timeSnapshot.statusRaw);
        _job.timeSnapshot.statusValid = true;
        if (_job.timeSnapshot.statusFlags.powerOnReset ||
            _job.timeSnapshot.statusFlags.voltageLow) {
          return finishJob(Status::Ok());
        }
        _job.state = JobState::READ_TIME_CALENDAR;
        break;
      case JobState::READ_TIME_CALENDAR:
        st = readJob(cmd::REG_SECONDS, _job.calendarBuf, sizeof(_job.calendarBuf));
        if (!st.ok()) {
          return finishJob(st);
        }
        if (!decodeCalendar(_job.calendarBuf, _job.timeSnapshot.time)) {
          st = Status::Error(Err::INVALID_DATETIME, "Invalid calendar encoding");
          return finishJob(st);
        }
        _job.timeSnapshot.timeValid = true;
        return finishJob(Status::Ok());
      case JobState::SET_TIME_READ_STATUS_BEFORE:
        st = readJob(cmd::REG_STATUS, &_job.verifiedSet.statusBefore, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        _job.verifiedSet.statusBeforeValid = true;
        _job.state = JobState::SET_TIME_WRITE_CALENDAR;
        break;
      case JobState::SET_TIME_WRITE_CALENDAR: {
        const uint32_t boundary = forwardMutationBoundary();
        const TimedTransferResult transfer = writeRegsBefore(
            cmd::REG_SECONDS, _job.calendarBuf, sizeof(_job.calendarBuf),
            currentNowMs, boundary);
        _job.verifiedSet.calendarWriteAttempted = transfer.callbackInvoked;
        if (transfer.callbackInvoked) ++instructionsUsed;
        st = transfer.status;
        if (transfer.callbackInvoked) {
          _job.verifiedSet.calendarWriteStatus = transfer.callbackStatus;
        }
        if (!transfer.callbackInvoked) {
          return finishJob(st);
        }
        _job.verifiedSet.calendarWriteAmbiguous = !st.ok();
        _job.state = JobState::SET_TIME_VERIFY_CALENDAR;
        break;
      }
      case JobState::SET_TIME_VERIFY_CALENDAR: {
        uint8_t observed[7] = {};
        st = readJob(cmd::REG_SECONDS, observed, sizeof(observed));
        if (!st.ok()) {
          return finishJob(st);
        }
        DateTime decoded{};
        if (!decodeCalendar(observed, decoded) ||
            !acceptedVerifiedTime(_job.verifiedSet.requested, decoded)) {
          st = Status::Error(Err::EEPROM_VERIFY_FAILED, "Calendar readback mismatch");
          return finishJob(st);
        }
        _job.verifiedSet.verified = decoded;
        _job.verifiedSet.verifiedValid = true;
        if (_job.verifiedSet.calendarWriteAmbiguous) {
          _job.verifiedSet.verifiedAfterAmbiguousWrite = true;
        }
        _job.state = JobState::SET_TIME_READ_STATUS_BEFORE_CLEAR;
        break;
      }
      case JobState::SET_TIME_READ_STATUS_BEFORE_CLEAR:
        st = readJob(cmd::REG_STATUS, &_job.verifiedSet.statusBeforeClear, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        _job.verifiedSet.statusBeforeClearValid = true;
        _job.verifiedSet.temperatureHighWasSetBeforeClear =
            (_job.verifiedSet.statusBeforeClear & 0x80u) != 0;
        _job.verifiedSet.temperatureLowWasSetBeforeClear =
            (_job.verifiedSet.statusBeforeClear & 0x40u) != 0;
        _job.state = JobState::SET_TIME_WRITE_STATUS;
        break;
      case JobState::SET_TIME_WRITE_STATUS: {
        const uint8_t value = cmd::STATUS_CLEAR_INVALID_TIME_VALUE;
        const uint32_t boundary = forwardMutationBoundary();
        const TimedTransferResult transfer = writeRegsBefore(
            cmd::REG_STATUS, &value, 1, currentNowMs, boundary);
        _job.verifiedSet.statusWriteAttempted = transfer.callbackInvoked;
        if (transfer.callbackInvoked) ++instructionsUsed;
        st = transfer.status;
        if (transfer.callbackInvoked) {
          _job.verifiedSet.statusWriteStatus = transfer.callbackStatus;
        }
        if (!transfer.callbackInvoked) {
          return finishJob(st);
        }
        _job.verifiedSet.statusWriteAmbiguous = !st.ok();
        _job.state = JobState::SET_TIME_READ_STATUS_AFTER;
        break;
      }
      case JobState::SET_TIME_READ_STATUS_AFTER:
        st = readJob(cmd::REG_STATUS, &_job.verifiedSet.statusAfter, 1);
        if (!st.ok()) {
          return finishJob(st);
        }
        _job.verifiedSet.statusAfterValid = true;
        if ((_job.verifiedSet.statusAfter & 0x03u) != 0) {
          st = Status::Error(Err::EEPROM_VERIFY_FAILED, "Invalid-time flags remain set");
          return finishJob(st);
        }
        if (_job.verifiedSet.statusWriteAmbiguous) {
          _job.verifiedSet.verifiedAfterAmbiguousWrite = true;
        }
        _job.state = JobState::SET_TIME_READ_FINAL_CALENDAR;
        break;
      case JobState::SET_TIME_READ_FINAL_CALENDAR: {
        uint8_t observed[7] = {};
        st = readJob(cmd::REG_SECONDS, observed, sizeof(observed));
        if (!st.ok()) {
          return finishJob(st);
        }
        DateTime decoded{};
        if (!decodeCalendar(observed, decoded) ||
            !acceptedVerifiedTime(_job.verifiedSet.requested, decoded)) {
          st = Status::Error(Err::EEPROM_VERIFY_FAILED, "Final calendar mismatch");
          return finishJob(st);
        }
        uint32_t firstUnix = 0;
        uint32_t finalUnix = 0;
        if (!dateTimeToUnix(_job.verifiedSet.verified, firstUnix).ok() ||
            !dateTimeToUnix(decoded, finalUnix).ok() || finalUnix < firstUnix) {
          st = Status::Error(Err::EEPROM_VERIFY_FAILED, "Final calendar moved backward");
          return finishJob(st);
        }
        _job.verifiedSet.verified = decoded;
        if (_job.verifiedSet.statusWriteAmbiguous) {
          _job.verifiedSet.verifiedAfterAmbiguousWrite = true;
        }
        return finishJob(Status::Ok());
      }
      case JobState::RECOVERY_WAIT_READY: {
        if (_job.recoveryReadyChecks != 0 &&
            !hasDeadlinePassed(currentNowMs, _job.recoveryNotBeforeMs)) {
          return configurationInProgress;
        }
        if (hasDeadlinePassed(currentNowMs,
                              _job.recoveryReadyDeadlineMs)) {
          rememberConfigurationOperationFailure(Status::Error(
              Err::TIMEOUT, "EEPROM busy during access-state recovery"));
          // EEbusy gates EECMD dispatch, not direct C0/EERD restoration.
          _job.state = JobState::RECOVERY_READ_CONTROL1;
          break;
        }
        uint8_t temp = 0;
        const uint32_t boundary = earlierDeadline(
            currentNowMs, callbackBoundary(),
            _job.recoveryReadyDeadlineMs);
        const TimedTransferResult transfer = readRegsBefore(
            cmd::REG_TEMP_LSB, &temp, 1, currentNowMs, boundary);
        if (transfer.callbackInvoked) ++instructionsUsed;
        if (!transfer.status.ok()) {
          rememberConfigurationOperationFailure(transfer.status);
          _job.state = JobState::RECOVERY_READ_CONTROL1;
          break;
        }
        if ((temp & cmd::EEPROM_BUSY_MASK) != 0) {
          const uint16_t checkCap = static_cast<uint16_t>(
              _config.eepromTimeoutMs + 1U);
          if (++_job.recoveryReadyChecks >= checkCap) {
            rememberConfigurationOperationFailure(Status::Error(
                Err::TIMEOUT, "EEPROM busy check cap reached"));
            _job.state = JobState::RECOVERY_READ_CONTROL1;
            break;
          }
          _job.recoveryNotBeforeMs =
              currentNowMs + EEPROM_BUSY_POLL_INTERVAL_MS;
          return configurationInProgress;
        }
        _job.state = JobState::RECOVERY_READ_CONTROL1;
        break;
      }
      case JobState::RECOVERY_READ_CONTROL1: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_CONTROL1, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationOperationFailure(st);
          _job.configurationReport.finalState =
              ConfigurationFinalState::UNCHANGED;
          return finishJob(_job.configurationReport.operationStatus);
        }
        _job.recoveryControl1Target = static_cast<uint8_t>(
            (observed & cmd::CONTROL1_IMPLEMENTED_MASK) &
            ~cmd::CONTROL1_EERD_MASK);
        _job.state = JobState::RECOVERY_WRITE_PMU;
        break;
      }
      case JobState::RECOVERY_WRITE_PMU: {
        const uint32_t boundary = forwardMutationBoundary();
        const TimedTransferResult transfer = writeRegsBefore(
            cmd::REG_ACTIVE_PMU, &_job.backupTargetPmu, 1,
            currentNowMs, boundary);
        if (transfer.callbackInvoked) {
          ++instructionsUsed;
          _job.configurationReport.mutationAttempted = true;
          const uint8_t bsm = static_cast<uint8_t>(
              _job.backupTargetPmu & cmd::PMU_BSM_MASK);
          const uint32_t activationMs =
              bsm == cmd::PMU_BSM_LEVEL ? BACKUP_ACTIVATION_LEVEL_MS
              : bsm == cmd::PMU_BSM_DIRECT ? BACKUP_ACTIVATION_DIRECT_MS
              : 0U;
          _job.backupActivationNotBeforeMs =
              transfer.completedAtMs + activationMs;
        }
        if (!transfer.status.ok()) {
          rememberConfigurationOperationFailure(transfer.status);
        }
        if (!transfer.callbackInvoked) {
          _job.configurationReport.finalState =
              ConfigurationFinalState::UNCHANGED;
          return finishJob(_job.configurationReport.operationStatus);
        }
        _job.state = JobState::RECOVERY_VERIFY_PMU;
        break;
      }
      case JobState::RECOVERY_VERIFY_PMU: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_ACTIVE_PMU, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationOperationFailure(st);
        } else {
          observed = static_cast<uint8_t>(
              observed & cmd::PMU_IMPLEMENTED_MASK);
          if (observed == _job.backupTargetPmu) {
            _job.recoveryPmuVerified = true;
          } else {
            rememberConfigurationOperationFailure(Status::Error(
                Err::REGISTER_WRITE_FAILED,
                "Recovery PMU verification failed",
                registerMismatchDetail(_job.backupTargetPmu, observed)));
          }
        }
        _job.state = JobState::RECOVERY_WRITE_CONTROL1;
        break;
      }
      case JobState::RECOVERY_WRITE_CONTROL1:
        st = writeConfigurationCleanup(
            cmd::REG_CONTROL1, &_job.recoveryControl1Target, 1);
        if (!st.ok()) rememberConfigurationCleanupFailure(st);
        _job.state = JobState::RECOVERY_VERIFY_CONTROL1;
        break;
      case JobState::RECOVERY_VERIFY_CONTROL1: {
        uint8_t observed = 0;
        st = readJob(cmd::REG_CONTROL1, &observed, 1);
        if (!st.ok()) {
          rememberConfigurationCleanupFailure(st);
        } else {
          observed = static_cast<uint8_t>(
              observed & cmd::CONTROL1_IMPLEMENTED_MASK);
          if (observed == _job.recoveryControl1Target) {
            _job.recoveryControl1Verified = true;
          } else {
            rememberConfigurationCleanupFailure(Status::Error(
                Err::REGISTER_WRITE_FAILED,
                "Recovery Control 1 verification failed",
                registerMismatchDetail(
                    _job.recoveryControl1Target, observed)));
          }
        }
        if (!_job.recoveryPmuVerified ||
            !_job.recoveryControl1Verified) {
          _job.configurationReport.finalState =
              ConfigurationFinalState::UNKNOWN;
          _persistentAccessStateUnproven = true;
          return finishJob(Status::Error(
              Err::CONFIGURATION_CLEANUP_FAILED,
              "Persistent access recovery could not be proven"));
        }
        _job.configurationReport.finalState =
            ConfigurationFinalState::REQUESTED_VERIFIED;
        _persistentAccessStateUnproven = false;
        if (_job.backupActivationRequired) {
          _job.state = JobState::RECOVERY_WAIT_ACTIVATION;
          return configurationInProgress;
        }
        return finishJob(!_job.configurationReport.cleanupStatus.ok()
            ? _job.configurationReport.cleanupStatus
            : _job.configurationReport.operationStatus);
      }
      case JobState::RECOVERY_WAIT_ACTIVATION:
        if (!hasDeadlinePassed(
                currentNowMs, _job.backupActivationNotBeforeMs)) {
          return configurationInProgress;
        }
        _persistentAccessStateUnproven = false;
        return finishJob(!_job.configurationReport.cleanupStatus.ok()
            ? _job.configurationReport.cleanupStatus
            : _job.configurationReport.operationStatus);
      case JobState::PERSISTENT: {
        bool callbackUsed = false;
        st = processPersistentJob(_job.persistent, currentNowMs, callbackUsed);
        if (callbackUsed) ++instructionsUsed;
        if (_job.persistent.deadlineActive &&
            hasDeadlinePassed(currentNowMs, _job.persistent.deadlineMs)) {
          if (_job.persistent.cleanupRequired) {
            if (_job.persistent.cleanupStatus.ok()) {
              _job.persistent.cleanupStatus = st.ok() || st.inProgress()
                  ? Status::Error(
                        Err::TIMEOUT,
                        "Persistent callback crossed deadline before cleanup proof")
                  : st;
            }
            st = Status::Error(
                Err::EEPROM_CLEANUP_FAILED,
                "Persistent callback crossed deadline before cleanup proof");
            _persistentAccessStateUnproven = true;
          } else if (st.ok() || st.inProgress()) {
            st = Status::Error(
                Err::TIMEOUT, "Persistent callback crossed deadline");
            if (_job.persistent.operationStatus.ok()) {
              _job.persistent.operationStatus = st;
            }
          }
          exposePersistentEvidence(_job.persistent);
          return finishJob(st);
        }
        if (st.inProgress()) {
          if (!callbackUsed) {
            return st;
          }
          break;
        }
        return finishJob(st);
      }
      case JobState::IDLE:
      default:
        st = Status::Error(
            Err::INTERNAL_STATE_ERROR, "Impossible cooperative job state",
            static_cast<int32_t>(_job.state));
        if (_job.activeKind == JobKind::PERSISTENT_ACCESS_RECOVERY) {
          rememberConfigurationOperationFailure(st);
          _job.configurationReport.finalState =
              _job.configurationReport.mutationAttempted
                  ? ConfigurationFinalState::UNKNOWN
                  : ConfigurationFinalState::UNCHANGED;
          if (_job.configurationReport.mutationAttempted) {
            rememberConfigurationCleanupFailure(st);
            _persistentAccessStateUnproven = true;
            return finishJob(Status::Error(
                Err::CONFIGURATION_CLEANUP_FAILED,
                "Impossible persistent-access recovery state"));
          }
          return finishJob(_job.configurationReport.operationStatus);
        }
        if (isConfigurationKind(_job.activeKind)) {
          const bool cleanupAlreadyEntered =
              !_job.configurationReport.operationStatus.ok() ||
              _job.configurationCleanupWriteAttempted;
          if (!_job.configurationReport.mutationAttempted) {
            rememberConfigurationOperationFailure(st);
            _job.configurationReport.finalState =
                ConfigurationFinalState::UNCHANGED;
            return finishJob(_job.configurationReport.operationStatus);
          }
          if (_job.activeKind == JobKind::SET_BACKUP_SWITCH_MODE &&
              _job.configurationReport.finalState ==
                  ConfigurationFinalState::REQUESTED_VERIFIED) {
            rememberConfigurationOperationFailure(st);
            return finishJob(_job.configurationReport.operationStatus);
          }
          if (cleanupAlreadyEntered) {
            rememberConfigurationCleanupFailure(st);
            return finishConfigurationCleanup(false);
          }
          rememberConfigurationOperationFailure(st);
          _job.state = configurationRecoveryState(_job.activeKind);
          return configurationInProgress;
        }
        return finishJob(st);
    }
  }

  return isOrdinaryJobBusy()
      ? Status::Error(Err::IN_PROGRESS, "Job in progress")
      : _job.lastStatus;
}

Status RV3032::finishJob(const Status& status) {
  _job.lastStatus = status;
  _job.completedKind = _job.activeKind;
  _job.activeKind = JobKind::NONE;
  _job.state = JobState::IDLE;
  return _job.lastStatus;
}

bool RV3032::workIdle() const {
  return !isJobBusy() && !isEepromBusy();
}

void RV3032::exposePersistentEvidence(PersistentOp& op) {
  op.readResult.operationStatus = op.operationStatus;
  op.readResult.cleanupStatus = op.cleanupStatus;
  op.writeReport.operationStatus = op.operationStatus;
  op.writeReport.cleanupStatus = op.cleanupStatus;
}

uint32_t RV3032::twoTransferJobMinimumTimeoutMs() const {
  if (_config.nowMs != nullptr) {
    return 2U;
  }
  const uint32_t fullTransferBound =
      TWO_TRANSFER_JOB_CALLBACK_CAP * _config.i2cTimeoutMs;
  const uint32_t twoDispatchMinimum = _config.i2cTimeoutMs + 2U;
  return fullTransferBound > twoDispatchMinimum
      ? fullTransferBound : twoDispatchMinimum;
}

Status RV3032::updateRegisterSingle(
    uint8_t reg, uint8_t implementedMask, uint8_t clearMask, uint8_t setMask,
    const QuiescenceGuard& quiescenceGuard,
    bool enforceBackupChargePolicy, BackupChargePolicy chargePolicy) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if ((clearMask & ~implementedMask) != 0 ||
      (setMask & ~implementedMask) != 0) {
    return Status::Error(Err::INVALID_PARAM, "Register mutation touches reserved bits");
  }
  if (chargePolicy != BackupChargePolicy::REQUIRE_CHARGER_OFF &&
      chargePolicy != BackupChargePolicy::ALLOW_BACKUP_CHARGING) {
    return Status::Error(Err::INVALID_PARAM,
                         "Backup charge policy out of range");
  }
  const bool persist =
      _config.enableEepromWrites && reg >= cmd::REG_ACTIVE_PMU &&
      reg <= cmd::REG_ACTIVE_TREFERENCE1;
  if (persist && _persistentAccessStateUnproven) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Persistent access state requires recovery");
  }
  if (isJobBusy() || (!persist && _eeprom.queueCount > 0)) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::REGISTER_UPDATE;
  _job.registerUpdateReg = reg;
  _job.registerUpdateImplementedMask = implementedMask;
  _job.registerUpdateClearMask = clearMask;
  _job.registerUpdateSetMask = setMask;
  _job.enforceBackupChargePolicy = enforceBackupChargePolicy;
  _job.backupChargePolicy = chargePolicy;
  _job.persistRegisterUpdate = persist;
  _job.quiescenceGuard = quiescenceGuard;
  _job.quiescenceNextState = JobState::REGISTER_UPDATE_READ;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS, "Control update in progress");
  _job.state = quiescenceGuard.forbiddenMask == 0
      ? JobState::REGISTER_UPDATE_READ
      : JobState::REGISTER_UPDATE_READ_QUIESCENCE;
  return _job.lastStatus;
}

Status RV3032::updateRegisterBit(
    uint8_t reg, uint8_t implementedMask, uint8_t bitMask, bool enabled,
    const QuiescenceGuard& quiescenceGuard) {
  return updateRegisterSingle(reg, implementedMask, bitMask,
                              enabled ? bitMask : 0, quiescenceGuard);
}

Status RV3032::readRegisterBit(
    uint8_t reg, uint8_t bitMask, bool& value) {
  uint8_t registerValue = 0;
  const Status status = readRegs(reg, &registerValue, 1);
  if (status.ok()) {
    value = (registerValue & bitMask) != 0;
  }
  return status;
}

Status RV3032::startTempLsbFlagClear(uint8_t targetMask) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (targetMask != cmd::EEPROM_EEF_MASK &&
      targetMask != cmd::TEMP_CLKF_MASK &&
      targetMask != cmd::TEMP_BSF_MASK) {
    return Status::Error(Err::INVALID_PARAM,
                         "TEMP_LSB clear target is invalid");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::TEMP_LSB_FLAG_CLEAR;
  _job.state = JobState::TEMP_LSB_CLEAR_READ;
  _job.tempLsbClearMask = targetMask;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS,
                                  "TEMP_LSB flag clear in progress");
  return _job.lastStatus;
}

Status RV3032::updateRegisterBlock(uint8_t reg, uint8_t length,
                                   const uint8_t* implementedMasks,
                                   const uint8_t* clearMasks,
                                   const uint8_t* setMasks,
                                   const QuiescenceGuard& quiescenceGuard) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (length == 0 || length > 8 || implementedMasks == nullptr ||
      clearMasks == nullptr || setMasks == nullptr) {
    return Status::Error(Err::INVALID_PARAM, "Invalid register-block mutation");
  }
  for (uint8_t i = 0; i < length; ++i) {
    if ((clearMasks[i] & ~implementedMasks[i]) != 0 ||
        (setMasks[i] & ~implementedMasks[i]) != 0) {
      return Status::Error(Err::INVALID_PARAM,
                           "Register-block mutation touches reserved bits");
    }
  }
  const bool persist =
      _config.enableEepromWrites && reg >= cmd::REG_ACTIVE_PMU &&
      static_cast<uint16_t>(reg) + length - 1U <=
          cmd::REG_ACTIVE_TREFERENCE1;
  if (persist && _persistentAccessStateUnproven) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Persistent access state requires recovery");
  }
  if (isJobBusy() || (!persist && _eeprom.queueCount > 0)) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::REGISTER_UPDATE;
  _job.registerBlockReg = reg;
  _job.registerBlockLen = length;
  std::memcpy(_job.registerBlockImplemented, implementedMasks, length);
  std::memcpy(_job.registerBlockClear, clearMasks, length);
  std::memcpy(_job.registerBlockSet, setMasks, length);
  _job.persistRegisterUpdate = persist;
  _job.quiescenceGuard = quiescenceGuard;
  _job.quiescenceNextState = JobState::REGISTER_BLOCK_UPDATE_READ;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS,
                                  "Control block update in progress");
  _job.state = quiescenceGuard.forbiddenMask == 0
      ? JobState::REGISTER_BLOCK_UPDATE_READ
      : JobState::REGISTER_UPDATE_READ_QUIESCENCE;
  return _job.lastStatus;
}

Status RV3032::startReadTimeSnapshotJob(uint32_t nowMs,
                                        uint32_t operationTimeoutMs) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  const uint32_t minimumTimeoutMs = twoTransferJobMinimumTimeoutMs();
  if (operationTimeoutMs < minimumTimeoutMs || operationTimeoutMs > 1000) {
    return Status::Error(Err::INVALID_PARAM,
                         "Read-time timeout is not executable",
                         static_cast<int32_t>(minimumTimeoutMs));
  }
  _job = JobOp{};
  _job.activeKind = JobKind::READ_TIME_SNAPSHOT;
  _job.deadlineMs = nowMs + operationTimeoutMs;
  _job.deadlineActive = true;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS, "Job in progress");
  _job.state = JobState::READ_TIME_STATUS;
  return _job.lastStatus;
}

Status RV3032::getReadTimeSnapshotJobResult(TimeSnapshot& out) const {
  if (_job.activeKind == JobKind::READ_TIME_SNAPSHOT) {
    return Status::Error(Err::IN_PROGRESS, "Read-time job in progress");
  }
  if (_job.completedKind != JobKind::READ_TIME_SNAPSHOT) {
    return Status::Error(Err::JOB_RESULT_UNAVAILABLE, "Read-time result unavailable");
  }
  out = _job.timeSnapshot;
  return _job.lastStatus;
}

Status RV3032::startSetTimeAndClearInvalidFlagsVerifiedJob(
    const DateTime& value, uint32_t nowMs, uint32_t operationTimeoutMs) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  if (!isValidDateTime(value)) {
    return Status::Error(Err::INVALID_DATETIME, "Invalid date/time");
  }
  uint32_t minimumTimeoutMs = MIN_SET_TIME_OPERATION_BUDGET_MS + 2U;
  if (_config.nowMs == nullptr) {
    const uint32_t fullTransferBound =
        VERIFIED_SET_JOB_CALLBACK_CAP * _config.i2cTimeoutMs;
    const uint32_t statusWriteAdmissionBound =
        MIN_SET_TIME_OPERATION_BUDGET_MS +
        VERIFIED_SET_STATUS_WRITE_PREFIX_CAP * _config.i2cTimeoutMs + 2U;
    minimumTimeoutMs = fullTransferBound > statusWriteAdmissionBound
        ? fullTransferBound : statusWriteAdmissionBound;
  }
  if (operationTimeoutMs < minimumTimeoutMs || operationTimeoutMs > 1000) {
    return Status::Error(Err::INVALID_PARAM,
                         "Verified-set timeout is not executable",
                         static_cast<int32_t>(minimumTimeoutMs));
  }

  _job = JobOp{};
  _job.activeKind = JobKind::SET_TIME_VERIFIED;
  _job.deadlineMs = nowMs + operationTimeoutMs;
  _job.mutationCutoffMs = nowMs +
      (operationTimeoutMs - MIN_SET_TIME_OPERATION_BUDGET_MS);
  _job.deadlineActive = true;
  _job.mutationCutoffActive = true;
  _job.verifiedSet.requested = value;
  _job.calendarBuf[0] = binToBcd(value.second);
  _job.calendarBuf[1] = binToBcd(value.minute);
  _job.calendarBuf[2] = binToBcd(value.hour);
  _job.calendarBuf[3] = value.weekday;
  _job.calendarBuf[4] = binToBcd(value.day);
  _job.calendarBuf[5] = binToBcd(value.month);
  _job.calendarBuf[6] = binToBcd(static_cast<uint8_t>(value.year - 2000));
  _job.lastStatus = Status::Error(Err::IN_PROGRESS, "Job in progress");
  _job.state = JobState::SET_TIME_READ_STATUS_BEFORE;
  return _job.lastStatus;
}

Status RV3032::getSetTimeAndClearInvalidFlagsVerifiedJobResult(
    VerifiedTimeSetReport& out) const {
  if (_job.activeKind == JobKind::SET_TIME_VERIFIED) {
    return Status::Error(Err::IN_PROGRESS, "Verified-set job in progress");
  }
  if (_job.completedKind != JobKind::SET_TIME_VERIFIED) {
    return Status::Error(Err::JOB_RESULT_UNAVAILABLE, "Verified-set result unavailable");
  }
  out = _job.verifiedSet;
  return _job.lastStatus;
}

Status RV3032::startPersistentReadJob(uint8_t address, uint8_t length,
                                      uint32_t nowMs, uint32_t timeoutMs) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  if (_persistentAccessStateUnproven) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Persistent access state requires recovery");
  }
  const uint32_t cleanupReserveMs =
      persistentCleanupReserveMs(_config.i2cTimeoutMs);
  const uint32_t minimumTimeoutMs =
      cleanupReserveMs + persistentForwardMinimumMs(
          _config.i2cTimeoutMs, false, _config.nowMs != nullptr);
  if (length == 0 || length > USER_EEPROM_JOB_MAX_BYTES ||
      !validPersistentSpan(address, length) ||
      timeoutMs < minimumTimeoutMs || timeoutMs > 10000) {
    return Status::Error(Err::INVALID_PARAM, "Invalid persistent-read bounds");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::PERSISTENT_READ;
  _job.state = JobState::PERSISTENT;
  _job.persistent.state = EepromState::READ_CONTROL1;
  _job.persistent.address = address;
  _job.persistent.length = length;
  _job.persistent.deadlineMs = nowMs + timeoutMs;
  _job.persistent.mutationCutoffMs = nowMs + (timeoutMs - cleanupReserveMs);
  _job.persistent.deadlineActive = true;
  _job.persistent.mutationCutoffActive = true;
  _job.persistent.readResult.eepromAddress = address;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS, "Persistent read in progress");
  return _job.lastStatus;
}

Status RV3032::startReadConfigurationEepromJob(
    ConfigurationEepromRegister reg, uint32_t nowMs, uint32_t operationTimeoutMs) {
  const uint8_t address = static_cast<uint8_t>(reg);
  if (address < cmd::CONFIG_EEPROM_START ||
      address > cmd::REG_ACTIVE_TREFERENCE1) {
    return Status::Error(Err::INVALID_PARAM, "Unsupported configuration EEPROM address");
  }
  return startPersistentReadJob(address, 1, nowMs, operationTimeoutMs);
}

Status RV3032::startReadUserEepromJob(uint8_t offset, uint8_t length,
                                      uint32_t nowMs,
                                      uint32_t operationTimeoutMs) {
  if (offset >= USER_EEPROM_SIZE || length == 0 ||
      length > USER_EEPROM_JOB_MAX_BYTES ||
      length > static_cast<uint8_t>(USER_EEPROM_SIZE - offset)) {
    return Status::Error(Err::INVALID_PARAM, "User EEPROM read out of range");
  }
  return startPersistentReadJob(static_cast<uint8_t>(cmd::USER_EEPROM_START + offset),
                                length, nowMs, operationTimeoutMs);
}

Status RV3032::startWriteUserEepromJob(uint8_t offset, const uint8_t* data,
                                       uint8_t length, uint32_t nowMs,
                                       uint32_t operationTimeoutMs) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  if (!_config.enableEepromWrites) {
    return Status::Error(Err::INVALID_CONFIG, "Generic EEPROM writes are disabled");
  }
  if (_persistentAccessStateUnproven) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Persistent access state requires recovery");
  }
  const uint32_t cleanupReserveMs = persistentPostWriteReserveMs(
      _config.i2cTimeoutMs, _config.eepromTimeoutMs);
  const uint32_t minimumTimeoutMs =
      cleanupReserveMs + persistentForwardMinimumMs(
          _config.i2cTimeoutMs, true, _config.nowMs != nullptr);
  if (data == nullptr || offset >= USER_EEPROM_SIZE || length == 0 ||
      length > USER_EEPROM_JOB_MAX_BYTES ||
      length > static_cast<uint8_t>(USER_EEPROM_SIZE - offset) ||
      operationTimeoutMs < minimumTimeoutMs || operationTimeoutMs > 10000) {
    return Status::Error(Err::INVALID_PARAM, "User EEPROM write out of range");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::USER_EEPROM_WRITE;
  _job.state = JobState::PERSISTENT;
  _job.persistent.state = EepromState::READ_CONTROL1;
  _job.persistent.address = static_cast<uint8_t>(cmd::USER_EEPROM_START + offset);
  _job.persistent.length = length;
  _job.persistent.writeMode = true;
  _job.persistent.deadlineMs = nowMs + operationTimeoutMs;
  _job.persistent.mutationCutoffMs = nowMs +
      (operationTimeoutMs - cleanupReserveMs);
  _job.persistent.deadlineActive = true;
  _job.persistent.mutationCutoffActive = true;
  std::memcpy(_job.persistent.data, data, length);
  _job.persistent.writeReport.offset = offset;
  _job.persistent.writeReport.requestedLength = length;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS, "User EEPROM write in progress");
  return _job.lastStatus;
}

Status RV3032::getPersistentReadJobResult(PersistentReadResult& out) const {
  if (_job.activeKind == JobKind::PERSISTENT_READ) {
    return Status::Error(Err::IN_PROGRESS, "Persistent-read job in progress");
  }
  if (_job.completedKind != JobKind::PERSISTENT_READ) {
    return Status::Error(Err::JOB_RESULT_UNAVAILABLE, "Persistent-read result unavailable");
  }
  out = _job.persistent.readResult;
  return _job.lastStatus;
}

Status RV3032::getUserEepromWriteJobResult(UserEepromWriteReport& out) const {
  if (_job.activeKind == JobKind::USER_EEPROM_WRITE) {
    return Status::Error(Err::IN_PROGRESS, "User EEPROM write in progress");
  }
  if (_job.completedKind != JobKind::USER_EEPROM_WRITE) {
    return Status::Error(Err::JOB_RESULT_UNAVAILABLE, "User EEPROM write result unavailable");
  }
  out = _job.persistent.writeReport;
  return _job.lastStatus;
}

Status RV3032::startPersistentAccessStateRecoveryJob(
    uint8_t desiredC0, uint32_t nowMs, uint32_t operationTimeoutMs,
    BackupChargePolicy chargePolicy) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  if ((desiredC0 & ~cmd::PMU_IMPLEMENTED_MASK) != 0) {
    return Status::Error(Err::INVALID_PARAM,
                         "Recovery PMU value touches reserved bits");
  }
  if (chargePolicy != BackupChargePolicy::REQUIRE_CHARGER_OFF &&
      chargePolicy != BackupChargePolicy::ALLOW_BACKUP_CHARGING) {
    return Status::Error(Err::INVALID_PARAM,
                         "Backup charge policy out of range");
  }
  const uint8_t bsm = static_cast<uint8_t>(desiredC0 & cmd::PMU_BSM_MASK);
  const bool enablesBackup =
      bsm == cmd::PMU_BSM_DIRECT || bsm == cmd::PMU_BSM_LEVEL;
  if (enablesBackup && (desiredC0 & cmd::PMU_TCM_MASK) != 0 &&
      chargePolicy == BackupChargePolicy::REQUIRE_CHARGER_OFF) {
    return Status::Error(
        Err::INVALID_PARAM,
        "Clear TCM or explicitly permit backup charging", desiredC0);
  }
  const uint32_t activationMs =
      bsm == cmd::PMU_BSM_LEVEL ? BACKUP_ACTIVATION_LEVEL_MS
      : bsm == cmd::PMU_BSM_DIRECT ? BACKUP_ACTIVATION_DIRECT_MS
      : 0U;
  const uint32_t minimumTimeoutMs = _config.eepromTimeoutMs +
      5U * _config.i2cTimeoutMs + activationMs + 1U;
  if (operationTimeoutMs < minimumTimeoutMs || operationTimeoutMs > 2000U) {
    return Status::Error(
        Err::INVALID_PARAM, "Recovery timeout is not executable",
        static_cast<int32_t>(minimumTimeoutMs));
  }

  _job = JobOp{};
  _job.activeKind = JobKind::PERSISTENT_ACCESS_RECOVERY;
  _job.state = JobState::RECOVERY_WAIT_READY;
  _job.backupTargetPmu = desiredC0;
  _job.backupActivationRequired = activationMs != 0;
  _job.deadlineMs = nowMs + operationTimeoutMs;
  _job.mutationCutoffMs = nowMs +
      (operationTimeoutMs - (3U * _config.i2cTimeoutMs +
                             activationMs));
  _job.deadlineActive = true;
  _job.mutationCutoffActive = true;
  _job.recoveryReadyDeadlineMs = nowMs + _config.eepromTimeoutMs;
  _job.lastStatus = Status::Error(
      Err::IN_PROGRESS, "Persistent access recovery in progress");
  return _job.lastStatus;
}

Status RV3032::getPersistentAccessStateRecoveryJobResult(
    ConfigurationJobReport& out) const {
  return getConfigurationJobResult(
      JobKind::PERSISTENT_ACCESS_RECOVERY,
      "Persistent access recovery in progress",
      "Persistent access recovery result unavailable", out);
}

Status RV3032::getSettings(SettingsSnapshot& out) const {
  out.initialized = _initialized;
  out.state = _driverState;
  out.i2cAddress = _config.i2cAddress;
  out.i2cTimeoutMs = _config.i2cTimeoutMs;
  out.primaryCellI2cTimeoutMs = _config.primaryCellI2cTimeoutMs;
  out.offlineThreshold = _config.offlineThreshold;
  out.hasNowMsHook = (_config.nowMs != nullptr);
  out.hasWaitMsHook = (_config.waitMs != nullptr);

  out.enableEepromWrites = _config.enableEepromWrites;
  out.eepromTimeoutMs = _config.eepromTimeoutMs;
  out.eepromBusy = isEepromBusy();
  out.persistentAccessStateUnproven = _persistentAccessStateUnproven;
  out.eepromLastStatus = eepromTerminalStatus();
  out.eepromOperationStatus = _eepromOperationStatus;
  out.eepromCleanupStatus = _eepromCleanupStatus;
  out.eepromWriteCount = _eepromWriteCount;
  out.eepromWriteFailures = _eepromWriteFailures;
  out.eepromQueueDepth = _eeprom.queueCount;
  out.jobBusy = isJobBusy();
  out.primaryCellEnsureAttempted = _primaryCellEnsureAttempted;
  out.lastOkMs = _lastOkMs;
  out.lastErrorMs = _lastErrorMs;
  out.lastError = _lastError;
  out.consecutiveFailures = _consecutiveFailures;
  out.totalFailures = _totalFailures;
  out.totalSuccess = _totalSuccess;
  return Status::Ok();
}

// ===== Driver State and Health =====

Status RV3032::probe() {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!_config.i2cWriteRead) {
    return Status::Error(Err::INVALID_CONFIG, "I2C callbacks not configured");
  }
  // Read the Status register to prove address response/communication for this
  // transaction. An ACK/read cannot prove the responding silicon's identity.
  // Uses raw I2C (no health tracking) - this is a diagnostic-only function.
  // The status register value is not used; we only check if I2C succeeds.
  uint8_t statusReg = 0;
  Status st = _readRegisterRaw(cmd::REG_STATUS, statusReg);
  (void)statusReg;

  // Do NOT call _updateHealth() - probe is diagnostic only
  return mapPresenceError(st);
}

Status RV3032::recover() {
  // Precondition: must be initialized to recover
  if (!_initialized) {
    // No health tracking for precondition errors
    return Status::Error(Err::NOT_INITIALIZED, "begin() not called");
  }

  uint8_t statusReg = 0;
  const uint8_t reg = cmd::REG_STATUS;
  Status st = _i2cWriteReadPresenceTracked(&reg, 1, &statusReg, 1);
  (void)statusReg;
  return st;
}

// ===== I2C Transport Wrappers =====

Status RV3032::normalizeTransportResult(const Status& status) {
  switch (status.code) {
    case Err::OK:
    case Err::I2C_ERROR:
    case Err::I2C_NACK_ADDR:
    case Err::I2C_NACK_DATA:
    case Err::I2C_TIMEOUT:
    case Err::I2C_BUS:
      return status;
    default:
      return Status::Error(
          Err::TRANSPORT_CONTRACT_VIOLATION,
          "Transport callback returned invalid status",
          static_cast<int32_t>(status.code));
  }
}

RV3032::RawTransferResult RV3032::_i2cWriteReadRaw(
    const uint8_t* txBuf, size_t txLen, uint8_t* rxBuf, size_t rxLen) {
  return _i2cWriteReadRaw(txBuf, txLen, rxBuf, rxLen,
                          _config.i2cTimeoutMs);
}

RV3032::RawTransferResult RV3032::_i2cWriteReadRaw(
    const uint8_t* txBuf, size_t txLen, uint8_t* rxBuf, size_t rxLen,
    uint32_t timeoutMs) {
  RawTransferResult result{};
  if (!_config.i2cWriteRead) {
    result.status = Status::Error(Err::INVALID_CONFIG, "I2C read callback null");
    return result;
  }
  if ((txLen > 0 && txBuf == nullptr) || rxBuf == nullptr || rxLen == 0 ||
      timeoutMs == 0) {
    result.status = Status::Error(Err::INVALID_PARAM, "Invalid I2C read buffers");
    return result;
  }
  result.callbackInvoked = true;
  result.status = normalizeTransportResult(
      _config.i2cWriteRead(_config.i2cAddress, txBuf, txLen, rxBuf, rxLen,
                           timeoutMs, _config.i2cUser));
  return result;
}

RV3032::RawTransferResult RV3032::_i2cWriteRaw(
    const uint8_t* buf, size_t len) {
  return _i2cWriteRaw(buf, len, _config.i2cTimeoutMs);
}

RV3032::RawTransferResult RV3032::_i2cWriteRaw(
    const uint8_t* buf, size_t len, uint32_t timeoutMs) {
  RawTransferResult result{};
  if (!_config.i2cWrite) {
    result.status = Status::Error(Err::INVALID_CONFIG, "I2C write callback null");
    return result;
  }
  if (!buf || len == 0 || timeoutMs == 0) {
    result.status = Status::Error(Err::INVALID_PARAM, "Invalid I2C write buffer");
    return result;
  }
  result.callbackInvoked = true;
  result.status = normalizeTransportResult(
      _config.i2cWrite(_config.i2cAddress, buf, len,
                       timeoutMs, _config.i2cUser));
  return result;
}

Status RV3032::_i2cWriteReadTracked(const uint8_t* txBuf, size_t txLen, uint8_t* rxBuf, size_t rxLen) {
  const RawTransferResult result = _i2cWriteReadRaw(txBuf, txLen, rxBuf, rxLen);
  return result.callbackInvoked ? _updateHealth(result.status) : result.status;
}

Status RV3032::_i2cWriteTracked(const uint8_t* buf, size_t len) {
  const RawTransferResult result = _i2cWriteRaw(buf, len);
  return result.callbackInvoked ? _updateHealth(result.status) : result.status;
}

Status RV3032::_i2cWriteReadTrackedTimeout(const uint8_t* txBuf, size_t txLen,
                                            uint8_t* rxBuf, size_t rxLen,
                                            uint32_t timeoutMs) {
  const RawTransferResult result =
      _i2cWriteReadRaw(txBuf, txLen, rxBuf, rxLen, timeoutMs);
  return result.callbackInvoked ? _updateHealth(result.status) : result.status;
}

Status RV3032::_i2cWriteTrackedTimeout(const uint8_t* buf, size_t len,
                                       uint32_t timeoutMs) {
  const RawTransferResult result = _i2cWriteRaw(buf, len, timeoutMs);
  return result.callbackInvoked ? _updateHealth(result.status) : result.status;
}

Status RV3032::_i2cWriteReadPresenceTracked(
    const uint8_t* tx, size_t txLen, uint8_t* rx, size_t rxLen) {
  const RawTransferResult result = _i2cWriteReadRaw(tx, txLen, rx, rxLen);
  const Status mapped = mapPresenceError(result.status);
  return result.callbackInvoked ? _updateHealth(mapped) : mapped;
}

RV3032::TimedTransferResult RV3032::_i2cWriteReadTrackedBefore(
    const uint8_t* txBuf, size_t txLen, uint8_t* rxBuf, size_t rxLen,
    uint32_t& nowMs, uint32_t deadlineMs) {
  TimedTransferResult result{};
  uint32_t callbackStartedAt = 0;
  uint32_t timeoutMs = 0;
  result.status = prepareTrackedTransferBefore(
      nowMs, deadlineMs, callbackStartedAt, timeoutMs);
  if (!result.status.ok()) {
    result.completedAtMs = nowMs;
    return result;
  }

  const RawTransferResult raw =
      _i2cWriteReadRaw(txBuf, txLen, rxBuf, rxLen, timeoutMs);
  return finishTrackedTransferBefore(
      raw, callbackStartedAt, timeoutMs, nowMs, deadlineMs);
}

RV3032::TimedTransferResult RV3032::_i2cWriteTrackedBefore(
    const uint8_t* buf, size_t len,
    uint32_t& nowMs, uint32_t deadlineMs) {
  TimedTransferResult result{};
  uint32_t callbackStartedAt = 0;
  uint32_t timeoutMs = 0;
  result.status = prepareTrackedTransferBefore(
      nowMs, deadlineMs, callbackStartedAt, timeoutMs);
  if (!result.status.ok()) {
    result.completedAtMs = nowMs;
    return result;
  }

  const RawTransferResult raw = _i2cWriteRaw(buf, len, timeoutMs);
  return finishTrackedTransferBefore(
      raw, callbackStartedAt, timeoutMs, nowMs, deadlineMs);
}

Status RV3032::prepareTrackedTransferBefore(
    uint32_t& nowMs, uint32_t deadlineMs,
    uint32_t& callbackStartedAt, uint32_t& timeoutMs) {
  callbackStartedAt = nowMs;
  if (_config.nowMs != nullptr) {
    callbackStartedAt = _nowMs();
    if (static_cast<int32_t>(callbackStartedAt - nowMs) > 0) {
      nowMs = callbackStartedAt;
    }
  }

  uint32_t remainingMs = 0;
  if (!remainingBefore(nowMs, deadlineMs, remainingMs) || remainingMs <= 1U) {
    return Status::Error(
        Err::TIMEOUT, "Operation deadline reached before transport callback");
  }
  timeoutMs =
      _config.i2cTimeoutMs < (remainingMs - 1U)
          ? _config.i2cTimeoutMs
          : (remainingMs - 1U);
  return Status::Ok();
}

RV3032::TimedTransferResult RV3032::finishTrackedTransferBefore(
    const RawTransferResult& raw, uint32_t callbackStartedAt,
    uint32_t timeoutMs, uint32_t& nowMs, uint32_t deadlineMs) {
  TimedTransferResult result{};
  result.callbackInvoked = raw.callbackInvoked;
  result.callbackStatus = raw.callbackInvoked ? raw.status : Status::Ok();

  if (raw.callbackInvoked) {
    if (_config.nowMs != nullptr) {
      const uint32_t observed = _nowMs();
      result.callbackTimeoutViolated =
          static_cast<uint32_t>(observed - callbackStartedAt) > timeoutMs;
      if (static_cast<int32_t>(observed - nowMs) > 0) nowMs = observed;
    } else {
      nowMs += timeoutMs;
    }
  }
  result.completedAtMs = nowMs;
  uint32_t ignored = 0;
  result.deadlineCrossed = !remainingBefore(nowMs, deadlineMs, ignored);

  Status healthStatus = raw.status;
  if (raw.callbackInvoked && result.callbackTimeoutViolated &&
      raw.status.code != Err::TRANSPORT_CONTRACT_VIOLATION) {
    healthStatus = Status::Error(Err::I2C_TIMEOUT,
                                 "Transport callback exceeded timeout");
  }
  if (raw.callbackInvoked) (void)_updateHealth(healthStatus);

  if (!raw.callbackInvoked) {
    result.status = raw.status;
  } else if (raw.status.code == Err::TRANSPORT_CONTRACT_VIOLATION) {
    result.status = raw.status;
  } else if (result.callbackTimeoutViolated) {
    result.status = healthStatus;
  } else if (!raw.status.ok()) {
    result.status = raw.status;
  } else if (result.deadlineCrossed) {
    result.status = Status::Error(
        Err::TIMEOUT, "Transport callback crossed operation deadline",
        static_cast<int32_t>(result.callbackStatus.code));
  } else {
    result.status = Status::Ok();
  }
  return result;
}

Status RV3032::_readRegisterRaw(uint8_t reg, uint8_t& value) {
  if (!isKnownRegisterAddress(reg)) {
    return Status::Error(Err::INVALID_PARAM, "Register address out of range");
  }
  uint8_t tx = reg;
  return _i2cWriteReadRaw(&tx, 1, &value, 1).status;
}

Status RV3032::_updateHealth(const Status& st) {
  if (!_initialized || st.inProgress()) {
    return st;
  }

  bool isSuccess = st.ok();

  if (isSuccess) {
    // Success path
    _lastOkMs = _nowMs();
    _consecutiveFailures = 0;
    ++_totalSuccess;

    _driverState = DriverState::READY;
  } else {
    // Failure path
    _lastError = st;
    _lastErrorMs = _nowMs();
    if (_consecutiveFailures < 0xFFu) {
      ++_consecutiveFailures;
    }
    ++_totalFailures;

    // Transition READY -> DEGRADED on first failure.
    if (_consecutiveFailures == 1 && _driverState == DriverState::READY) {
      _driverState = DriverState::DEGRADED;
    }

    // Transition DEGRADED -> OFFLINE when threshold reached.
    if (_consecutiveFailures >= _config.offlineThreshold) {
      _driverState = DriverState::OFFLINE;
    }
  }

  return st;
}

uint32_t RV3032::_nowMs() const {
  if (_config.nowMs != nullptr) {
    return _config.nowMs(_config.timeUser);
  }
  return 0;
}

void RV3032::_resetRuntimeState() {
  // Discarding a saved restoration snapshot cannot prove that the chip left
  // persistent-access mode. Preserve both terminal and still-active evidence.
  _persistentAccessStateUnproven = _persistentAccessStateUnproven ||
      _job.persistent.cleanupRequired || _eeprom.persistent.cleanupRequired ||
      (_job.activeKind == JobKind::PERSISTENT_ACCESS_RECOVERY &&
       _job.configurationReport.mutationAttempted &&
       !(_job.recoveryPmuVerified && _job.recoveryControl1Verified));
  _config = Config{};
  _initialized = false;
  _driverState = DriverState::UNINIT;
  _eeprom = EepromOp{};
  _job = JobOp{};
  _eepromOperationStatus = Status::Ok();
  _eepromCleanupStatus = Status::Ok();
  _eepromWriteCount = 0;
  _eepromWriteFailures = 0;
  _primaryCellEnsureAttempted = false;
  _lastOkMs = 0;
  _lastError = Status::Ok();
  _lastErrorMs = 0;
  _consecutiveFailures = 0;
  _totalFailures = 0;
  _totalSuccess = 0;
}

// ===== Time/Date Operations =====

Status RV3032::readTime(DateTime& out) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t buf[7] = {0};
  Status st = readRegs(cmd::REG_SECONDS, buf, sizeof(buf));
  if (!st.ok()) {
    return st;  // readRegs() uses tracked I2C, so health state is already updated
  }

  if (!decodeCalendar(buf, out)) {
    return Status::Error(Err::INVALID_DATETIME, "RTC returned invalid calendar encoding");
  }

  return Status::Ok();
}

Status RV3032::readHundredths(uint8_t& hundredths) {
  uint8_t raw = 0;
  Status st = readRegs(cmd::REG_100TH_SECONDS, &raw, 1);
  if (!st.ok()) {
    return st;
  }
  if (!isValidBcd(raw)) {
    return Status::Error(Err::INVALID_DATETIME,
                         "RTC returned invalid hundredths encoding");
  }
  hundredths = bcdToBin(raw);
  return Status::Ok();
}

Status RV3032::setTime(const DateTime& time) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  if (!isValidDateTime(time)) {
    return Status::Error(Err::INVALID_DATETIME, "Invalid date/time values");
  }

  uint8_t buf[7] = {
    binToBcd(time.second),
    binToBcd(time.minute),
    binToBcd(time.hour),
    time.weekday,
    binToBcd(time.day),
    binToBcd(time.month),
    binToBcd(static_cast<uint8_t>(time.year % 100))
  };

  // Health updated automatically by tracked wrapper
  return writeRegs(cmd::REG_SECONDS, buf, sizeof(buf));
}

Status RV3032::readUnix(uint32_t& out) {
  DateTime dt;
  const Status read = readTime(dt);
  return read.ok() ? dateTimeToUnix(dt, out) : read;
}

Status RV3032::setUnix(uint32_t ts) {
  DateTime dt;
  if (!unixToDateTime(ts, dt).ok()) {
    return Status::Error(Err::INVALID_DATETIME, "Unix timestamp out of range");
  }
  return setTime(dt);
}

// ===== Alarm Operations =====

Status RV3032::setAlarmTime(uint8_t minute, uint8_t hour, uint8_t date) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  if (minute > 59 || hour > 23 || date > 31) {
    return Status::Error(Err::INVALID_PARAM, "Invalid alarm time values");
  }

  const uint8_t implemented[3] = {0xFF, 0xBF, 0xBF};
  const uint8_t clear[3] = {
      0x7F, 0x3F, static_cast<uint8_t>(date == 0 ? 0xBF : 0x3F)};
  const uint8_t set[3] = {binToBcd(minute), binToBcd(hour), binToBcd(date)};
  return updateRegisterBlock(
      cmd::REG_ALARM_MINUTE, 3, implemented, clear, set,
      QuiescenceGuard{cmd::REG_CONTROL2,
                      static_cast<uint8_t>(1u << cmd::CTRL2_AIE_BIT)});
}

Status RV3032::setAlarmMatch(bool matchMinute, bool matchHour, bool matchDate) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  const uint8_t implemented[3] = {0xFF, 0xBF, 0xBF};
  const uint8_t clear[3] = {0x80, 0x80, 0x80};
  const uint8_t set[3] = {
      static_cast<uint8_t>(matchMinute ? 0 : 0x80),
      static_cast<uint8_t>(matchHour ? 0 : 0x80),
      static_cast<uint8_t>(matchDate ? 0 : 0x80)};
  return updateRegisterBlock(
      cmd::REG_ALARM_MINUTE, 3, implemented, clear, set,
      QuiescenceGuard{cmd::REG_CONTROL2,
                      static_cast<uint8_t>(1u << cmd::CTRL2_AIE_BIT)});
}

Status RV3032::getAlarmConfig(AlarmConfig& out) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  // Burst-read all 3 alarm registers (0x08-0x0A)
  uint8_t buf[3] = {0};
  Status st = readRegs(cmd::REG_ALARM_MINUTE, buf, sizeof(buf));
  if (!st.ok()) return st;

  const uint8_t minReg = buf[0];
  const uint8_t hourReg = buf[1];
  const uint8_t dateReg = buf[2];
  if ((hourReg & 0x40u) != 0 || (dateReg & 0x40u) != 0) {
    return Status::Error(Err::INVALID_PARAM, "Alarm registers contain reserved bits");
  }

  out.matchMinute = ((minReg & 0x80) == 0);
  out.matchHour = ((hourReg & 0x80) == 0);
  out.matchDate = ((dateReg & 0x80) == 0);

  const uint8_t minRaw = static_cast<uint8_t>(minReg & 0x7F);
  const uint8_t hourRaw = static_cast<uint8_t>(hourReg & 0x7F);
  const uint8_t dateRaw = static_cast<uint8_t>(dateReg & 0x7F);

  auto decodeAlarmField = [&](uint8_t rawBcd, bool fieldEnabled,
                              uint8_t minValue, uint8_t maxValue,
                              uint8_t disabledFallback,
                              bool allowEnabledZero,
                              uint8_t& outValue) -> Status {
    if (!isValidBcd(rawBcd)) {
      if (fieldEnabled) {
        return Status::Error(Err::INVALID_PARAM, "Alarm registers contain invalid BCD");
      }
      outValue = disabledFallback;
      return Status::Ok();
    }
    const uint8_t value = bcdToBin(rawBcd);
    if (value < minValue || value > maxValue) {
      if (fieldEnabled && allowEnabledZero && value == 0) {
        outValue = 0;
        return Status::Ok();
      }
      if (fieldEnabled) {
        return Status::Error(Err::INVALID_PARAM, "Alarm registers out of range");
      }
      outValue = disabledFallback;
      return Status::Ok();
    }
    outValue = value;
    return Status::Ok();
  };

  Status decode = decodeAlarmField(minRaw, out.matchMinute, 0, 59, 0, false, out.minute);
  if (!decode.ok()) {
    return decode;
  }
  decode = decodeAlarmField(hourRaw, out.matchHour, 0, 23, 0, false, out.hour);
  if (!decode.ok()) {
    return decode;
  }
  // RV-3032-C7 reset state uses AE_D=0 with Date Alarm=00h to keep the alarm
  // function inactive. Report that documented hardware state instead of failing.
  decode = decodeAlarmField(dateRaw, out.matchDate, 1, 31, 0, true, out.date);
  if (!decode.ok()) {
    return decode;
  }

  return Status::Ok();
}

Status RV3032::getAlarmFlag(bool& triggered) {
  return readRegisterBit(
      cmd::REG_STATUS, static_cast<uint8_t>(1u << cmd::STATUS_AF_BIT),
      triggered);
}

Status RV3032::clearAlarmFlag() {
  return clearStatus(static_cast<uint8_t>(1u << cmd::STATUS_AF_BIT));
}

Status RV3032::enableAlarmInterrupt(bool enable) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::CTRL2_AIE_BIT);
  return updateRegisterBit(cmd::REG_CONTROL2, cmd::CONTROL2_IMPLEMENTED_MASK,
                           bit, enable, QuiescenceGuard{});
}

Status RV3032::getAlarmInterruptEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_CONTROL2, static_cast<uint8_t>(1u << cmd::CTRL2_AIE_BIT),
      enabled);
}

// ===== Timer Operations =====

Status RV3032::setTimer(uint16_t ticks, TimerFrequency freq, bool enable) {
  return startSetTimerJob(ticks, freq, enable);
}

Status RV3032::getTimer(uint16_t& ticks, TimerFrequency& freq, bool& enabled) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t values[6] = {};
  Status st = readRegs(cmd::REG_TIMER_LOW, values, sizeof(values));
  if (!st.ok()) return st;

  const uint8_t low = values[0];
  const uint8_t high = values[1];
  const uint8_t control1 = values[5];
  if ((high & 0xF0u) != 0) {
    return Status::Error(Err::INVALID_PARAM,
                         "Timer high register contains reserved bits");
  }

  ticks = static_cast<uint16_t>((static_cast<uint16_t>(high & 0x0F) << 8) | low);
  freq = static_cast<TimerFrequency>(control1 & cmd::CTRL1_TD_MASK);
  enabled = ((control1 & (1u << cmd::CTRL1_TE_BIT)) != 0);

  return Status::Ok();
}

Status RV3032::setTimerInterruptEnabled(bool enabled) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::CTRL2_TIE_BIT);
  return updateRegisterBit(cmd::REG_CONTROL2, cmd::CONTROL2_IMPLEMENTED_MASK,
                           bit, enabled, QuiescenceGuard{});
}

Status RV3032::getTimerInterruptEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_CONTROL2, static_cast<uint8_t>(1u << cmd::CTRL2_TIE_BIT),
      enabled);
}

Status RV3032::getTimerFlag(bool& triggered) {
  return readRegisterBit(
      cmd::REG_STATUS, static_cast<uint8_t>(1u << cmd::STATUS_TF_BIT),
      triggered);
}

Status RV3032::clearTimerFlag() {
  return clearStatus(static_cast<uint8_t>(1u << cmd::STATUS_TF_BIT));
}

Status RV3032::setPeriodicUpdate(PeriodicUpdateFrequency frequency,
                                  bool updateEventEnabled) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  const uint8_t raw = static_cast<uint8_t>(frequency);
  if (raw > 1) {
    return Status::Error(Err::INVALID_PARAM, "Periodic update frequency out of range");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::SET_PERIODIC_UPDATE;
  _job.periodicTarget[0] = static_cast<uint8_t>(
      raw ? (1u << cmd::CTRL1_USEL_BIT) : 0);
  _job.periodicTarget[1] = static_cast<uint8_t>(
      updateEventEnabled ? (1u << cmd::CTRL2_UIE_BIT) : 0);
  _job.lastStatus = Status::Error(
      Err::IN_PROGRESS, "Periodic update configuration in progress");
  _job.state = JobState::PERIODIC_READ_CONTROLS;
  return _job.lastStatus;
}

Status RV3032::getPeriodicUpdate(PeriodicUpdateFrequency& frequency,
                                  bool& updateEventEnabled) {
  uint8_t values[2] = {};
  Status st = readRegs(cmd::REG_CONTROL1, values, sizeof(values));
  if (st.ok()) {
    frequency = (values[0] & (1u << cmd::CTRL1_USEL_BIT)) != 0
        ? PeriodicUpdateFrequency::MINUTE
        : PeriodicUpdateFrequency::SECOND;
    updateEventEnabled = (values[1] & (1u << cmd::CTRL2_UIE_BIT)) != 0;
  }
  return st;
}

Status RV3032::getPeriodicUpdateFlag(bool& triggered) {
  return readRegisterBit(
      cmd::REG_STATUS, static_cast<uint8_t>(1u << cmd::STATUS_UF_BIT),
      triggered);
}

Status RV3032::clearPeriodicUpdateFlag() {
  return clearStatus(static_cast<uint8_t>(1u << cmd::STATUS_UF_BIT));
}

// ===== Power Management / Backup Operations =====

Status RV3032::startSetBackupSwitchModeJob(
    BackupSwitchMode mode, uint32_t nowMs, uint32_t operationTimeoutMs) {
  return startSetBackupSwitchModeJobWithChargePolicy(
      mode, nowMs, operationTimeoutMs,
      BackupChargePolicy::REQUIRE_CHARGER_OFF);
}

Status RV3032::startSetBackupSwitchModeJobWithChargePolicy(
    BackupSwitchMode mode, uint32_t nowMs, uint32_t operationTimeoutMs,
    BackupChargePolicy chargePolicy) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  uint8_t requestedBsm = 0;
  uint32_t activationMs = 0;
  switch (mode) {
    case BackupSwitchMode::Off:
      break;
    case BackupSwitchMode::Level:
      requestedBsm = cmd::PMU_BSM_LEVEL;
      activationMs = BACKUP_ACTIVATION_LEVEL_MS;
      break;
    case BackupSwitchMode::Direct:
      requestedBsm = cmd::PMU_BSM_DIRECT;
      activationMs = BACKUP_ACTIVATION_DIRECT_MS;
      break;
    default:
      return Status::Error(Err::INVALID_PARAM,
                           "Backup switch mode out of range");
  }
  if (chargePolicy != BackupChargePolicy::REQUIRE_CHARGER_OFF &&
      chargePolicy != BackupChargePolicy::ALLOW_BACKUP_CHARGING) {
    return Status::Error(Err::INVALID_PARAM,
                         "Backup charge policy out of range");
  }
  const uint32_t minimumMs =
      4U * _config.i2cTimeoutMs + activationMs + 1U;
  if (operationTimeoutMs < minimumMs ||
      operationTimeoutMs > BACKUP_SWITCH_OPERATION_TIMEOUT_MAX_MS) {
    return Status::Error(Err::INVALID_PARAM,
                         "Backup operation timeout is not executable",
                         static_cast<int32_t>(minimumMs));
  }
  const bool persist = _config.enableEepromWrites;
  if (persist && _persistentAccessStateUnproven) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Persistent access state requires recovery");
  }
  if (isJobBusy() || (!persist && _eeprom.queueCount > 0)) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::SET_BACKUP_SWITCH_MODE;
  _job.state = JobState::BACKUP_READ_CONTROL3;
  _job.backupTargetPmu = requestedBsm;
  _job.backupChargePolicy = chargePolicy;
  _job.persistRegisterUpdate = persist;
  _job.deadlineMs = nowMs + operationTimeoutMs;
  _job.mutationCutoffMs = nowMs +
      (operationTimeoutMs - (_config.i2cTimeoutMs + activationMs));
  _job.deadlineActive = true;
  _job.mutationCutoffActive = true;
  _job.lastStatus = Status::Error(
      Err::IN_PROGRESS, "Backup configuration in progress");
  return _job.lastStatus;
}

Status RV3032::getBackupSwitchMode(BackupSwitchMode& mode) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t pmu = 0;
  Status st = readRegister(cmd::REG_ACTIVE_PMU, pmu);
  if (!st.ok()) {
    return st;
  }

  switch (pmu & cmd::PMU_BSM_MASK) {
    case cmd::PMU_BSM_DIRECT:
      mode = BackupSwitchMode::Direct;
      break;
    case cmd::PMU_BSM_LEVEL:
      mode = BackupSwitchMode::Level;
      break;
    default:
      mode = BackupSwitchMode::Off;
      break;
  }
  return Status::Ok();
}

Status RV3032::setTrickleChargeMode(
    TrickleChargeMode mode) {
  return setTrickleChargeModeWithChargePolicy(
      mode, BackupChargePolicy::REQUIRE_CHARGER_OFF);
}

Status RV3032::setTrickleChargeModeWithChargePolicy(
    TrickleChargeMode mode, BackupChargePolicy chargePolicy) {
  const uint8_t raw = static_cast<uint8_t>(mode);
  if (raw > 3) {
    return Status::Error(Err::INVALID_PARAM, "Trickle charge mode out of range");
  }
  return updateRegisterSingle(cmd::REG_ACTIVE_PMU,
                              cmd::PMU_IMPLEMENTED_MASK,
                              cmd::PMU_TCM_MASK, raw, QuiescenceGuard{},
                              true, chargePolicy);
}

Status RV3032::getTrickleChargeMode(TrickleChargeMode& mode) {
  uint8_t pmu = 0;
  Status st = readRegs(cmd::REG_ACTIVE_PMU, &pmu, 1);
  if (st.ok()) mode = static_cast<TrickleChargeMode>(pmu & cmd::PMU_TCM_MASK);
  return st;
}

Status RV3032::setTrickleChargeResistance(
    TrickleChargeResistance resistance) {
  const uint8_t raw = static_cast<uint8_t>(resistance);
  if (raw > 3) {
    return Status::Error(Err::INVALID_PARAM, "Trickle resistance out of range");
  }
  return updateRegisterSingle(cmd::REG_ACTIVE_PMU,
                              cmd::PMU_IMPLEMENTED_MASK,
                              cmd::PMU_TCR_MASK,
                              static_cast<uint8_t>(raw << 2),
                              QuiescenceGuard{});
}

Status RV3032::getTrickleChargeResistance(
    TrickleChargeResistance& resistance) {
  uint8_t pmu = 0;
  Status st = readRegs(cmd::REG_ACTIVE_PMU, &pmu, 1);
  if (st.ok()) {
    resistance = static_cast<TrickleChargeResistance>(
        (pmu & cmd::PMU_TCR_MASK) >> 2);
  }
  return st;
}

Status RV3032::setBackupSwitchInterruptEnabled(bool enabled) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::CTRL3_BSIE_BIT);
  return updateRegisterBit(cmd::REG_CONTROL3, cmd::CONTROL3_IMPLEMENTED_MASK,
                           bit, enabled, QuiescenceGuard{});
}

Status RV3032::getBackupSwitchInterruptEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_CONTROL3, static_cast<uint8_t>(1u << cmd::CTRL3_BSIE_BIT),
      enabled);
}

Status RV3032::ensurePrimaryCellConfiguration(
    PrimaryCellConfigurationReport& report) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (_persistentAccessStateUnproven) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Persistent access state requires recovery");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  if (_config.nowMs == nullptr || _config.waitMs == nullptr) {
    return Status::Error(Err::INVALID_CONFIG, "Primary ensure requires nowMs and waitMs");
  }
  if (_primaryCellEnsureAttempted) {
    return Status::Error(Err::PRIMARY_CELL_ALREADY_ATTEMPTED,
                         "Primary-cell ensure already attempted");
  }

  PrimaryCellConfigurationReport local{};
  _primaryCellEnsureAttempted = true;
  const uint32_t operationStart = _nowMs();
  uint8_t control1Before = 0;
  uint8_t activeBefore = 0;
  uint8_t safeActive = 0;
  bool control1Valid = false;
  bool control1WriteAttempted = false;
  bool accessStateVerified = false;
  bool activeValid = false;
  bool safeValid = false;
  bool safeActiveWriteAmbiguous = false;
  bool persistenceTrusted = false;
  bool callbackReturnedLate = false;
  uint8_t target = 0;

  Status operation = ensureRead(cmd::REG_CONTROL1, &control1Before, 1,
                                operationStart,
                                PRIMARY_CELL_OPERATION_TIMEOUT_MS, true,
                                &callbackReturnedLate);
  if (!operation.ok()) {
    local.failureStage = PrimaryCellFailureStage::PREPARE_ACCESS;
    local.operationStatus = operation;
    // No device mutation was attempted, so there is no access state to undo.
    local.cleanupVerified = true;
    local.outcome = PrimaryCellConfigurationOutcome::FAILED;
    report = local;
    return operation;
  }
  control1Valid = true;

  const uint8_t eerdOn = static_cast<uint8_t>(
      (control1Before & cmd::CONTROL1_IMPLEMENTED_MASK) |
      cmd::CONTROL1_EERD_MASK);
  if ((control1Before & cmd::CONTROL1_IMPLEMENTED_MASK) != eerdOn) {
    control1WriteAttempted = true;
    operation = ensureWrite(cmd::REG_CONTROL1, &eerdOn, 1, operationStart,
                            PRIMARY_CELL_OPERATION_TIMEOUT_MS, true, nullptr,
                            &callbackReturnedLate);
  }
  uint8_t control1Check = 0;
  if (operation.ok()) {
    operation = ensureRead(cmd::REG_CONTROL1, &control1Check, 1, operationStart,
                           PRIMARY_CELL_OPERATION_TIMEOUT_MS, true,
                           &callbackReturnedLate);
  }
  if (operation.ok() &&
      (control1Check & cmd::CONTROL1_IMPLEMENTED_MASK) != eerdOn) {
    operation = Status::Error(Err::EEPROM_VERIFY_FAILED,
                              "Primary ensure could not verify EERD");
  }
  accessStateVerified = operation.ok();

  uint8_t tempLsb = 0;
  if (operation.ok()) {
    operation = ensureWaitReady(operationStart, EEPROM_READY_TIMEOUT_MS,
                                EEPROM_READY_CHECK_CAP, tempLsb, true,
                                &callbackReturnedLate);
  }
  if (operation.ok()) {
    operation = ensureRead(cmd::REG_ACTIVE_PMU, &activeBefore, 1,
                           operationStart, PRIMARY_CELL_OPERATION_TIMEOUT_MS,
                           true, &callbackReturnedLate);
    activeValid = operation.ok();
  }
  if (operation.ok()) {
    safeActive = static_cast<uint8_t>(
        activeBefore & cmd::PMU_PRIMARY_PRESERVE_MASK);
    if ((activeBefore & cmd::PMU_IMPLEMENTED_MASK) != safeActive) {
      bool safeWriteAttempted = false;
      operation = ensureWrite(cmd::REG_ACTIVE_PMU, &safeActive, 1,
                              operationStart,
                              PRIMARY_CELL_OPERATION_TIMEOUT_MS, true,
                              &safeWriteAttempted, &callbackReturnedLate);
      safeActiveWriteAmbiguous = safeWriteAttempted && !operation.ok();
    }
  }
  uint8_t activeCheck = 0;
  if (operation.ok()) {
    operation = ensureRead(cmd::REG_ACTIVE_PMU, &activeCheck, 1,
                           operationStart, PRIMARY_CELL_OPERATION_TIMEOUT_MS,
                           true, &callbackReturnedLate);
  }
  if (operation.ok() &&
      (activeCheck & cmd::PMU_IMPLEMENTED_MASK) != safeActive) {
    operation = Status::Error(Err::EEPROM_VERIFY_FAILED,
                              "Primary ensure safe PMU verification failed");
  }
  safeValid = operation.ok();

  uint8_t persistentBefore = 0;
  if (operation.ok()) {
    operation = readPersistentC0ForEnsure(
        operationStart, persistentBefore, callbackReturnedLate);
    if (!operation.ok()) {
      local.failureStage = PrimaryCellFailureStage::READ_PERSISTENT;
    }
  } else {
    local.failureStage = PrimaryCellFailureStage::PREPARE_ACCESS;
  }
  if (operation.ok()) {
    local.persistentBefore = persistentBefore;
    local.persistentBeforeValid = true;
    target = static_cast<uint8_t>(
        (persistentBefore & cmd::PMU_PRIMARY_PRESERVE_MASK) |
        cmd::PMU_BSM_LEVEL);
    local.persistentTarget = target;
    if (persistentBefore == target) {
      local.persistentTargetVerified = true;
      persistenceTrusted = true;
      local.persistentAfter = persistentBefore;
      local.persistentAfterValid = true;
    }
  }

  if (operation.ok() && !persistenceTrusted) {
    uint32_t elapsed = _nowMs() - operationStart;
    if (elapsed >= PRIMARY_CELL_WRITE_START_CUTOFF_MS) {
      operation = Status::Error(Err::TIMEOUT,
                                "Primary-cell write cutoff reached");
    }
    const uint8_t clearEef = cmd::EEPROM_CLEAR_EEF_VALUE;
    if (operation.ok()) {
      operation = ensureWrite(cmd::REG_TEMP_LSB, &clearEef, 1, operationStart,
                              PRIMARY_CELL_WRITE_START_CUTOFF_MS, true,
                              nullptr, &callbackReturnedLate);
    }
    if (operation.ok()) {
      operation = ensureRead(cmd::REG_TEMP_LSB, &tempLsb, 1, operationStart,
                             PRIMARY_CELL_WRITE_START_CUTOFF_MS, true,
                             &callbackReturnedLate);
      if (operation.ok() &&
          (tempLsb & (cmd::EEPROM_BUSY_MASK | cmd::EEPROM_EEF_MASK)) != 0) {
        operation = Status::Error(Err::EEPROM_WRITE_FAILED,
                                  "EEPROM not ready for primary-cell write");
      }
    }
    const uint8_t address = cmd::REG_ACTIVE_PMU;
    if (operation.ok()) {
      operation = ensureWrite(cmd::REG_EE_ADDRESS, &address, 1, operationStart,
                              PRIMARY_CELL_WRITE_START_CUTOFF_MS, true,
                              nullptr, &callbackReturnedLate);
    }
    uint8_t staged = 0;
    if (operation.ok()) {
      operation = ensureRead(cmd::REG_EE_ADDRESS, &staged, 1, operationStart,
                             PRIMARY_CELL_WRITE_START_CUTOFF_MS, true,
                             &callbackReturnedLate);
      if (operation.ok() && staged != address) {
        operation = Status::Error(Err::EEPROM_VERIFY_FAILED,
                                  "Primary-cell address staging mismatch");
      }
    }
    if (operation.ok()) {
      operation = ensureWrite(cmd::REG_EE_DATA, &target, 1, operationStart,
                              PRIMARY_CELL_WRITE_START_CUTOFF_MS, true,
                              nullptr, &callbackReturnedLate);
    }
    if (operation.ok()) {
      operation = ensureRead(cmd::REG_EE_DATA, &staged, 1, operationStart,
                             PRIMARY_CELL_WRITE_START_CUTOFF_MS, true,
                             &callbackReturnedLate);
      if (operation.ok() && staged != target) {
        operation = Status::Error(Err::EEPROM_VERIFY_FAILED,
                                  "Primary-cell data staging mismatch");
      }
    }
    if (operation.ok()) {
      operation = ensureRead(cmd::REG_TEMP_LSB, &tempLsb, 1, operationStart,
                             PRIMARY_CELL_WRITE_START_CUTOFF_MS, true,
                             &callbackReturnedLate);
      if (operation.ok() && (tempLsb & cmd::EEPROM_BUSY_MASK) != 0) {
        operation = Status::Error(Err::BUSY,
                                  "EEPROM busy immediately before write-one");
      }
    }

    Status writeCommandStatus = Status::Ok();
    uint32_t writeCommandStart = 0;
    bool writeCommandAttempted = false;
    bool writeCommandReturnedLate = false;
    if (operation.ok()) {
      elapsed = _nowMs() - operationStart;
      if (elapsed >= PRIMARY_CELL_WRITE_START_CUTOFF_MS) {
        operation = Status::Error(Err::TIMEOUT,
                                  "Primary-cell write dispatch cutoff reached");
      } else {
        const uint8_t command = cmd::EEPROM_CMD_WRITE_ONE;
        writeCommandStart = _nowMs();
        writeCommandStatus = ensureWrite(cmd::REG_EE_COMMAND, &command, 1,
                                         operationStart,
                                         PRIMARY_CELL_WRITE_START_CUTOFF_MS,
                                         true, &writeCommandAttempted,
                                         &writeCommandReturnedLate);
        callbackReturnedLate = callbackReturnedLate ||
                               writeCommandReturnedLate;
        if (writeCommandAttempted) {
          local.writeCommandAttempted = true;
        } else {
          operation = writeCommandStatus;
        }
        if (writeCommandReturnedLate) {
          operation = writeCommandStatus;
        }
      }
    }
    if (operation.ok()) {
      operation = ensureWait(EEPROM_WRITE_SETTLE_MS, operationStart);
    }
    if (operation.ok()) {
      const uint32_t commandElapsed = _nowMs() - writeCommandStart;
      operation = commandElapsed >= EEPROM_WRITE_TIMEOUT_MS
          ? Status::Error(Err::TIMEOUT,
                          "Primary write-one completion phase expired")
          : ensureWaitReady(operationStart,
                            EEPROM_WRITE_TIMEOUT_MS - commandElapsed,
                            PRIMARY_CELL_WRITE_CHECK_CAP, tempLsb, true,
                            &callbackReturnedLate);
    }
    bool eefClear = false;
    if (operation.ok()) {
      operation = ensureRead(cmd::REG_TEMP_LSB, &tempLsb, 1, operationStart,
                             PRIMARY_CELL_OPERATION_TIMEOUT_MS, true,
                             &callbackReturnedLate);
      eefClear = operation.ok() && (tempLsb & cmd::EEPROM_EEF_MASK) == 0;
    }
    uint8_t persistentAfter = 0;
    if (operation.ok()) {
      operation = readPersistentC0ForEnsure(
          operationStart, persistentAfter, callbackReturnedLate);
      local.persistentAfter = persistentAfter;
      local.persistentAfterValid = operation.ok();
      if (operation.ok() && persistentAfter == target) {
        local.persistentTargetVerified = true;
      }
    }
    if (operation.ok() && !eefClear) {
      operation = Status::Error(Err::EEPROM_WRITE_FAILED,
                                "Primary-cell EEPROM reported write failure");
    } else if (operation.ok() && persistentAfter != target) {
      operation = Status::Error(Err::EEPROM_VERIFY_FAILED,
                                "Primary-cell durable verification failed");
    }
    if (operation.ok()) {
      persistenceTrusted = true;
      local.writeDurablyVerified = true;
      // A possibly committed command error is reconciled only by this direct proof.
    } else if (!writeCommandStatus.ok()) {
      // Durable proof did not reconcile the ambiguous mutating callback.
      // Preserve the first transport failure as the primary operation error;
      // cleanup evidence remains separate in the public report.
      operation = writeCommandStatus;
    }
  }

  if (!operation.ok() && local.failureStage == PrimaryCellFailureStage::NONE) {
    local.failureStage = local.writeCommandAttempted
        ? PrimaryCellFailureStage::VERIFY_PERSISTENT
        : PrimaryCellFailureStage::WRITE_PERSISTENT;
  }
  local.operationStatus = operation;
  Status cleanup = cleanupPrimaryCellEnsure(operationStart, control1Before,
                                             control1Valid,
                                             control1WriteAttempted,
                                             accessStateVerified, activeBefore,
                                             activeValid, safeActive, safeValid,
                                             safeActiveWriteAmbiguous,
                                             persistenceTrusted, target, local,
                                             callbackReturnedLate);
  local.cleanupStatus = cleanup;
  if (!local.cleanupVerified) {
    _persistentAccessStateUnproven = true;
  }

  if (operation.ok() && cleanup.ok()) {
    local.outcome = local.writeCommandAttempted
        ? PrimaryCellConfigurationOutcome::EEPROM_UPDATED
        : PrimaryCellConfigurationOutcome::ALREADY_CONFIGURED;
    local.failureStage = PrimaryCellFailureStage::NONE;
    local.operationStatus = Status::Ok();
    report = local;
    return Status::Ok();
  }

  local.outcome = PrimaryCellConfigurationOutcome::FAILED;
  if (!cleanup.ok() &&
      local.failureStage != PrimaryCellFailureStage::SETTLE) {
    local.failureStage = PrimaryCellFailureStage::CLEANUP;
  }
  report = local;
  if (callbackReturnedLate) {
    return Status::Error(Err::TIMEOUT,
                         "Primary ensure callback returned after its bound");
  }
  return !cleanup.ok() ? cleanup : operation;
}

// ===== Clock Output Operations =====

Status RV3032::setClkoutEnabled(bool enabled) {
  return updateRegisterSingle(
      cmd::REG_ACTIVE_PMU, cmd::PMU_IMPLEMENTED_MASK,
      cmd::PMU_NCLKE_MASK, enabled ? 0 : cmd::PMU_NCLKE_MASK,
      QuiescenceGuard{});
}

Status RV3032::getClkoutEnabled(bool& enabled) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t coe = 0;
  Status st = readRegister(cmd::REG_ACTIVE_PMU, coe);
  if (!st.ok()) {
    return st;
  }

  enabled = ((coe & cmd::PMU_NCLKE_MASK) == 0);
  return Status::Ok();
}

Status RV3032::setClkoutFrequency(ClkoutFrequency freq) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  const uint8_t freqRaw = static_cast<uint8_t>(freq);
  if (freqRaw > kMaxClkoutFrequency) {
    return Status::Error(Err::INVALID_PARAM, "CLKOUT frequency out of range");
  }

  const bool persist = _config.enableEepromWrites;
  if (persist && _persistentAccessStateUnproven) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Persistent access state requires recovery");
  }
  if (isJobBusy() || (!persist && _eeprom.queueCount > 0)) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::SET_CLKOUT_CONFIG;
  _job.clkoutTarget[3] = static_cast<uint8_t>(
      (freqRaw << cmd::CLKOUT_FREQ_SHIFT) & cmd::CLKOUT_FREQ_MASK);
  _job.clkoutLegacyFrequency = true;
  _job.persistRegisterUpdate = persist;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS,
                                  "CLKOUT configuration in progress");
  _job.state = JobState::CLKOUT_READ_ACTIVE;
  return _job.lastStatus;
}

Status RV3032::getClkoutFrequency(ClkoutFrequency& freq) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t clkout = 0;
  Status st = readRegister(cmd::REG_ACTIVE_CLKOUT2, clkout);
  if (!st.ok()) {
    return st;
  }
  if ((clkout & cmd::CLKOUT_OS_MASK) != 0) {
    return Status::Error(
        Err::INVALID_PARAM,
        "High-frequency CLKOUT requires getClkoutConfig()");
  }

  const uint8_t value = static_cast<uint8_t>(
      (clkout & cmd::CLKOUT_FREQ_MASK) >> cmd::CLKOUT_FREQ_SHIFT);
  freq = static_cast<ClkoutFrequency>(value);

  return Status::Ok();
}

Status RV3032::setClkoutConfig(const ClkoutConfig& config) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (config.highFrequencyDivider < 1 ||
      config.highFrequencyDivider > 8192) {
    return Status::Error(Err::INVALID_PARAM,
                         "High-frequency divider must be 1..8192");
  }
  if (static_cast<uint8_t>(config.xtalFrequency) > kMaxClkoutFrequency) {
    return Status::Error(Err::INVALID_PARAM, "CLKOUT frequency out of range");
  }
  const bool persist = _config.enableEepromWrites;
  if (persist && _persistentAccessStateUnproven) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Persistent access state requires recovery");
  }
  if (isJobBusy() || (!persist && _eeprom.queueCount > 0)) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::SET_CLKOUT_CONFIG;
  const uint16_t hfd = static_cast<uint16_t>(
      config.highFrequencyDivider - 1U);
  _job.clkoutTarget[0] =
      config.enabled ? 0 : cmd::PMU_NCLKE_MASK;
  _job.clkoutTarget[2] = static_cast<uint8_t>(hfd & 0xFFU);
  _job.clkoutTarget[3] = static_cast<uint8_t>(
      (config.highFrequencyMode ? cmd::CLKOUT_OS_MASK : 0) |
      ((static_cast<uint8_t>(config.xtalFrequency)
        << cmd::CLKOUT_FREQ_SHIFT) & cmd::CLKOUT_FREQ_MASK) |
      ((hfd >> 8) & cmd::CLKOUT_HFD_HIGH_MASK));
  _job.persistRegisterUpdate = persist;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS,
                                  "CLKOUT configuration in progress");
  _job.state = JobState::CLKOUT_READ_ACTIVE;
  return _job.lastStatus;
}

Status RV3032::getClkoutConfig(ClkoutConfig& config) {
  uint8_t values[4] = {};
  Status st = readRegs(cmd::REG_ACTIVE_PMU, values, sizeof(values));
  if (!st.ok()) return st;
  config.enabled = (values[0] & cmd::PMU_NCLKE_MASK) == 0;
  config.highFrequencyMode = (values[3] & cmd::CLKOUT_OS_MASK) != 0;
  config.xtalFrequency = static_cast<ClkoutFrequency>(
      (values[3] & cmd::CLKOUT_FREQ_MASK) >> cmd::CLKOUT_FREQ_SHIFT);
  const uint16_t hfd = static_cast<uint16_t>(values[2]) |
      (static_cast<uint16_t>(values[3] & cmd::CLKOUT_HFD_HIGH_MASK) << 8);
  config.highFrequencyDivider = static_cast<uint16_t>(hfd + 1U);
  return Status::Ok();
}

Status RV3032::setClockInterruptEnabled(bool enabled) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::CTRL2_CLKIE_BIT);
  return updateRegisterBit(cmd::REG_CONTROL2, cmd::CONTROL2_IMPLEMENTED_MASK,
                           bit, enabled, QuiescenceGuard{});
}

Status RV3032::getClockInterruptEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_CONTROL2, static_cast<uint8_t>(1u << cmd::CTRL2_CLKIE_BIT),
      enabled);
}

Status RV3032::setClockInterruptMaskConfig(
    const ClockInterruptMaskConfig& config) {
  const uint8_t value = static_cast<uint8_t>(
      (config.longStopDelay ? (1u << cmd::CLOCK_INT_CLKD_BIT) : 0) |
      (config.interruptDelayEnabled ? (1u << cmd::CLOCK_INT_INTDE_BIT) : 0) |
      (config.eventSource ? (1u << cmd::CLOCK_INT_CEIE_BIT) : 0) |
      (config.alarmSource ? (1u << cmd::CLOCK_INT_CAIE_BIT) : 0) |
      (config.timerSource ? (1u << cmd::CLOCK_INT_CTIE_BIT) : 0) |
      (config.updateSource ? (1u << cmd::CLOCK_INT_CUIE_BIT) : 0) |
      (config.tempHighSource ? (1u << cmd::CLOCK_INT_CTHIE_BIT) : 0) |
      (config.tempLowSource ? (1u << cmd::CLOCK_INT_CTLIE_BIT) : 0));
  return updateRegisterSingle(
      cmd::REG_CLOCK_INT_MASK, cmd::CLOCK_INT_MASK_IMPLEMENTED_MASK,
      cmd::CLOCK_INT_MASK_IMPLEMENTED_MASK, value, QuiescenceGuard{});
}

Status RV3032::getClockInterruptMaskConfig(
    ClockInterruptMaskConfig& config) {
  uint8_t value = 0;
  Status st = readRegs(cmd::REG_CLOCK_INT_MASK, &value, 1);
  if (!st.ok()) return st;
  config.longStopDelay = (value & (1u << cmd::CLOCK_INT_CLKD_BIT)) != 0;
  config.interruptDelayEnabled =
      (value & (1u << cmd::CLOCK_INT_INTDE_BIT)) != 0;
  config.eventSource = (value & (1u << cmd::CLOCK_INT_CEIE_BIT)) != 0;
  config.alarmSource = (value & (1u << cmd::CLOCK_INT_CAIE_BIT)) != 0;
  config.timerSource = (value & (1u << cmd::CLOCK_INT_CTIE_BIT)) != 0;
  config.updateSource = (value & (1u << cmd::CLOCK_INT_CUIE_BIT)) != 0;
  config.tempHighSource = (value & (1u << cmd::CLOCK_INT_CTHIE_BIT)) != 0;
  config.tempLowSource = (value & (1u << cmd::CLOCK_INT_CTLIE_BIT)) != 0;
  return Status::Ok();
}

Status RV3032::getClockOutputFlag(bool& triggered) {
  return readRegisterBit(cmd::REG_TEMP_LSB, cmd::TEMP_CLKF_MASK, triggered);
}

Status RV3032::clearClockOutputFlag() {
  return startTempLsbFlagClear(cmd::TEMP_CLKF_MASK);
}

// ===== Calibration Operations =====

Status RV3032::setOffsetPpm(float ppm) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!std::isfinite(ppm)) {
    return Status::Error(Err::INVALID_PARAM, "Offset must be finite");
  }

  const float steps = ppm / kOffsetPpmPerStep;
  int value = lrintf(steps);

  if (value < -32 || value > 31 ||
      ppm < (-32.0f * kOffsetPpmPerStep) ||
      ppm > (31.0f * kOffsetPpmPerStep)) {
    return Status::Error(Err::INVALID_PARAM, "Offset is outside vendor range");
  }

  const uint8_t raw = static_cast<uint8_t>(value & cmd::OFFSET_VALUE_MASK);
  return updateRegisterSingle(cmd::REG_ACTIVE_OFFSET,
                              cmd::OFFSET_REGISTER_IMPLEMENTED_MASK,
                              cmd::OFFSET_VALUE_MASK, raw,
                              QuiescenceGuard{});
}

Status RV3032::getOffsetPpm(float& ppm) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t raw = 0;
  Status st = readRegister(cmd::REG_ACTIVE_OFFSET, raw);
  if (!st.ok()) {
    return st;
  }

  raw = static_cast<uint8_t>(raw & cmd::OFFSET_VALUE_MASK);
  int8_t signedRaw = (raw & 0x20) ? static_cast<int8_t>(raw | 0xC0) : static_cast<int8_t>(raw);
  ppm = static_cast<float>(signedRaw) * kOffsetPpmPerStep;

  return Status::Ok();
}

Status RV3032::setPowerOnResetInterruptEnabled(bool enabled) {
  return updateRegisterBit(
      cmd::REG_ACTIVE_OFFSET, cmd::OFFSET_REGISTER_IMPLEMENTED_MASK,
      cmd::OFFSET_PORIE_MASK, enabled, QuiescenceGuard{});
}

Status RV3032::getPowerOnResetInterruptEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_ACTIVE_OFFSET, cmd::OFFSET_PORIE_MASK, enabled);
}

Status RV3032::setVoltageLowInterruptEnabled(bool enabled) {
  return updateRegisterBit(
      cmd::REG_ACTIVE_OFFSET, cmd::OFFSET_REGISTER_IMPLEMENTED_MASK,
      cmd::OFFSET_VLIE_MASK, enabled, QuiescenceGuard{});
}

Status RV3032::getVoltageLowInterruptEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_ACTIVE_OFFSET, cmd::OFFSET_VLIE_MASK, enabled);
}

// ===== Temperature Sensor =====

Status RV3032::readTemperatureC(float& celsius) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t buf[2] = {0};
  Status st = readRegs(cmd::REG_TEMP_LSB, buf, sizeof(buf));
  if (!st.ok()) {
    return st;
  }

  celsius = static_cast<float>(decodeTemperatureRaw(buf)) / 16.0f;

  return Status::Ok();
}

Status RV3032::startReadCoherentTemperatureJob(
    uint32_t nowMs, uint32_t operationTimeoutMs) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  const uint32_t minimumTimeoutMs = twoTransferJobMinimumTimeoutMs();
  if (operationTimeoutMs < minimumTimeoutMs || operationTimeoutMs > 1000) {
    return Status::Error(Err::INVALID_PARAM,
                         "Temperature timeout is not executable",
                         static_cast<int32_t>(minimumTimeoutMs));
  }
  _job = JobOp{};
  _job.activeKind = JobKind::READ_COHERENT_TEMPERATURE;
  _job.state = JobState::READ_TEMPERATURE_FIRST;
  _job.deadlineMs = nowMs + operationTimeoutMs;
  _job.deadlineActive = true;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS,
                                  "Temperature job in progress");
  return _job.lastStatus;
}

Status RV3032::getReadCoherentTemperatureJobResult(
    CoherentTemperatureResult& result) const {
  if (_job.activeKind == JobKind::READ_COHERENT_TEMPERATURE) {
    return Status::Error(Err::IN_PROGRESS,
                         "Temperature job in progress");
  }
  if (_job.completedKind != JobKind::READ_COHERENT_TEMPERATURE) {
    return Status::Error(Err::JOB_RESULT_UNAVAILABLE,
                         "Temperature result unavailable");
  }
  result = _job.coherentTemperature;
  return _job.lastStatus;
}

Status RV3032::setTemperatureEventConfig(
    const TemperatureEventConfig& config) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  const uint8_t control3 = static_cast<uint8_t>(
      (config.highEventEnabled ? (1u << cmd::CTRL3_THE_BIT) : 0) |
      (config.lowEventEnabled ? (1u << cmd::CTRL3_TLE_BIT) : 0) |
      (config.highInterruptEnabled ? (1u << cmd::CTRL3_THIE_BIT) : 0) |
      (config.lowInterruptEnabled ? (1u << cmd::CTRL3_TLIE_BIT) : 0));
  const uint8_t overwrite = static_cast<uint8_t>(
      (config.lowTimestampOverwrite ? (1u << cmd::TS_TLOW_OVERWRITE_BIT) : 0) |
      (config.highTimestampOverwrite ? (1u << cmd::TS_THIGH_OVERWRITE_BIT) : 0));
  _job = JobOp{};
  _job.activeKind = JobKind::SET_TEMPERATURE_EVENT_CONFIG;
  _job.temperatureTarget[0] = control3;
  _job.temperatureTarget[1] = overwrite;
  _job.temperatureTarget[4] =
      static_cast<uint8_t>(config.lowThresholdC);
  _job.temperatureTarget[5] =
      static_cast<uint8_t>(config.highThresholdC);
  _job.lastStatus = Status::Error(
      Err::IN_PROGRESS, "Temperature configuration in progress");
  _job.state = JobState::TEMPERATURE_READ_CONFIG;
  return _job.lastStatus;
}

Status RV3032::getTemperatureEventConfig(TemperatureEventConfig& config) {
  uint8_t values[6] = {};
  Status st = readRegs(cmd::REG_CONTROL3, values, sizeof(values));
  if (!st.ok()) return st;
  config.highEventEnabled = (values[0] & (1u << cmd::CTRL3_THE_BIT)) != 0;
  config.lowEventEnabled = (values[0] & (1u << cmd::CTRL3_TLE_BIT)) != 0;
  config.highInterruptEnabled = (values[0] & (1u << cmd::CTRL3_THIE_BIT)) != 0;
  config.lowInterruptEnabled = (values[0] & (1u << cmd::CTRL3_TLIE_BIT)) != 0;
  config.lowTimestampOverwrite =
      (values[1] & (1u << cmd::TS_TLOW_OVERWRITE_BIT)) != 0;
  config.highTimestampOverwrite =
      (values[1] & (1u << cmd::TS_THIGH_OVERWRITE_BIT)) != 0;
  config.lowThresholdC = static_cast<int8_t>(values[4]);
  config.highThresholdC = static_cast<int8_t>(values[5]);
  return Status::Ok();
}

Status RV3032::setTemperatureReference(int16_t referenceRaw) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  const uint16_t raw = static_cast<uint16_t>(referenceRaw);
  const uint8_t values[2] = {static_cast<uint8_t>(raw & 0xFFu),
                             static_cast<uint8_t>(raw >> 8)};
  const uint8_t implemented[2] = {0xFF, 0xFF};
  const uint8_t clear[2] = {0xFF, 0xFF};
  return updateRegisterBlock(cmd::REG_ACTIVE_TREFERENCE0, 2,
                             implemented, clear, values, QuiescenceGuard{});
}

Status RV3032::getTemperatureReference(int16_t& referenceRaw) {
  uint8_t values[2] = {};
  Status st = readRegs(cmd::REG_ACTIVE_TREFERENCE0, values, sizeof(values));
  if (st.ok()) {
    const uint16_t raw = static_cast<uint16_t>(values[0]) |
        (static_cast<uint16_t>(values[1]) << 8);
    referenceRaw = static_cast<int16_t>(raw);
  }
  return st;
}

Status RV3032::getTemperatureFlags(bool& lowTriggered,
                                    bool& highTriggered) {
  uint8_t status = 0;
  Status st = readStatus(status);
  if (st.ok()) {
    lowTriggered = (status & (1u << cmd::STATUS_TLF_BIT)) != 0;
    highTriggered = (status & (1u << cmd::STATUS_THF_BIT)) != 0;
  }
  return st;
}

Status RV3032::clearTemperatureFlags() {
  return clearStatus(static_cast<uint8_t>(
      (1u << cmd::STATUS_TLF_BIT) | (1u << cmd::STATUS_THF_BIT)));
}

// ===== External Event Input =====

Status RV3032::setEviEdge(bool rising) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::EVI_EB_BIT);
  return updateRegisterBit(
      cmd::REG_EVI_CONTROL, cmd::EVI_IMPLEMENTED_MASK, bit, rising,
      QuiescenceGuard{cmd::REG_CONTROL2,
                      static_cast<uint8_t>(1u << cmd::CTRL2_EIE_BIT)});
}

Status RV3032::setEviDebounce(EviDebounce debounce) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  const uint8_t debounceRaw = static_cast<uint8_t>(debounce);
  if (debounceRaw > kMaxEviDebounce) {
    return Status::Error(Err::INVALID_PARAM, "EVI debounce out of range");
  }

  return updateRegisterSingle(
      cmd::REG_EVI_CONTROL, cmd::EVI_IMPLEMENTED_MASK, cmd::EVI_DB_MASK,
      static_cast<uint8_t>((debounceRaw << cmd::EVI_DB_SHIFT) &
                           cmd::EVI_DB_MASK),
      QuiescenceGuard{cmd::REG_CONTROL2,
                      static_cast<uint8_t>(1u << cmd::CTRL2_EIE_BIT)});
}

Status RV3032::setEviOverwrite(bool enable) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::TS_EVI_OVERWRITE_BIT);
  return updateRegisterBit(
      cmd::REG_TS_CONTROL, cmd::TS_CONTROL_RMW_MASK, bit, enable,
      QuiescenceGuard{cmd::REG_CONTROL2,
                      static_cast<uint8_t>(1u << cmd::CTRL2_EIE_BIT)});
}

Status RV3032::getEviConfig(EviConfig& out) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t values[3] = {};
  Status st = readRegs(cmd::REG_TS_CONTROL, values, sizeof(values));
  if (!st.ok()) return st;
  const uint8_t ts = values[0];
  const uint8_t evi = values[2];

  out.rising = ((evi & (1u << cmd::EVI_EB_BIT)) != 0);
  out.debounce = static_cast<EviDebounce>((evi & cmd::EVI_DB_MASK) >> cmd::EVI_DB_SHIFT);
  out.overwrite = ((ts & (1u << cmd::TS_EVI_OVERWRITE_BIT)) != 0);
  out.synchronized = (evi & (1u << cmd::EVI_ESYN_BIT)) != 0;
  out.clkoutStopDelay = (evi & (1u << cmd::EVI_CLKDE_BIT)) != 0;

  return Status::Ok();
}

Status RV3032::setEventInterruptEnabled(bool enabled) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::CTRL2_EIE_BIT);
  return updateRegisterBit(cmd::REG_CONTROL2, cmd::CONTROL2_IMPLEMENTED_MASK,
                           bit, enabled, QuiescenceGuard{});
}

Status RV3032::getEventInterruptEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_CONTROL2, static_cast<uint8_t>(1u << cmd::CTRL2_EIE_BIT),
      enabled);
}

Status RV3032::getEventFlag(bool& triggered) {
  return readRegisterBit(
      cmd::REG_STATUS, static_cast<uint8_t>(1u << cmd::STATUS_EVF_BIT),
      triggered);
}

Status RV3032::clearEventFlag() {
  return clearStatus(static_cast<uint8_t>(1u << cmd::STATUS_EVF_BIT));
}

Status RV3032::setEventSynchronizationEnabled(bool enabled) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::EVI_ESYN_BIT);
  return updateRegisterBit(
      cmd::REG_EVI_CONTROL, cmd::EVI_IMPLEMENTED_MASK, bit, enabled,
      QuiescenceGuard{cmd::REG_CONTROL2,
                      static_cast<uint8_t>(1u << cmd::CTRL2_EIE_BIT)});
}

Status RV3032::getEventSynchronizationEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_EVI_CONTROL, static_cast<uint8_t>(1u << cmd::EVI_ESYN_BIT),
      enabled);
}

Status RV3032::setClkoutStopDelayEnabled(bool enabled) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::EVI_CLKDE_BIT);
  return updateRegisterBit(cmd::REG_EVI_CONTROL, cmd::EVI_IMPLEMENTED_MASK,
                           bit, enabled, QuiescenceGuard{});
}

Status RV3032::getClkoutStopDelayEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_EVI_CONTROL, static_cast<uint8_t>(1u << cmd::EVI_CLKDE_BIT),
      enabled);
}

Status RV3032::setStopEnabled(bool enabled) {
  const uint8_t bit = static_cast<uint8_t>(1u << cmd::CTRL2_STOP_BIT);
  return updateRegisterBit(cmd::REG_CONTROL2, cmd::CONTROL2_IMPLEMENTED_MASK,
                           bit, enabled, QuiescenceGuard{});
}

Status RV3032::getStopEnabled(bool& enabled) {
  return readRegisterBit(
      cmd::REG_CONTROL2, static_cast<uint8_t>(1u << cmd::CTRL2_STOP_BIT),
      enabled);
}

Status RV3032::setGeneralPurposeBits(bool gp0, bool gp1) {
  const uint8_t implemented[2] = {cmd::CONTROL1_IMPLEMENTED_MASK,
                                  cmd::CONTROL2_IMPLEMENTED_MASK};
  const uint8_t clear[2] = {
      static_cast<uint8_t>(1u << cmd::CTRL1_GP0_BIT),
      static_cast<uint8_t>(1u << cmd::CTRL2_GP1_BIT)};
  const uint8_t set[2] = {
      static_cast<uint8_t>(gp0 ? (1u << cmd::CTRL1_GP0_BIT) : 0),
      static_cast<uint8_t>(gp1 ? (1u << cmd::CTRL2_GP1_BIT) : 0)};
  return updateRegisterBlock(cmd::REG_CONTROL1, 2, implemented, clear, set,
                             QuiescenceGuard{});
}

Status RV3032::getGeneralPurposeBits(bool& gp0, bool& gp1) {
  uint8_t values[2] = {};
  Status st = readRegs(cmd::REG_CONTROL1, values, sizeof(values));
  if (st.ok()) {
    gp0 = (values[0] & (1u << cmd::CTRL1_GP0_BIT)) != 0;
    gp1 = (values[1] & (1u << cmd::CTRL2_GP1_BIT)) != 0;
  }
  return st;
}

Status RV3032::readTimestamp(TimestampSource source, Timestamp& out) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t startReg = 0;
  size_t len = 0;
  if (!timestampBlock(source, startReg, len)) {
    return Status::Error(Err::INVALID_PARAM, "Timestamp source out of range");
  }

  uint8_t buf[8] = {0};
  Status st = readRegs(startReg, buf, len);
  if (!st.ok()) {
    return st;
  }

  const bool hasHundredths = (source == TimestampSource::Evi);
  const size_t timeOffset = hasHundredths ? 2U : 1U;
  bool allZero = buf[0] == 0;
  for (size_t i = 1; i < len; ++i) {
    allZero = allZero && buf[i] == 0;
  }
  if (allZero) {
    out = Timestamp{};
    out.hasHundredths = hasHundredths;
    return Status::Ok();
  }
  if ((buf[timeOffset] & 0x80u) != 0 ||
      (buf[timeOffset + 1U] & 0x80u) != 0 ||
      (buf[timeOffset + 2U] & 0xC0u) != 0 ||
      (buf[timeOffset + 3U] & 0xC0u) != 0 ||
      (buf[timeOffset + 4U] & 0xE0u) != 0) {
    return Status::Error(Err::INVALID_DATETIME,
                         "Timestamp block contains reserved bits");
  }
  const uint8_t hundredthsReg = hasHundredths ? buf[1] : 0;
  const uint8_t secReg = static_cast<uint8_t>(buf[timeOffset] & 0x7F);
  const uint8_t minReg = static_cast<uint8_t>(buf[timeOffset + 1U] & 0x7F);
  const uint8_t hourReg = static_cast<uint8_t>(buf[timeOffset + 2U] & 0x3F);
  const uint8_t dayReg = static_cast<uint8_t>(buf[timeOffset + 3U] & 0x3F);
  const uint8_t monthReg = static_cast<uint8_t>(buf[timeOffset + 4U] & 0x1F);
  const uint8_t yearReg = buf[timeOffset + 5U];

  if (!isValidBcd(secReg) || !isValidBcd(minReg) || !isValidBcd(hourReg) ||
      !isValidBcd(dayReg) || !isValidBcd(monthReg) || !isValidBcd(yearReg) ||
      (hasHundredths && !isValidBcd(hundredthsReg))) {
    return Status::Error(Err::INVALID_DATETIME, "Timestamp block contains invalid BCD");
  }

  const uint8_t hundredths = hasHundredths ? bcdToBin(hundredthsReg) : 0;
  if (hasHundredths && hundredths > 99U) {
    return Status::Error(Err::INVALID_DATETIME, "Timestamp hundredths out of range");
  }

  DateTime dt;
  dt.second = bcdToBin(secReg);
  dt.minute = bcdToBin(minReg);
  dt.hour = bcdToBin(hourReg);
  dt.day = bcdToBin(dayReg);
  dt.month = bcdToBin(monthReg);
  dt.year = static_cast<uint16_t>(2000 + bcdToBin(yearReg));
  if (!isValidDateTime(dt)) {
    return Status::Error(Err::INVALID_DATETIME, "Timestamp block contains invalid date/time");
  }
  dt.weekday = weekdayFromValidDate(dt.year, dt.month, dt.day);

  out.count = buf[0];
  out.timeValid = true;
  out.hasHundredths = hasHundredths;
  out.hundredths = hundredths;
  out.time = dt;
  return Status::Ok();
}

Status RV3032::resetTimestamp(TimestampSource source) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t bit = 0;
  if (!timestampResetBit(source, bit)) {
    return Status::Error(Err::INVALID_PARAM, "Timestamp source out of range");
  }

  if (source == TimestampSource::Evi) {
    if (!workIdle()) {
      return Status::Error(Err::BUSY, "Driver work already in progress");
    }
    _job = JobOp{};
    _job.activeKind = JobKind::REGISTER_UPDATE;
    _job.registerUpdateReg = cmd::REG_TS_CONTROL;
    _job.quiescenceGuard = QuiescenceGuard{
        cmd::REG_CONTROL2,
        static_cast<uint8_t>(1u << cmd::CTRL2_EIE_BIT)};
    _job.quiescenceNextState = JobState::EVI_RESET_READ;
    _job.lastStatus = Status::Error(Err::IN_PROGRESS,
                                    "EVI timestamp reset in progress");
    _job.state = JobState::REGISTER_UPDATE_READ_QUIESCENCE;
    return _job.lastStatus;
  }

  const uint8_t mask = static_cast<uint8_t>(1u << bit);
  return updateRegisterSingle(cmd::REG_TS_CONTROL,
                              cmd::TS_CONTROL_RMW_MASK,
                              mask, mask, QuiescenceGuard{});
}

// ===== Status Operations =====

Status RV3032::readStatus(uint8_t& status) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  return readRegister(cmd::REG_STATUS, status);
}

Status RV3032::readStatusFlags(StatusFlags& out) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t status = 0;
  Status st = readRegister(cmd::REG_STATUS, status);
  if (!st.ok()) {
    return st;
  }

  out = decodeStatusFlags(status);

  return Status::Ok();
}

Status RV3032::clearStatus(uint8_t mask) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (mask == 0) {
    return Status::Ok();
  }
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  _job = JobOp{};
  _job.activeKind = JobKind::REGISTER_UPDATE;
  _job.registerUpdateReg = cmd::REG_STATUS;
  _job.registerUpdateImplementedMask = 0xFF;
  _job.registerUpdateClearMask = mask;
  _job.lastStatus = Status::Error(Err::IN_PROGRESS,
                                  "Status clear in progress");
  _job.state = JobState::REGISTER_UPDATE_READ;
  return _job.lastStatus;
}

Status RV3032::getEepromHardwareFlags(EepromHardwareFlags& out) {
  bool busy = false;
  bool failed = false;
  Status st = readEepromFlags(busy, failed);
  if (st.ok()) {
    out.busy = busy;
    out.writeFailed = failed;
  }
  return st;
}

Status RV3032::clearEepromErrorFlag() {
  return startTempLsbFlagClear(cmd::EEPROM_EEF_MASK);
}

// ===== Low-Level Operations =====

Status RV3032::readRegister(uint8_t reg, uint8_t& value) {
  if (!isPublicReadableAddress(reg)) {
    return Status::Error(Err::INVALID_PARAM, "Register is not publicly readable");
  }
  uint8_t buf = 0;
  Status st = readRegs(reg, &buf, 1);
  if (st.ok()) {
    value = buf;
  }
  return st;
}

Status RV3032::writeRegister(uint8_t reg, uint8_t value) {
  if (!isRawWritableAddress(reg)) {
    return Status::Error(Err::INVALID_PARAM, "Register is not publicly writable");
  }
  return writeRegs(reg, &value, 1);
}

Status RV3032::readRegisters(uint8_t reg, uint8_t* buf, size_t len) {
  if (!validRegisterSpan(reg, len)) {
    return Status::Error(Err::INVALID_PARAM, "Register block out of range");
  }
  for (size_t i = 0; i < len; ++i) {
    if (!isPublicReadableAddress(static_cast<uint8_t>(reg + i))) {
      return Status::Error(Err::INVALID_PARAM, "Register block is not publicly readable");
    }
  }
  return readRegs(reg, buf, len);
}

Status RV3032::writeRegisters(uint8_t reg, const uint8_t* buf, size_t len) {
  if (!validRegisterSpan(reg, len)) {
    return Status::Error(Err::INVALID_PARAM, "Register block out of range");
  }
  for (size_t i = 0; i < len; ++i) {
    if (!isRawWritableAddress(static_cast<uint8_t>(reg + i))) {
      return Status::Error(Err::INVALID_PARAM, "Register block is not publicly writable");
    }
  }
  return writeRegs(reg, buf, len);
}

// ===== Static Utility Functions =====

bool RV3032::isValidDateTime(const DateTime& time) {
  if (time.year < 2000 || time.year > 2099) {
    return false;
  }
  if (time.month < 1 || time.month > 12) {
    return false;
  }
  if (time.day < 1 || time.day > daysInMonth(time.year, time.month)) {
    return false;
  }
  if (time.hour > 23 || time.minute > 59 || time.second > 59) {
    return false;
  }
  if (time.weekday > 6) {
    return false;
  }
  return true;
}

Status RV3032::computeWeekday(uint16_t year, uint8_t month, uint8_t day,
                              uint8_t& weekday) {
  if (year < 2000 || year > 2099) {
    return Status::Error(
        Err::INVALID_DATETIME,
        "Date outside the supported 2000..2099 domain");
  }
  DateTime date{};
  date.year = year;
  date.month = month;
  date.day = day;
  if (!isValidDateTime(date)) {
    return Status::Error(Err::INVALID_DATETIME, "Invalid Gregorian date");
  }
  weekday = weekdayFromValidDate(year, month, day);
  return Status::Ok();
}

Status RV3032::parseBuildTime(DateTime& out) {
  const char* dateStr = __DATE__;
  const char* timeStr = __TIME__;
  auto isDigit = [](char value) -> bool {
    return value >= '0' && value <= '9';
  };
  auto digit = [](char value) -> uint8_t {
    return static_cast<uint8_t>(value - '0');
  };
  if (dateStr[3] != ' ' || dateStr[6] != ' ' || dateStr[11] != '\0' ||
      (dateStr[4] != ' ' && !isDigit(dateStr[4])) ||
      !isDigit(dateStr[5]) || !isDigit(dateStr[7]) ||
      !isDigit(dateStr[8]) || !isDigit(dateStr[9]) ||
      !isDigit(dateStr[10])) {
    return Status::Error(Err::INVALID_DATETIME, "Invalid build date");
  }
  if (!isDigit(timeStr[0]) || !isDigit(timeStr[1]) || timeStr[2] != ':' ||
      !isDigit(timeStr[3]) || !isDigit(timeStr[4]) || timeStr[5] != ':' ||
      !isDigit(timeStr[6]) || !isDigit(timeStr[7]) || timeStr[8] != '\0') {
    return Status::Error(Err::INVALID_DATETIME, "Invalid build time");
  }

  static constexpr char MONTHS[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  uint8_t month = 0;
  for (uint8_t i = 0; i < 12; ++i) {
    const size_t offset = static_cast<size_t>(i) * 3U;
    if (dateStr[0] == MONTHS[offset] && dateStr[1] == MONTHS[offset + 1U] &&
        dateStr[2] == MONTHS[offset + 2U]) {
      month = static_cast<uint8_t>(i + 1U);
      break;
    }
  }
  if (month == 0) {
    return Status::Error(Err::INVALID_DATETIME, "Invalid build month");
  }
  DateTime parsed{};
  parsed.year = static_cast<uint16_t>(
      1000U * digit(dateStr[7]) + 100U * digit(dateStr[8]) +
      10U * digit(dateStr[9]) + digit(dateStr[10]));
  parsed.month = month;
  parsed.day = dateStr[4] == ' '
      ? digit(dateStr[5])
      : static_cast<uint8_t>(10U * digit(dateStr[4]) + digit(dateStr[5]));
  parsed.hour = static_cast<uint8_t>(
      10U * digit(timeStr[0]) + digit(timeStr[1]));
  parsed.minute = static_cast<uint8_t>(
      10U * digit(timeStr[3]) + digit(timeStr[4]));
  parsed.second = static_cast<uint8_t>(
      10U * digit(timeStr[6]) + digit(timeStr[7]));
  if (!isValidDateTime(parsed)) {
    return Status::Error(Err::INVALID_DATETIME, "Build date/time out of range");
  }
  parsed.weekday = weekdayFromValidDate(parsed.year, parsed.month, parsed.day);
  out = parsed;
  return Status::Ok();
}

// ===== Private Helper Functions =====

Status RV3032::validateReadRegsRequest(
    uint8_t reg, const uint8_t* buf, size_t len) const {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!buf || len == 0) {
    return Status::Error(Err::INVALID_PARAM, "Invalid I2C read parameters");
  }
  // Limit reads to avoid oversized transfers.
  if (len > 255) {
    return Status::Error(Err::INVALID_PARAM, "I2C read length too large");
  }
  if (!isKnownRegisterBlock(reg, len)) {
    return Status::Error(Err::INVALID_PARAM, "Register block out of range");
  }
  if (intersectsUnsupportedPasswordRange(reg, len)) {
    return Status::Error(Err::INVALID_PARAM,
                         "Password registers are unsupported");
  }
  return Status::Ok();
}

Status RV3032::readRegs(uint8_t reg, uint8_t* buf, size_t len) {
  const Status validation = validateReadRegsRequest(reg, buf, len);
  if (!validation.ok()) return validation;
  uint8_t tx = reg;
  // Use tracked wrapper - health is updated automatically
  return _i2cWriteReadTracked(&tx, 1, buf, len);
}

Status RV3032::validateWriteRegsRequest(
    uint8_t reg, const uint8_t* buf, size_t len) const {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (!buf || len == 0) {
    return Status::Error(Err::INVALID_PARAM, "Invalid I2C write parameters");
  }

  // One byte holds the register address; the remainder holds payload data.
  if (len > REGISTER_WRITE_PAYLOAD_CAPACITY) {
    return Status::Error(Err::INVALID_PARAM, "I2C write length exceeds 15 bytes");
  }
  if (!isKnownRegisterBlock(reg, len)) {
    return Status::Error(Err::INVALID_PARAM, "Register block out of range");
  }
  if (intersectsUnsupportedPasswordRange(reg, len)) {
    return Status::Error(Err::INVALID_PARAM,
                         "Password registers are unsupported");
  }
  return Status::Ok();
}

Status RV3032::writeRegs(uint8_t reg, const uint8_t* buf, size_t len) {
  const Status validation = validateWriteRegsRequest(reg, buf, len);
  if (!validation.ok()) return validation;
  if (!workIdle()) {
    return Status::Error(Err::BUSY, "Driver work already in progress");
  }
  uint8_t tx[REGISTER_WRITE_BUFFER_CAPACITY] = {0};
  tx[0] = reg;
  std::memcpy(&tx[1], buf, len);
  // Use tracked wrapper - health is updated automatically
  return _i2cWriteTracked(tx, len + 1);
}

bool RV3032::intersectsUnsupportedPasswordRange(uint8_t reg, size_t len) {
  if (!validRegisterSpan(reg, len)) {
    return true;
  }
  const uint16_t start = reg;
  const uint16_t lastAddress = static_cast<uint16_t>(start + len - 1U);
  return (start <= cmd::REG_PASSWORD3 &&
          lastAddress >= cmd::REG_PASSWORD0) ||
         (start <= cmd::REG_EEPROM_PW_ENABLE &&
          lastAddress >= cmd::REG_EEPROM_PASSWORD0);
}

bool RV3032::remainingBefore(uint32_t nowMs, uint32_t deadlineMs,
                             uint32_t& remainingMs) {
  const int32_t signedRemaining = static_cast<int32_t>(deadlineMs - nowMs);
  if (signedRemaining <= 0) {
    remainingMs = 0;
    return false;
  }
  remainingMs = static_cast<uint32_t>(signedRemaining);
  return true;
}

uint32_t RV3032::earlierDeadline(uint32_t nowMs,
                                 uint32_t first,
                                 uint32_t second) {
  uint32_t firstRemaining = 0;
  uint32_t secondRemaining = 0;
  const bool firstActive = remainingBefore(nowMs, first, firstRemaining);
  const bool secondActive = remainingBefore(nowMs, second, secondRemaining);
  if (!firstActive) return first;
  if (!secondActive) return second;
  return firstRemaining <= secondRemaining ? first : second;
}

RV3032::TimedTransferResult RV3032::readRegsBefore(
    uint8_t reg, uint8_t* buf, size_t len,
    uint32_t& nowMs, uint32_t deadlineMs) {
  TimedTransferResult result{};
  result.completedAtMs = nowMs;
  const Status validation = validateReadRegsRequest(reg, buf, len);
  if (!validation.ok()) {
    result.status = validation;
    return result;
  }
  const uint8_t tx = reg;
  return _i2cWriteReadTrackedBefore(
      &tx, 1, buf, len, nowMs, deadlineMs);
}

RV3032::TimedTransferResult RV3032::writeRegsBefore(
    uint8_t reg, const uint8_t* buf, size_t len,
    uint32_t& nowMs, uint32_t deadlineMs) {
  TimedTransferResult result{};
  result.completedAtMs = nowMs;
  const Status validation = validateWriteRegsRequest(reg, buf, len);
  if (!validation.ok()) {
    result.status = validation;
    return result;
  }
  uint8_t tx[REGISTER_WRITE_BUFFER_CAPACITY] = {0};
  tx[0] = reg;
  std::memcpy(&tx[1], buf, len);
  return _i2cWriteTrackedBefore(
      tx, len + 1U, nowMs, deadlineMs);
}

Status RV3032::ensureRead(uint8_t reg, uint8_t* data, size_t len,
                          uint32_t operationStart,
                          uint32_t phaseDeadlineMs,
                          bool requireCleanupReserve,
                          bool* callbackReturnedLate) {
  const uint32_t callbackStart = _nowMs();
  const uint32_t elapsed = callbackStart - operationStart;
  if (elapsed >= PRIMARY_CELL_OPERATION_TIMEOUT_MS || elapsed >= phaseDeadlineMs) {
    return Status::Error(Err::TIMEOUT, "Primary ensure read deadline expired");
  }
  uint32_t timeout = _config.primaryCellI2cTimeoutMs;
  const uint32_t overallRemaining = PRIMARY_CELL_OPERATION_TIMEOUT_MS - elapsed;
  const uint32_t phaseRemaining = phaseDeadlineMs - elapsed;
  if (requireCleanupReserve) {
    if (overallRemaining <= PRIMARY_CELL_MIN_CLEANUP_RESERVE_MS) {
      return Status::Error(Err::TIMEOUT,
                           "Primary ensure cleanup reserve reached");
    }
    const uint32_t normalRemaining =
        overallRemaining - PRIMARY_CELL_MIN_CLEANUP_RESERVE_MS;
    if (timeout > normalRemaining) timeout = normalRemaining;
  }
  if (timeout > overallRemaining) timeout = overallRemaining;
  if (timeout > phaseRemaining) timeout = phaseRemaining;
  if (timeout == 0) {
    return Status::Error(Err::TIMEOUT, "Primary ensure read has no callback budget");
  }
  const Status result =
      _i2cWriteReadTrackedTimeout(&reg, 1, data, len, timeout);
  const uint32_t after = _nowMs();
  const uint32_t afterElapsed = after - operationStart;
  const bool returnedLate = after - callbackStart > timeout;
  const bool deadlineExpired =
      afterElapsed >= PRIMARY_CELL_OPERATION_TIMEOUT_MS ||
      afterElapsed >= phaseDeadlineMs ||
      (requireCleanupReserve &&
       PRIMARY_CELL_OPERATION_TIMEOUT_MS - afterElapsed <
           PRIMARY_CELL_MIN_CLEANUP_RESERVE_MS);
  if (returnedLate && callbackReturnedLate != nullptr) {
    *callbackReturnedLate = true;
  }
  if (returnedLate || deadlineExpired) {
    return Status::Error(Err::TIMEOUT,
                         returnedLate
                             ? "Primary ensure read callback returned late"
                             : "Primary ensure read callback crossed deadline");
  }
  return result;
}

Status RV3032::ensureWrite(uint8_t reg, const uint8_t* data, size_t len,
                           uint32_t operationStart,
                           uint32_t phaseDeadlineMs,
                           bool requireCleanupReserve,
                           bool* callbackAttempted,
                           bool* callbackReturnedLate) {
  if (callbackAttempted != nullptr) *callbackAttempted = false;
  if (data == nullptr || len == 0 ||
      len > REGISTER_WRITE_PAYLOAD_CAPACITY) {
    return Status::Error(Err::INVALID_PARAM, "Invalid primary ensure write");
  }
  const uint32_t callbackStart = _nowMs();
  const uint32_t elapsed = callbackStart - operationStart;
  if (elapsed >= PRIMARY_CELL_OPERATION_TIMEOUT_MS || elapsed >= phaseDeadlineMs) {
    return Status::Error(Err::TIMEOUT, "Primary ensure write deadline expired");
  }
  uint32_t timeout = _config.primaryCellI2cTimeoutMs;
  const uint32_t overallRemaining = PRIMARY_CELL_OPERATION_TIMEOUT_MS - elapsed;
  const uint32_t phaseRemaining = phaseDeadlineMs - elapsed;
  if (requireCleanupReserve) {
    if (overallRemaining <= PRIMARY_CELL_MIN_CLEANUP_RESERVE_MS) {
      return Status::Error(Err::TIMEOUT,
                           "Primary ensure cleanup reserve reached");
    }
    const uint32_t normalRemaining =
        overallRemaining - PRIMARY_CELL_MIN_CLEANUP_RESERVE_MS;
    if (timeout > normalRemaining) timeout = normalRemaining;
  }
  if (timeout > overallRemaining) timeout = overallRemaining;
  if (timeout > phaseRemaining) timeout = phaseRemaining;
  if (timeout == 0) {
    return Status::Error(Err::TIMEOUT, "Primary ensure write has no callback budget");
  }
  uint8_t payload[REGISTER_WRITE_BUFFER_CAPACITY] = {};
  payload[0] = reg;
  std::memcpy(&payload[1], data, len);
  if (callbackAttempted != nullptr) *callbackAttempted = true;
  const Status result = _i2cWriteTrackedTimeout(payload, len + 1, timeout);
  const uint32_t after = _nowMs();
  const uint32_t afterElapsed = after - operationStart;
  const bool returnedLate = after - callbackStart > timeout;
  const bool deadlineExpired =
      afterElapsed >= PRIMARY_CELL_OPERATION_TIMEOUT_MS ||
      afterElapsed >= phaseDeadlineMs ||
      (requireCleanupReserve &&
       PRIMARY_CELL_OPERATION_TIMEOUT_MS - afterElapsed <
           PRIMARY_CELL_MIN_CLEANUP_RESERVE_MS);
  if (returnedLate && callbackReturnedLate != nullptr) {
    *callbackReturnedLate = true;
  }
  if (returnedLate || deadlineExpired) {
    return Status::Error(Err::TIMEOUT,
                         returnedLate
                             ? "Primary ensure write callback returned late"
                             : "Primary ensure write callback crossed deadline");
  }
  return result;
}

Status RV3032::ensureWait(uint32_t delayMs, uint32_t operationStart) {
  const uint32_t before = _nowMs();
  const uint32_t elapsed = before - operationStart;
  if (delayMs == 0 || elapsed >= PRIMARY_CELL_OPERATION_TIMEOUT_MS) {
    return Status::Error(Err::TIMEOUT, "Primary ensure wait exceeds deadline");
  }
  const uint32_t remaining = PRIMARY_CELL_OPERATION_TIMEOUT_MS - elapsed;
  const uint32_t requested = delayMs < remaining ? delayMs : remaining;
  _config.waitMs(requested, _config.timeUser);
  const uint32_t after = _nowMs();
  if (after - before < requested ||
      after - operationStart >= PRIMARY_CELL_OPERATION_TIMEOUT_MS) {
    return Status::Error(Err::TIMEOUT, "Primary ensure wait returned early or late");
  }
  return Status::Ok();
}

Status RV3032::ensureWaitReady(uint32_t operationStart,
                               uint32_t phaseTimeoutMs,
                               uint16_t checkCap,
                               uint8_t& tempLsb,
                               bool requireCleanupReserve,
                               bool* callbackReturnedLate) {
  const uint32_t phaseStart = _nowMs();
  const uint32_t phaseStartElapsed = phaseStart - operationStart;
  uint32_t phaseDeadlineElapsed = phaseStartElapsed + phaseTimeoutMs;
  if (phaseDeadlineElapsed > PRIMARY_CELL_OPERATION_TIMEOUT_MS) {
    phaseDeadlineElapsed = PRIMARY_CELL_OPERATION_TIMEOUT_MS;
  }
  for (uint16_t check = 0; check < checkCap; ++check) {
    if (_nowMs() - phaseStart >= phaseTimeoutMs) {
      return Status::Error(Err::TIMEOUT, "EEPROM ready phase expired");
    }
    Status st = ensureRead(cmd::REG_TEMP_LSB, &tempLsb, 1, operationStart,
                           phaseDeadlineElapsed, requireCleanupReserve,
                           callbackReturnedLate);
    if (!st.ok()) return st;
    if ((tempLsb & cmd::EEPROM_BUSY_MASK) == 0) return Status::Ok();
    if (check + 1U >= checkCap) {
      return Status::Error(Err::TIMEOUT, "EEPROM ready check cap reached");
    }
    if (_nowMs() - phaseStart + EEPROM_BUSY_POLL_INTERVAL_MS >
        phaseTimeoutMs) {
      return Status::Error(Err::TIMEOUT, "EEPROM ready phase expired");
    }
    st = ensureWait(EEPROM_BUSY_POLL_INTERVAL_MS, operationStart);
    if (!st.ok()) return st;
  }
  return Status::Error(Err::TIMEOUT, "EEPROM ready check cap reached");
}

Status RV3032::readPersistentC0ForEnsure(
    uint32_t operationStart, uint8_t& value,
    bool& callbackReturnedLate) {
  const uint8_t address = cmd::REG_ACTIVE_PMU;
  Status st = ensureWrite(cmd::REG_EE_ADDRESS, &address, 1, operationStart,
                          PRIMARY_CELL_OPERATION_TIMEOUT_MS, true, nullptr,
                          &callbackReturnedLate);
  uint8_t check = 0;
  if (st.ok()) {
    st = ensureRead(cmd::REG_EE_ADDRESS, &check, 1, operationStart,
                    PRIMARY_CELL_OPERATION_TIMEOUT_MS, true,
                    &callbackReturnedLate);
    if (st.ok() && check != address) {
      st = Status::Error(Err::EEPROM_VERIFY_FAILED,
                         "Persistent C0 address verification failed");
    }
  }
  const uint8_t sentinel = cmd::PERSISTENT_READ_SENTINEL;
  if (st.ok()) {
    st = ensureWrite(cmd::REG_EE_DATA, &sentinel, 1, operationStart,
                     PRIMARY_CELL_OPERATION_TIMEOUT_MS, true, nullptr,
                     &callbackReturnedLate);
  }
  if (st.ok()) {
    st = ensureRead(cmd::REG_EE_DATA, &check, 1, operationStart,
                    PRIMARY_CELL_OPERATION_TIMEOUT_MS, true,
                    &callbackReturnedLate);
    if (st.ok() && check != sentinel) {
      st = Status::Error(Err::EEPROM_VERIFY_FAILED,
                         "Persistent C0 sentinel verification failed");
    }
  }
  uint8_t temp = 0;
  if (st.ok()) {
    st = ensureRead(cmd::REG_TEMP_LSB, &temp, 1, operationStart,
                    PRIMARY_CELL_OPERATION_TIMEOUT_MS, true,
                    &callbackReturnedLate);
    if (st.ok() && (temp & cmd::EEPROM_BUSY_MASK) != 0) {
      st = Status::Error(Err::BUSY, "EEPROM busy before read-one");
    }
  }
  Status commandStatus = Status::Ok();
  uint32_t commandStart = 0;
  bool commandAttempted = false;
  bool commandReturnedLate = false;
  if (st.ok()) {
    const uint8_t command = cmd::EEPROM_CMD_READ_ONE;
    commandStart = _nowMs();
    commandStatus = ensureWrite(cmd::REG_EE_COMMAND, &command, 1,
                                operationStart,
                                PRIMARY_CELL_OPERATION_TIMEOUT_MS, true,
                                &commandAttempted, &commandReturnedLate);
    callbackReturnedLate = callbackReturnedLate || commandReturnedLate;
    if (!commandAttempted || commandReturnedLate) {
      st = commandStatus;
    } else {
      st = ensureWait(EEPROM_READ_SETTLE_MS, operationStart);
    }
  }
  if (st.ok()) {
    const uint32_t commandElapsed = _nowMs() - commandStart;
    st = commandElapsed >= EEPROM_READ_TIMEOUT_MS
        ? Status::Error(Err::TIMEOUT,
                        "Primary read-one completion phase expired")
        : ensureWaitReady(operationStart,
                          EEPROM_READ_TIMEOUT_MS - commandElapsed,
                          EEPROM_READ_CHECK_CAP, temp, true,
                          &callbackReturnedLate);
  }
  if (st.ok()) {
    st = ensureRead(cmd::REG_EE_DATA, &value, 1, operationStart,
                    PRIMARY_CELL_OPERATION_TIMEOUT_MS, true,
                    &callbackReturnedLate);
    if (st.ok() && ((value & 0x80u) != 0 || value == sentinel)) {
      st = Status::Error(Err::EEPROM_VERIFY_FAILED,
                         "Persistent C0 sentinel was not replaced");
    }
  }
  if (!st.ok()) return !commandStatus.ok() ? commandStatus : st;
  // A read-one callback error is reconciled only by complete sentinel proof.
  return Status::Ok();
}

Status RV3032::cleanupPrimaryCellEnsure(
    uint32_t operationStart, uint8_t control1Before, bool control1Valid,
    bool control1WriteAttempted, bool accessStateVerified,
    uint8_t activeBefore, bool activeValid, uint8_t safeActive, bool safeValid,
    bool safeActiveWriteAmbiguous, bool persistenceTrusted, uint8_t target,
    PrimaryCellConfigurationReport& report,
    bool& callbackReturnedLate) {
  if (!accessStateVerified) {
    if (!control1Valid) {
      return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                           "Cleanup has no verified access-state basis");
    }
    if (!control1WriteAttempted) {
      report.control1After = static_cast<uint8_t>(
          control1Before & cmd::CONTROL1_IMPLEMENTED_MASK);
      report.cleanupVerified = true;
      return Status::Ok();
    }
    const uint8_t originalControl1 = static_cast<uint8_t>(
        control1Before & cmd::CONTROL1_IMPLEMENTED_MASK);
    Status restore = ensureWrite(cmd::REG_CONTROL1, &originalControl1, 1,
                                 operationStart,
                                 PRIMARY_CELL_OPERATION_TIMEOUT_MS, false,
                                 nullptr, &callbackReturnedLate);
    if (!restore.ok()) {
      return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                           "Access-state Control 1 restore failed",
                           restore.detail);
    }
    uint8_t controlCheck = 0;
    restore = ensureRead(cmd::REG_CONTROL1, &controlCheck, 1, operationStart,
                         PRIMARY_CELL_OPERATION_TIMEOUT_MS, false,
                         &callbackReturnedLate);
    if (!restore.ok() ||
        (controlCheck & cmd::CONTROL1_IMPLEMENTED_MASK) != originalControl1) {
      return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                           "Access-state Control 1 proof failed",
                           restore.detail);
    }
    report.control1After = controlCheck;
    report.cleanupVerified = true;
    return Status::Ok();
  }
  uint8_t temp = 0;
  Status st = ensureWaitReady(operationStart, EEPROM_CLEANUP_READY_TIMEOUT_MS,
                              EEPROM_CLEANUP_CHECK_CAP, temp, false,
                              &callbackReturnedLate);
  if (!st.ok()) {
    report.autoRefreshHeldDisabledForSafety =
        !persistenceTrusted && accessStateVerified && safeValid;
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Cleanup could not prove EEPROM idle", st.detail);
  }

  uint8_t activeTarget = 0;
  bool activeTargetAlreadyVerified = false;
  if (persistenceTrusted) {
    activeTarget = target;
  } else if (safeValid) {
    activeTarget = safeActive;
    activeTargetAlreadyVerified = true;
    report.activeAfter = safeActive;
  } else if (safeActiveWriteAmbiguous) {
    uint8_t observedActive = 0;
    st = ensureRead(cmd::REG_ACTIVE_PMU, &observedActive, 1, operationStart,
                    PRIMARY_CELL_OPERATION_TIMEOUT_MS, false,
                    &callbackReturnedLate);
    if (!st.ok()) {
      return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                           "Cleanup could not classify ambiguous PMU write",
                           st.detail);
    }
    activeTarget = static_cast<uint8_t>(
        observedActive & cmd::PMU_PRIMARY_PRESERVE_MASK);
    activeTargetAlreadyVerified =
        (observedActive & cmd::PMU_IMPLEMENTED_MASK) == activeTarget;
    if (activeTargetAlreadyVerified) report.activeAfter = observedActive;
  } else if (activeValid) {
    activeTarget = static_cast<uint8_t>(
        activeBefore & cmd::PMU_PRIMARY_PRESERVE_MASK);
  } else {
    st = ensureRead(cmd::REG_ACTIVE_PMU, &activeTarget, 1, operationStart,
                    PRIMARY_CELL_OPERATION_TIMEOUT_MS, false,
                    &callbackReturnedLate);
    if (!st.ok()) {
      return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                           "Cleanup has no valid PMU value", st.detail);
    }
    activeTarget = static_cast<uint8_t>(
        activeTarget & cmd::PMU_PRIMARY_PRESERVE_MASK);
  }

  uint32_t activeVerifiedAt = 0;
  if (!activeTargetAlreadyVerified) {
    uint8_t activeCheck = 0;
    st = ensureWrite(cmd::REG_ACTIVE_PMU, &activeTarget, 1, operationStart,
                     PRIMARY_CELL_OPERATION_TIMEOUT_MS, false, nullptr,
                     &callbackReturnedLate);
    if (!st.ok()) {
      return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                           "Cleanup PMU write failed", st.detail);
    }
    st = ensureRead(cmd::REG_ACTIVE_PMU, &activeCheck, 1, operationStart,
                    PRIMARY_CELL_OPERATION_TIMEOUT_MS, false,
                    &callbackReturnedLate);
    if (!st.ok() ||
        (activeCheck & cmd::PMU_IMPLEMENTED_MASK) != activeTarget) {
      return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                           "Cleanup PMU verification failed", st.detail);
    }
    report.activeAfter = activeCheck;
  }
  if (persistenceTrusted) {
    report.activeTargetVerified = true;
    activeVerifiedAt = _nowMs();
  }

  if (!control1Valid) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Cleanup has no valid Control 1 value");
  }
  uint8_t controlTarget = static_cast<uint8_t>(
      control1Before & cmd::CONTROL1_IMPLEMENTED_MASK);
  if (persistenceTrusted) {
    controlTarget = static_cast<uint8_t>(controlTarget &
                                         ~cmd::CONTROL1_EERD_MASK);
  } else {
    controlTarget = static_cast<uint8_t>(controlTarget |
                                         cmd::CONTROL1_EERD_MASK);
  }
  st = ensureWrite(cmd::REG_CONTROL1, &controlTarget, 1, operationStart,
                   PRIMARY_CELL_OPERATION_TIMEOUT_MS, false, nullptr,
                   &callbackReturnedLate);
  if (!st.ok()) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Cleanup Control 1 write failed", st.detail);
  }
  uint8_t controlCheck = 0;
  st = ensureRead(cmd::REG_CONTROL1, &controlCheck, 1, operationStart,
                  PRIMARY_CELL_OPERATION_TIMEOUT_MS, false,
                  &callbackReturnedLate);
  if (!st.ok() ||
      (controlCheck & cmd::CONTROL1_IMPLEMENTED_MASK) != controlTarget) {
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Cleanup Control 1 verification failed", st.detail);
  }
  report.control1After = controlCheck;
  report.autoRefreshHeldDisabledForSafety =
      !persistenceTrusted &&
      (controlCheck & cmd::CONTROL1_EERD_MASK) != 0;
  // C0 and Control 1 are now proven. The activation wait below is an
  // electrical settle requirement, not part of access-state cleanup proof.
  report.cleanupVerified = true;
  if (!persistenceTrusted) {
    return Status::Ok();
  }

  const uint32_t settledFor = _nowMs() - activeVerifiedAt;
  if (settledFor < BACKUP_ACTIVATION_LEVEL_MS) {
    st = ensureWait(BACKUP_ACTIVATION_LEVEL_MS - settledFor, operationStart);
    if (!st.ok()) {
      report.failureStage = PrimaryCellFailureStage::SETTLE;
      return st.code == Err::TIMEOUT
          ? st
          : Status::Error(Err::EEPROM_CLEANUP_FAILED,
                          "Primary level-switch settle failed", st.detail);
    }
  }
  return Status::Ok();
}

Status RV3032::processPersistentJob(PersistentOp& op, uint32_t& nowMs, bool& callbackUsed) {
  callbackUsed = false;
  const Status inProgress = Status::Error(Err::IN_PROGRESS, "Persistent job in progress");
  auto isCleanupState = [&]() -> bool {
    return op.state == EepromState::RESTORE_SELECTED_ACTIVE ||
           op.state == EepromState::VERIFY_SELECTED_ACTIVE ||
           op.state == EepromState::RESTORE_ACTIVE ||
           op.state == EepromState::CLEANUP_WAIT_READY ||
           op.state == EepromState::VERIFY_ACTIVE ||
           op.state == EepromState::RESTORE_CONTROL1 ||
           op.state == EepromState::VERIFY_CONTROL1 ||
           op.state == EepromState::SETTLE;
  };
  auto phaseDeadlineApplies = [&]() -> bool {
    return op.state == EepromState::WAIT_READY ||
           op.state == EepromState::POLL_READ1 ||
           op.state == EepromState::READ_DATA1 ||
           op.state == EepromState::POLL_READ2 ||
           op.state == EepromState::READ_DATA2 ||
           op.state == EepromState::WAIT_READY_POST_CMD ||
           op.state == EepromState::CLEANUP_WAIT_READY;
  };
  auto transferBoundary = [&](bool forwardWrite) -> uint32_t {
    uint32_t boundary = op.deadlineActive
        ? op.deadlineMs
        : nowMs + _config.i2cTimeoutMs + 1U;
    if (phaseDeadlineApplies()) {
      boundary = earlierDeadline(
          nowMs, boundary, op.phaseDeadlineMs);
    }
    if (forwardWrite && !op.writeAttempted && !isCleanupState() &&
        op.mutationCutoffActive) {
      boundary = earlierDeadline(nowMs, boundary, op.mutationCutoffMs);
    }
    return boundary;
  };
  auto readPersistent = [&](uint8_t reg, uint8_t* data,
                            size_t len) -> Status {
    uint32_t boundary = transferBoundary(false);
    if (op.state == EepromState::POLL_READ1 ||
        op.state == EepromState::POLL_READ2) {
      // Ready is followed by a data read in this same phase. Leave at least
      // one millisecond for that callback plus the strict deadline margin.
      // Without a clock hook each callback consumes its entire timeout;
      // giving the ready read all remaining time makes proof impossible.
      uint32_t remainingMs = 0;
      boundary = remainingBefore(nowMs, boundary, remainingMs) && remainingMs > 2U
          ? boundary - 2U : nowMs;
    }
    const TimedTransferResult result =
        readRegsBefore(reg, data, len, nowMs, boundary);
    callbackUsed = result.callbackInvoked;
    return result.status;
  };
  auto writePersistent = [&](uint8_t reg, const uint8_t* data,
                             size_t len) -> Status {
    const TimedTransferResult result =
        writeRegsBefore(reg, data, len, nowMs, transferBoundary(true));
    callbackUsed = result.callbackInvoked;
    return result.status;
  };
  auto shouldRestoreSelectedActive = [&]() -> bool {
    return op.queueOwned &&
        op.safeC0Verified &&
        op.address > cmd::REG_ACTIVE_PMU &&
        op.address <= cmd::REG_ACTIVE_TREFERENCE1;
  };
  auto beginActiveRestore = [&]() {
    op.state = shouldRestoreSelectedActive()
        ? EepromState::RESTORE_SELECTED_ACTIVE
        : EepromState::RESTORE_ACTIVE;
  };
  auto rememberOperationFailure = [&](const Status& st) {
    if (!st.ok() && op.operationStatus.ok()) {
      op.operationStatus = st;
    }
  };
  auto beginCleanup = [&]() {
    // Entering the cleanup owner makes final access-state proof mandatory,
    // even when the original Control 1 already had EERD set and no forward
    // write was needed.  This latch also preserves semantic cleanup-failure
    // precedence if a cleanup callback is late or cannot be dispatched.
    op.cleanupRequired = true;
    op.readyChecks = 0;
    op.notBeforeMs = 0;
    op.phaseDeadlineMs =
        nowMs + EEPROM_CLEANUP_READY_TIMEOUT_MS;
    op.state = op.control1Valid
        ? EepromState::CLEANUP_WAIT_READY
        : EepromState::RESTORE_ACTIVE;
  };
  auto rememberFailure = [&](const Status& st) {
    rememberOperationFailure(st);
    beginCleanup();
  };
  auto rememberCleanupFailure = [&](const Status& st,
                                    bool proofStillPossible) {
    if (!st.ok() && op.cleanupStatus.ok()) {
      op.cleanupStatus = st;
    }
    if (!proofStillPossible) op.accessProofPossible = false;
  };
  auto finishOperation = [&](const Status& st) -> Status {
    rememberOperationFailure(st);
    exposePersistentEvidence(op);
    return op.operationStatus;
  };
  auto finishCleanupFailure = [&](const Status& st) -> Status {
    rememberCleanupFailure(st, false);
    op.readResult.cleanupVerified = false;
    op.writeReport.cleanupVerified = false;
    _persistentAccessStateUnproven = true;
    exposePersistentEvidence(op);
    return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                         "Persistent access cleanup failed",
                         op.cleanupStatus.detail);
  };
  auto currentAddress = [&]() -> uint8_t {
    return static_cast<uint8_t>(op.address +
                                op.index);
  };
  auto nextByteOrCleanup = [&]() {
    ++op.index;
    op.writeAttempted = false;
    if (op.index >= op.length) {
      beginActiveRestore();
    } else {
      op.state = EepromState::WRITE_ADDR;
    }
  };

  const bool cleanupState = isCleanupState();
  if (!cleanupState && !op.writeAttempted &&
      op.mutationCutoffActive &&
      hasDeadlinePassed(nowMs, op.mutationCutoffMs)) {
    const Status cutoff = Status::Error(
        Err::TIMEOUT, "Persistent operation cleanup reserve reached");
    if (op.cleanupRequired) {
      rememberFailure(cutoff);
      return inProgress;
    }
    // No device state has changed, so there is nothing to clean up. Do not
    // invent C0/Control 1 restore writes after the reserved interval begins.
    return finishOperation(cutoff);
  }

  switch (op.state) {
    case EepromState::READ_CONTROL1: {
      Status st = readPersistent(cmd::REG_CONTROL1, &op.control1, 1);
      if (!st.ok()) {
        if (op.cleanupRequired) {
          rememberFailure(st);
          return inProgress;
        }
        return finishOperation(st);
      }
      op.control1Valid = true;
      if ((op.control1 & cmd::CONTROL1_EERD_MASK) != 0) {
        // Merely observing a leaked access mode creates a cleanup obligation.
        // Otherwise a deadline before VERIFY_EERD would report a plain timeout
        // while leaving the known EERD=1 state unreported.
        op.cleanupRequired = true;
      }
      op.state = EepromState::ENABLE_EERD;
      return inProgress;
    }
    case EepromState::ENABLE_EERD: {
      const uint8_t desired = static_cast<uint8_t>(
          (op.control1 & cmd::CONTROL1_IMPLEMENTED_MASK) |
          cmd::CONTROL1_EERD_MASK);
      if ((op.control1 & cmd::CONTROL1_IMPLEMENTED_MASK) == desired) {
        op.state = EepromState::VERIFY_EERD;
        return inProgress;
      }
      Status st = writePersistent(cmd::REG_CONTROL1, &desired, 1);
      if (callbackUsed) op.cleanupRequired = true;
      if (!st.ok()) {
        // A failed mutating callback may still have reached the device.  Once
        // Control 1 is known, every such ambiguity must take the bounded
        // restore-and-verify path instead of returning with EERD possibly set.
        if (op.cleanupRequired) {
          rememberFailure(st);
          return inProgress;
        }
        return finishOperation(st);
      }
      op.state = EepromState::VERIFY_EERD;
      return inProgress;
    }
    case EepromState::VERIFY_EERD: {
      uint8_t value = 0;
      Status st = readPersistent(cmd::REG_CONTROL1, &value, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      const uint8_t desired = static_cast<uint8_t>(
          (op.control1 & cmd::CONTROL1_IMPLEMENTED_MASK) |
          cmd::CONTROL1_EERD_MASK);
      if ((value & cmd::CONTROL1_IMPLEMENTED_MASK) != desired) {
        rememberFailure(Status::Error(Err::EEPROM_VERIFY_FAILED,
                                      "EERD enable verification failed"));
        return inProgress;
      }
      // Access mode is now positively known to require eventual cleanup even
      // when EERD was already set before this operation and no write occurred.
      op.cleanupRequired = true;
      op.state = EepromState::WAIT_READY;
      op.readyChecks = 0;
      op.phaseDeadlineMs = nowMs + EEPROM_READY_TIMEOUT_MS;
      return inProgress;
    }
    case EepromState::WAIT_READY: {
      if (op.readyChecks != 0 &&
          !hasDeadlinePassed(nowMs, op.notBeforeMs)) {
        return inProgress;
      }
      if (hasDeadlinePassed(nowMs, op.phaseDeadlineMs)) {
        rememberFailure(Status::Error(Err::TIMEOUT,
                                      "EEPROM ready phase deadline reached"));
        return inProgress;
      }
      uint8_t temp = 0;
      Status st = readPersistent(cmd::REG_TEMP_LSB, &temp, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      if ((temp & cmd::EEPROM_BUSY_MASK) != 0) {
        if (++op.readyChecks >= EEPROM_READY_CHECK_CAP) {
          rememberFailure(Status::Error(Err::TIMEOUT,
                                        "EEPROM ready check cap reached"));
          return inProgress;
        }
        op.notBeforeMs = nowMs + EEPROM_BUSY_POLL_INTERVAL_MS;
        return inProgress;
      }
      op.state = EepromState::READ_ACTIVE_C0;
      return inProgress;
    }
    case EepromState::READ_ACTIVE_C0: {
      Status st = readPersistent(cmd::REG_ACTIVE_PMU, &op.activeC0, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      op.activeC0Valid = true;
      op.safeC0 = static_cast<uint8_t>(
          op.activeC0 & cmd::PMU_PRIMARY_PRESERVE_MASK);
      op.state = EepromState::WRITE_SAFE_C0;
      return inProgress;
    }
    case EepromState::WRITE_SAFE_C0:
      if ((op.activeC0 & cmd::PMU_IMPLEMENTED_MASK) ==
          op.safeC0) {
        op.state = EepromState::VERIFY_SAFE_C0;
        return inProgress;
      }
      {
        Status st = writePersistent(cmd::REG_ACTIVE_PMU, &op.safeC0, 1);
        if (callbackUsed) op.cleanupRequired = true;
        if (!st.ok()) {
          if (op.cleanupRequired) {
            rememberFailure(st);
            return inProgress;
          }
          return finishOperation(st);
        }
      }
      op.state = EepromState::VERIFY_SAFE_C0;
      return inProgress;
    case EepromState::VERIFY_SAFE_C0: {
      uint8_t value = 0;
      Status st = readPersistent(cmd::REG_ACTIVE_PMU, &value, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      if ((value & cmd::PMU_IMPLEMENTED_MASK) != op.safeC0) {
        rememberFailure(Status::Error(Err::EEPROM_VERIFY_FAILED,
                                      "Safe PMU verification failed"));
        return inProgress;
      }
      op.safeC0Verified = true;
      op.state = EepromState::WRITE_ADDR;
      return inProgress;
    }
    case EepromState::WRITE_ADDR: {
      const uint8_t address = currentAddress();
      Status st = writePersistent(cmd::REG_EE_ADDRESS, &address, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      op.state = EepromState::VERIFY_ADDR;
      return inProgress;
    }
    case EepromState::VERIFY_ADDR: {
      uint8_t value = 0;
      Status st = readPersistent(cmd::REG_EE_ADDRESS, &value, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      if (value != currentAddress()) {
        rememberFailure(Status::Error(Err::EEPROM_VERIFY_FAILED,
                                      "EEPROM address staging mismatch"));
        return inProgress;
      }
      op.state = EepromState::WRITE_SENTINEL1;
      return inProgress;
    }
    case EepromState::WRITE_SENTINEL1:
      op.sentinel = cmd::PERSISTENT_READ_SENTINEL;
      {
        Status st = writePersistent(cmd::REG_EE_DATA, &op.sentinel, 1);
        if (!st.ok()) {
          rememberFailure(st);
          return inProgress;
        }
      }
      op.state = EepromState::VERIFY_SENTINEL1;
      return inProgress;
    case EepromState::VERIFY_SENTINEL1: {
      uint8_t value = 0;
      Status st = readPersistent(cmd::REG_EE_DATA, &value, 1);
      if (!st.ok() || value != op.sentinel) {
        rememberFailure(st.ok() ? Status::Error(Err::EEPROM_VERIFY_FAILED,
                                                 "EEPROM sentinel staging mismatch") : st);
        return inProgress;
      }
      op.state = EepromState::PRE_READ_BUSY1;
      return inProgress;
    }
    case EepromState::PRE_READ_BUSY1:
    case EepromState::PRE_READ_BUSY2: {
      uint8_t temp = 0;
      Status st = readPersistent(cmd::REG_TEMP_LSB, &temp, 1);
      if (!st.ok() || (temp & cmd::EEPROM_BUSY_MASK) != 0) {
        rememberFailure(st.ok() ? Status::Error(Err::BUSY,
                                                 "EEPROM busy before read-one") : st);
        return inProgress;
      }
      op.state = (op.state == EepromState::PRE_READ_BUSY1)
          ? EepromState::READ_CMD1 : EepromState::READ_CMD2;
      return inProgress;
    }
    case EepromState::READ_CMD1:
    case EepromState::READ_CMD2: {
      const bool second = op.state == EepromState::READ_CMD2;
      const uint8_t command = cmd::EEPROM_CMD_READ_ONE;
      Status st = writePersistent(cmd::REG_EE_COMMAND, &command, 1);
      if (callbackUsed) op.cleanupRequired = true;
      if (!callbackUsed && !st.ok()) {
        if (op.cleanupRequired) {
          rememberFailure(st);
          return inProgress;
        }
        return finishOperation(st);
      }
      // A dispatched READ_ONE is never replayed. Preserve its callback
      // failure while direct persistent proof reconciles the content.
      rememberOperationFailure(st);
      const uint32_t commandCompletedMs = nowMs;
      op.notBeforeMs =
          commandCompletedMs + EEPROM_READ_SETTLE_MS;
      op.readyChecks = 0;
      op.phaseDeadlineMs =
          commandCompletedMs + EEPROM_READ_TIMEOUT_MS;
      op.state = second ? EepromState::WAIT_READ2
                                    : EepromState::WAIT_READ1;
      return inProgress;
    }
    case EepromState::WAIT_READ1:
    case EepromState::WAIT_READ2:
      if (!hasDeadlinePassed(nowMs, op.notBeforeMs)) {
        return inProgress;
      }
      op.state = (op.state == EepromState::WAIT_READ1)
          ? EepromState::POLL_READ1 : EepromState::POLL_READ2;
      return inProgress;
    case EepromState::POLL_READ1:
    case EepromState::POLL_READ2: {
      const bool second = op.state == EepromState::POLL_READ2;
      if (hasDeadlinePassed(nowMs, op.phaseDeadlineMs)) {
        rememberFailure(Status::Error(Err::TIMEOUT,
                                      "EEPROM read-one phase deadline reached"));
        return inProgress;
      }
      uint8_t temp = 0;
      Status st = readPersistent(cmd::REG_TEMP_LSB, &temp, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      if ((temp & cmd::EEPROM_BUSY_MASK) != 0) {
        if (++op.readyChecks >= EEPROM_READ_CHECK_CAP) {
          rememberFailure(Status::Error(Err::TIMEOUT,
                                        "EEPROM read-one check cap reached"));
          return inProgress;
        }
        op.notBeforeMs = nowMs + EEPROM_BUSY_POLL_INTERVAL_MS;
        op.state = second ? EepromState::WAIT_READ2
                                      : EepromState::WAIT_READ1;
        return inProgress;
      }
      op.state = second ? EepromState::READ_DATA2
                                    : EepromState::READ_DATA1;
      return inProgress;
    }
    case EepromState::READ_DATA1: {
      Status st = readPersistent(cmd::REG_EE_DATA, &op.firstRead, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      op.sentinel = static_cast<uint8_t>(
          op.firstRead ^ 0xFFu);
      op.state = EepromState::WRITE_SENTINEL2;
      return inProgress;
    }
    case EepromState::WRITE_SENTINEL2:
      {
        Status st = writePersistent(cmd::REG_EE_DATA, &op.sentinel, 1);
        if (!st.ok()) {
          rememberFailure(st);
          return inProgress;
        }
      }
      op.state = EepromState::VERIFY_SENTINEL2;
      return inProgress;
    case EepromState::VERIFY_SENTINEL2: {
      uint8_t value = 0;
      Status st = readPersistent(cmd::REG_EE_DATA, &value, 1);
      if (!st.ok() || value != op.sentinel) {
        rememberFailure(st.ok() ? Status::Error(Err::EEPROM_VERIFY_FAILED,
                                                 "Second sentinel staging mismatch") : st);
        return inProgress;
      }
      op.state = EepromState::PRE_READ_BUSY2;
      return inProgress;
    }
    case EepromState::READ_DATA2: {
      uint8_t value = 0;
      Status st = readPersistent(cmd::REG_EE_DATA, &value, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      if (value != op.firstRead || value == op.sentinel) {
        rememberFailure(Status::Error(Err::EEPROM_VERIFY_FAILED,
                                      "Persistent two-read proof failed"));
        return inProgress;
      }
      if (!op.writeMode) {
        op.readResult.data[op.index] = value;
        ++op.readResult.length;
        if (op.readResult.length == op.length) {
          op.readResult.persistentVerified = true;
        }
        nextByteOrCleanup();
        return inProgress;
      }
      const uint8_t desired = op.data[op.index];
      if (op.writeAttempted && value != desired) {
        rememberFailure(Status::Error(
            Err::EEPROM_VERIFY_FAILED,
            "User EEPROM durable readback mismatch"));
        return inProgress;
      }
      if (op.writeAttempted || value == desired) {
        ++op.writeReport.completedBytes;
        ++op.writeReport.durablyVerifiedBytes;
        if (!op.operationStatus.ok()) {
          beginActiveRestore();
          return inProgress;
        }
        nextByteOrCleanup();
        return inProgress;
      }
      if (!op.operationStatus.ok()) {
        beginActiveRestore();
        return inProgress;
      }
      op.desired = desired;
      op.state = EepromState::CLEAR_EEF;
      return inProgress;
    }
    case EepromState::CLEAR_EEF: {
      const uint8_t value = cmd::EEPROM_CLEAR_EEF_VALUE;
      Status st = writePersistent(cmd::REG_TEMP_LSB, &value, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      op.state = EepromState::VERIFY_EEF;
      return inProgress;
    }
    case EepromState::VERIFY_EEF: {
      uint8_t temp = 0;
      Status st = readPersistent(cmd::REG_TEMP_LSB, &temp, 1);
      if (!st.ok() || (temp & (cmd::EEPROM_BUSY_MASK | cmd::EEPROM_EEF_MASK)) != 0) {
        rememberFailure(st.ok() ? Status::Error(Err::EEPROM_WRITE_FAILED,
                                                 "EEPROM not ready for write-one") : st);
        return inProgress;
      }
      op.state = EepromState::WRITE_DATA;
      return inProgress;
    }
    case EepromState::WRITE_DATA:
      {
        Status st = writePersistent(cmd::REG_EE_DATA, &op.desired, 1);
        if (!st.ok()) {
          rememberFailure(st);
          return inProgress;
        }
      }
      op.state = EepromState::VERIFY_DATA;
      return inProgress;
    case EepromState::VERIFY_DATA: {
      uint8_t value = 0;
      Status st = readPersistent(cmd::REG_EE_DATA, &value, 1);
      if (!st.ok() || value != op.desired) {
        rememberFailure(st.ok() ? Status::Error(Err::EEPROM_VERIFY_FAILED,
                                                 "EEPROM data staging mismatch") : st);
        return inProgress;
      }
      op.state = EepromState::WAIT_READY_PRE_CMD;
      return inProgress;
    }
    case EepromState::WAIT_READY_PRE_CMD: {
      uint8_t temp = 0;
      Status st = readPersistent(cmd::REG_TEMP_LSB, &temp, 1);
      if (!st.ok() || (temp & cmd::EEPROM_BUSY_MASK) != 0) {
        rememberFailure(st.ok() ? Status::Error(Err::BUSY,
                                                 "EEPROM busy before write-one") : st);
        return inProgress;
      }
      op.state = EepromState::WRITE_CMD;
      return inProgress;
    }
    case EepromState::WRITE_CMD: {
      const uint8_t command = cmd::EEPROM_CMD_WRITE_ONE;
      const TimedTransferResult transfer = writeRegsBefore(
          cmd::REG_EE_COMMAND, &command, 1, nowMs, transferBoundary(true));
      callbackUsed = transfer.callbackInvoked;
      op.writeAttempted = transfer.callbackInvoked;
      if (!transfer.callbackInvoked) {
        if (op.cleanupRequired) {
          rememberFailure(transfer.status);
          return inProgress;
        }
        return finishOperation(transfer.status);
      }
      op.cleanupRequired = true;
      rememberOperationFailure(transfer.status);
      // Never resend this may-have-committed command. Later READ_ONE proof
      // determines durability regardless of the effective callback status.
      const uint32_t commandCompletedMs = nowMs;
      op.notBeforeMs =
          commandCompletedMs + EEPROM_WRITE_SETTLE_MS;
      op.readyChecks = 0;
      op.phaseDeadlineMs =
          op.notBeforeMs + _config.eepromTimeoutMs;
      op.state = EepromState::WAIT_WRITE_SETTLE;
      return inProgress;
    }
    case EepromState::WAIT_WRITE_SETTLE:
      if (!hasDeadlinePassed(nowMs, op.notBeforeMs)) {
        return inProgress;
      }
      op.state = EepromState::WAIT_READY_POST_CMD;
      return inProgress;
    case EepromState::WAIT_READY_POST_CMD: {
      if (hasDeadlinePassed(nowMs, op.phaseDeadlineMs)) {
        rememberFailure(Status::Error(Err::TIMEOUT,
                                      "EEPROM write-one phase deadline reached"));
        return inProgress;
      }
      uint8_t temp = 0;
      Status st = readPersistent(cmd::REG_TEMP_LSB, &temp, 1);
      if (!st.ok()) {
        rememberFailure(st);
        return inProgress;
      }
      if ((temp & cmd::EEPROM_BUSY_MASK) != 0) {
        const uint16_t checkCap = static_cast<uint16_t>(
            _config.eepromTimeoutMs + 1U);
        if (++op.readyChecks >= checkCap) {
          rememberFailure(Status::Error(Err::TIMEOUT,
                                        "EEPROM write-one check cap reached"));
          return inProgress;
        }
        op.notBeforeMs = nowMs + EEPROM_BUSY_POLL_INTERVAL_MS;
        op.state = EepromState::WAIT_WRITE_SETTLE;
        return inProgress;
      }
      if ((temp & cmd::EEPROM_EEF_MASK) != 0) {
        rememberOperationFailure(Status::Error(
            Err::EEPROM_WRITE_FAILED,
            "EEPROM write-one reported EEF"));
        // EEF is failure evidence, not content evidence. Continue through the
        // adaptive direct READ_ONE proof so a may-have-committed command is
        // reconciled without ever being resent.
      }
      op.state = EepromState::WRITE_ADDR;
      return inProgress;
    }
    case EepromState::CLEANUP_WAIT_READY: {
      // A transport error here is not a deadline: budget remains, so one
      // transient failure on this EEbusy read must not abandon the chip with
      // EERD=1 and a safe-access C0 (BSM=00) still installed, which would
      // leave automatic refresh and backup switchover disabled with no
      // in-library repair. EEbusy gates only EECMD dispatch, while the
      // remaining cleanup states write ordinary RAM registers, so record the
      // cleanup failure and still restore the active mirror and Control 1.
      // The restore states tolerate further failures and the latched cleanup
      // status keeps terminal EEPROM_CLEANUP_FAILED precedence.
      if (op.readyChecks != 0 &&
          !hasDeadlinePassed(nowMs, op.notBeforeMs)) {
        return inProgress;
      }
      if (hasDeadlinePassed(nowMs, op.phaseDeadlineMs) ||
          op.readyChecks >= EEPROM_CLEANUP_CHECK_CAP) {
        // Only the busy-wait phase ended. Direct C0/Control 1 restoration
        // needs no EEbusy clearance and retains its whole-operation reserve.
        rememberCleanupFailure(Status::Error(
            Err::TIMEOUT,
            "EEPROM busy during cleanup"), true);
        beginActiveRestore();
        return inProgress;
      }
      uint8_t temp = 0;
      Status st = readPersistent(cmd::REG_TEMP_LSB, &temp, 1);
      if (!st.ok()) {
        // EEbusy gates EEPROM commands, not the ordinary C0/Control 1 restore
        // that follows. Preserve the read failure, but allow exact final
        // readback to prove the access state.
        rememberCleanupFailure(st, true);
        beginActiveRestore();
        return inProgress;
      }
      if ((temp & cmd::EEPROM_BUSY_MASK) != 0) {
        ++op.readyChecks;
        op.notBeforeMs =
            nowMs + EEPROM_BUSY_POLL_INTERVAL_MS;
        return inProgress;
      }
      beginActiveRestore();
      return inProgress;
    }
    case EepromState::RESTORE_SELECTED_ACTIVE: {
      const uint8_t desired = op.data[0];
      Status st = writePersistent(op.address, &desired, 1);
      rememberCleanupFailure(st, true);
      op.state = EepromState::VERIFY_SELECTED_ACTIVE;
      return inProgress;
    }
    case EepromState::VERIFY_SELECTED_ACTIVE: {
      uint8_t value = 0;
      Status st = readPersistent(op.address, &value, 1);
      if (!st.ok()) {
        rememberCleanupFailure(st, true);
      } else if (value != op.data[0]) {
        rememberCleanupFailure(Status::Error(
            Err::EEPROM_VERIFY_FAILED,
            "Selected active mirror cleanup verification failed"), true);
      }
      op.state = EepromState::RESTORE_ACTIVE;
      return inProgress;
    }
    case EepromState::RESTORE_ACTIVE:
      if (!op.activeC0Valid) {
        op.state = EepromState::RESTORE_CONTROL1;
        return inProgress;
      }
      {
        const bool restoreQueuedC0 =
            op.queueOwned &&
            op.safeC0Verified &&
            op.address == cmd::REG_ACTIVE_PMU;
        const uint8_t value = static_cast<uint8_t>(
            (restoreQueuedC0 ? op.data[0]
                             : op.activeC0) &
            cmd::PMU_IMPLEMENTED_MASK);
        Status st = writePersistent(cmd::REG_ACTIVE_PMU, &value, 1);
        rememberCleanupFailure(st, true);
      }
      op.state = EepromState::VERIFY_ACTIVE;
      return inProgress;
    case EepromState::VERIFY_ACTIVE: {
      uint8_t value = 0;
      Status st = readPersistent(cmd::REG_ACTIVE_PMU, &value, 1);
      const bool restoreQueuedC0 =
          op.queueOwned &&
          op.safeC0Verified &&
          op.address == cmd::REG_ACTIVE_PMU;
      const uint8_t expected = static_cast<uint8_t>(
          (restoreQueuedC0 ? op.data[0]
                           : op.activeC0) &
          cmd::PMU_IMPLEMENTED_MASK);
      if (!st.ok()) {
        rememberCleanupFailure(st, false);
      } else if ((value & cmd::PMU_IMPLEMENTED_MASK) != expected) {
        rememberCleanupFailure(Status::Error(
            Err::EEPROM_VERIFY_FAILED,
            "Active PMU cleanup verification failed"), false);
      }
      op.state = EepromState::RESTORE_CONTROL1;
      return inProgress;
    }
    case EepromState::RESTORE_CONTROL1:
      if (!op.control1Valid) {
        return finishCleanupFailure(Status::Error(
            Err::INTERNAL_STATE_ERROR,
            "Control 1 cleanup evidence unavailable"));
      }
      {
        const uint8_t value = static_cast<uint8_t>(
            (op.control1 & cmd::CONTROL1_IMPLEMENTED_MASK) &
            ~cmd::CONTROL1_EERD_MASK);
        Status st = writePersistent(cmd::REG_CONTROL1, &value, 1);
        rememberCleanupFailure(st, true);
      }
      op.state = EepromState::VERIFY_CONTROL1;
      return inProgress;
    case EepromState::VERIFY_CONTROL1: {
      uint8_t value = 0;
      Status st = readPersistent(cmd::REG_CONTROL1, &value, 1);
      const uint8_t expected = static_cast<uint8_t>(
          (op.control1 & cmd::CONTROL1_IMPLEMENTED_MASK) &
          ~cmd::CONTROL1_EERD_MASK);
      if (!st.ok()) {
        rememberCleanupFailure(st, false);
      } else if ((value & cmd::CONTROL1_IMPLEMENTED_MASK) != expected) {
        rememberCleanupFailure(Status::Error(
            Err::EEPROM_VERIFY_FAILED,
            "Control 1 cleanup verification failed"), false);
      } else if (op.accessProofPossible) {
        op.readResult.cleanupVerified = true;
        op.writeReport.cleanupVerified = true;
        op.cleanupRequired = false;
      }
      op.notBeforeMs = nowMs + BACKUP_ACTIVATION_LEVEL_MS;
      op.state = EepromState::SETTLE;
      return inProgress;
    }
    case EepromState::SETTLE:
      if (!hasDeadlinePassed(nowMs, op.notBeforeMs)) {
        return inProgress;
      }
      exposePersistentEvidence(op);
      if (!op.cleanupStatus.ok()) {
        // Preserve the original callback failure, but do not require recovery
        // when the subsequent readback conclusively proved EERD/C0 cleanup.
        if (op.cleanupRequired) {
          _persistentAccessStateUnproven = true;
        }
        return Status::Error(Err::EEPROM_CLEANUP_FAILED,
                             "Persistent access cleanup failed",
                             op.cleanupStatus.detail);
      }
      return op.operationStatus;
    case EepromState::IDLE:
    default:
      {
        const Status internal = Status::Error(
            Err::INTERNAL_STATE_ERROR, "Impossible persistent job state",
            static_cast<int32_t>(op.state));
        if (cleanupState) {
          return finishCleanupFailure(internal);
        }
        if (op.cleanupRequired) {
          rememberFailure(internal);
          return inProgress;
        }
        return finishOperation(internal);
      }
  }
}

Status RV3032::processEeprom(uint32_t now_ms, uint8_t maxInstructions, uint8_t& instructionsUsed) {
  instructionsUsed = 0;
  auto latchItemEvidence = [&]() {
    if (_eepromOperationStatus.ok() &&
        !_eeprom.persistent.operationStatus.ok()) {
      _eepromOperationStatus = _eeprom.persistent.operationStatus;
    }
    if (_eepromCleanupStatus.ok() &&
        !_eeprom.persistent.cleanupStatus.ok()) {
      _eepromCleanupStatus = _eeprom.persistent.cleanupStatus;
    }
  };
  if (!_config.enableEepromWrites) {
    _eeprom = EepromOp{};
    return getEepromStatus();
  }

  if (maxInstructions == 0) {
    return isEepromBusy() ? Status::Error(Err::IN_PROGRESS, "EEPROM update in progress")
                          : getEepromStatus();
  }

  uint32_t currentNowMs = now_ms;
  while (instructionsUsed < maxInstructions) {
    if (_config.nowMs != nullptr) {
      const uint32_t observedNowMs = _nowMs();
      if (static_cast<int32_t>(observedNowMs - currentNowMs) > 0) {
        currentNowMs = observedNowMs;
      }
    }
    if (_eeprom.persistent.state == EepromState::IDLE) {
      uint8_t nextReg = 0;
      uint8_t nextValue = 0;
      if (!eepromQueuePop(nextReg, nextValue)) {
        return getEepromStatus();
      }
      _eeprom.reg = nextReg;
      _eeprom.value = nextValue;
      _eeprom.persistent = PersistentOp{};
      _eeprom.persistent.state = EepromState::READ_CONTROL1;
      _eeprom.persistent.address = _eeprom.reg;
      _eeprom.persistent.length = 1;
      _eeprom.persistent.writeMode = true;
      _eeprom.persistent.queueOwned = true;
      _eeprom.persistent.data[0] = _eeprom.value;
      const uint32_t cleanupReserveMs = persistentPostWriteReserveMs(
          _config.i2cTimeoutMs, _config.eepromTimeoutMs);
      const uint32_t operationTimeoutMs = genericEepromOperationTimeoutMs(
          _config.i2cTimeoutMs, _config.eepromTimeoutMs);
      _eeprom.persistent.deadlineMs =
          currentNowMs + operationTimeoutMs;
      _eeprom.persistent.mutationCutoffMs = currentNowMs +
          (operationTimeoutMs - cleanupReserveMs);
      _eeprom.persistent.deadlineActive = true;
      _eeprom.persistent.mutationCutoffActive = true;
    }

    PersistentOp& op = _eeprom.persistent;
    if (op.deadlineActive &&
        hasDeadlinePassed(currentNowMs, op.deadlineMs)) {
      Status terminal = Status::Error(Err::TIMEOUT,
                                      "EEPROM queue deadline expired");
      if (op.cleanupRequired) {
        if (op.cleanupStatus.ok()) {
          op.cleanupStatus = Status::Error(
              Err::TIMEOUT,
              "EEPROM queue deadline expired before cleanup proof");
        }
        terminal = Status::Error(
            Err::EEPROM_CLEANUP_FAILED,
            "EEPROM queue deadline expired before cleanup proof");
        _persistentAccessStateUnproven = true;
      } else if (op.operationStatus.ok()) {
        op.operationStatus = terminal;
      }
      latchItemEvidence();
      ++_eepromWriteFailures;
      // No callback is permitted at or after the whole-item deadline.  If the
      // caller starved the reserved cleanup interval, the device access state
      // is unverified; never continue into another admitted queue item.
      _eeprom = EepromOp{};
      return terminal;
    }

    bool callbackUsed = false;
    Status st = processPersistentJob(op, currentNowMs, callbackUsed);
    if (callbackUsed) {
      ++instructionsUsed;
    }
    if (op.deadlineActive &&
        hasDeadlinePassed(currentNowMs, op.deadlineMs)) {
      Status terminal = st;
      if (op.cleanupRequired) {
        if (op.cleanupStatus.ok()) {
          op.cleanupStatus = st.ok() || st.inProgress()
              ? Status::Error(
                    Err::TIMEOUT,
                    "EEPROM callback crossed deadline before cleanup proof")
              : st;
        }
        terminal = Status::Error(
            Err::EEPROM_CLEANUP_FAILED,
            "EEPROM callback crossed deadline before cleanup proof");
        _persistentAccessStateUnproven = true;
      } else if (st.ok() || st.inProgress()) {
        terminal = Status::Error(Err::TIMEOUT,
                                 "EEPROM callback crossed item deadline");
        if (op.operationStatus.ok()) {
          op.operationStatus = terminal;
        }
      }
      latchItemEvidence();
      ++_eepromWriteFailures;
      _eeprom = EepromOp{};
      return terminal;
    }
    if (st.inProgress()) {
      if (!callbackUsed) return st;
      continue;
    }

    latchItemEvidence();
    if (st.ok()) {
      ++_eepromWriteCount;
    } else {
      ++_eepromWriteFailures;
    }
    if (op.cleanupRequired) {
      // Missing cleanup proof means C0/Control 1 is not proven. Cancel later
      // queue entries instead of issuing more device commands. A callback
      // error reconciled by final readback remains observable but does not
      // falsely latch this state or discard later queue entries.
      _persistentAccessStateUnproven = true;
      _eeprom = EepromOp{};
      return eepromTerminalStatus();
    }
    _eeprom.persistent = PersistentOp{};
    if (!st.ok()) {
      // Preserve ordinary remaining items, but expose this exact failure at
      // the item boundary instead of letting a later success hide it.
      return st;
    }
    if (instructionsUsed >= maxInstructions) break;
  }

  return isEepromBusy() ? Status::Error(Err::IN_PROGRESS, "EEPROM update in progress")
                        : getEepromStatus();
}

bool RV3032::eepromQueueContains(uint8_t reg, uint8_t value) const {
  // Coalesce only against the newest pending value for this address. An older
  // matching entry followed by a different value must not discard a request
  // that changes the final desired state back to the older value.
  for (uint8_t i = _eeprom.queueCount; i > 0; --i) {
    const uint8_t index = static_cast<uint8_t>(
        (_eeprom.queueTail + i - 1U) % kEepromQueueSize);
    if (_eeprom.queue[index].reg == reg) {
      return _eeprom.queue[index].value == value;
    }
  }
  if (_eeprom.persistent.state != EepromState::IDLE && _eeprom.reg == reg) {
    return _eeprom.value == value;
  }
  return false;
}

bool RV3032::eepromQueuePush(uint8_t reg, uint8_t value) {
  if (_persistentAccessStateUnproven) {
    return false;
  }
  if (eepromQueueContains(reg, value)) {
    return true;
  }
  if (_eeprom.queueCount >= kEepromQueueSize) {
    return false;  // Queue full
  }
  if (_eeprom.persistent.state == EepromState::IDLE &&
      _eeprom.queueCount == 0) {
    _eepromOperationStatus = Status::Ok();
    _eepromCleanupStatus = Status::Ok();
  }
  
  _eeprom.queue[_eeprom.queueHead].reg = reg;
  _eeprom.queue[_eeprom.queueHead].value = value;
  _eeprom.queueHead = (_eeprom.queueHead + 1) % kEepromQueueSize;
  _eeprom.queueCount++;
  return true;
}

bool RV3032::eepromQueuePop(uint8_t& reg, uint8_t& value) {
  if (_eeprom.queueCount == 0) {
    return false;  // Queue empty
  }
  
  reg = _eeprom.queue[_eeprom.queueTail].reg;
  value = _eeprom.queue[_eeprom.queueTail].value;
  _eeprom.queueTail = (_eeprom.queueTail + 1) % kEepromQueueSize;
  _eeprom.queueCount--;
  return true;
}

Status RV3032::readEepromFlags(bool& busy, bool& failed) {
  // EEPROM busy and error flags are in Temperature LSBs register (0x0E).
  uint8_t tempLsb = 0;
  Status st = readRegister(cmd::REG_TEMP_LSB, tempLsb);
  if (!st.ok()) {
    return st;
  }
  busy = ((tempLsb & (1u << cmd::EEPROM_BUSY_BIT)) != 0);
  failed = ((tempLsb & (1u << cmd::EEPROM_ERROR_BIT)) != 0);
  return Status::Ok();
}

// ===== Conversion Helper Functions =====

StatusFlags RV3032::decodeStatusFlags(uint8_t raw) {
  StatusFlags flags{};
  flags.tempHigh = (raw & (1u << cmd::STATUS_THF_BIT)) != 0;
  flags.tempLow = (raw & (1u << cmd::STATUS_TLF_BIT)) != 0;
  flags.update = (raw & (1u << cmd::STATUS_UF_BIT)) != 0;
  flags.timer = (raw & (1u << cmd::STATUS_TF_BIT)) != 0;
  flags.alarm = (raw & (1u << cmd::STATUS_AF_BIT)) != 0;
  flags.event = (raw & (1u << cmd::STATUS_EVF_BIT)) != 0;
  flags.powerOnReset = (raw & (1u << cmd::STATUS_PORF_BIT)) != 0;
  flags.voltageLow = (raw & (1u << cmd::STATUS_VLF_BIT)) != 0;
  return flags;
}

bool RV3032::decodeCalendar(const uint8_t* data, DateTime& out) {
  if (data == nullptr || (data[0] & 0x80u) != 0 ||
      (data[1] & 0x80u) != 0 || (data[2] & 0xC0u) != 0 ||
      (data[3] & 0xF8u) != 0 || (data[4] & 0xC0u) != 0 ||
      (data[5] & 0xE0u) != 0) {
    return false;
  }
  static constexpr uint8_t BCD_INDEXES[] = {0, 1, 2, 4, 5, 6};
  for (uint8_t index : BCD_INDEXES) {
    if (!isValidBcd(data[index])) {
      return false;
    }
  }
  DateTime decoded{};
  decoded.second = bcdToBin(data[0]);
  decoded.minute = bcdToBin(data[1]);
  decoded.hour = bcdToBin(data[2]);
  decoded.weekday = data[3];
  decoded.day = bcdToBin(data[4]);
  decoded.month = bcdToBin(data[5]);
  decoded.year = static_cast<uint16_t>(2000 + bcdToBin(data[6]));
  if (!isValidDateTime(decoded)) {
    return false;
  }
  out = decoded;
  return true;
}

bool RV3032::acceptedVerifiedTime(const DateTime& requested,
                                  const DateTime& observed) {
  uint32_t requestedUnix = 0;
  uint32_t observedUnix = 0;
  if (!dateTimeToUnix(requested, requestedUnix).ok() ||
      !dateTimeToUnix(observed, observedUnix).ok()) {
    return false;
  }
  if (observedUnix == requestedUnix) {
    return observed.weekday == requested.weekday;
  }
  if (requested.year == 2099 && requested.month == 12 && requested.day == 31 &&
      requested.hour == 23 && requested.minute == 59 && requested.second == 59) {
    return false;
  }
  if (observedUnix != requestedUnix + 1U) {
    return false;
  }
  const bool crossedMidnight = requested.hour == 23 &&
      requested.minute == 59 && requested.second == 59;
  const uint8_t expectedWeekday = crossedMidnight
      ? static_cast<uint8_t>((requested.weekday + 1U) % 7U)
      : requested.weekday;
  return observed.weekday == expectedWeekday;
}

bool RV3032::isValidBcd(uint8_t v) {
  uint8_t low = static_cast<uint8_t>(v & 0x0F);
  uint8_t high = static_cast<uint8_t>((v >> 4) & 0x0F);
  return (low <= 9) && (high <= 9);
}

uint8_t RV3032::bcdToBin(uint8_t v) {
  return static_cast<uint8_t>((v >> 4) * 10 + (v & 0x0F));
}

uint8_t RV3032::binToBcd(uint8_t v) {
  // Precondition: every caller has already validated v <= 99.
  return static_cast<uint8_t>(((v / 10) << 4) | (v % 10));
}

uint8_t RV3032::weekdayFromValidDate(
    uint16_t year, uint8_t month, uint8_t day) {
  const uint32_t days = dateToDays(year, month, day);
  return static_cast<uint8_t>((days + 4U) % 7U);
}

bool RV3032::isLeapYear(uint16_t year) {
  return (year % 4 == 0) && ((year % 100 != 0) || (year % 400 == 0));
}

uint8_t RV3032::daysInMonth(uint16_t year, uint8_t month) {
  static constexpr uint8_t kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month == 2 && isLeapYear(year)) {
    return 29;
  }
  if (month == 0 || month > 12) {
    return 0;
  }
  return kDays[month - 1];
}

uint32_t RV3032::dateToDays(uint16_t year, uint8_t month, uint8_t day) {
  uint32_t days = 0;

  // Count days from 1970 to current year
  for (uint16_t y = 1970; y < year; ++y) {
    days += isLeapYear(y) ? 366U : 365U;
  }

  // Days before current month
  static constexpr uint16_t kDaysBeforeMonth[] = {
    0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334
  };
  if (month >= 1 && month <= 12) {
    days += kDaysBeforeMonth[month - 1];
  }

  // Add leap day if after February in leap year
  if (month > 2 && isLeapYear(year)) {
    days += 1;
  }

  // Add day of month
  if (day > 0) {
    days += static_cast<uint32_t>(day - 1);
  }

  return days;
}

bool RV3032::unixToDate(uint32_t ts, DateTime& out) {
  // Reject timestamps before 2000-01-01 (RTC valid range is 2000-2099)
  if (ts < kEpoch2000) {
    return false;
  }

  uint32_t days = ts / 86400UL;
  uint32_t rem = ts % 86400UL;

  // Find year
  uint16_t year = 1970;
  for (; year <= 2099; ++year) {
    uint16_t daysInYear = isLeapYear(year) ? 366 : 365;
    if (days < daysInYear) {
      break;
    }
    days -= daysInYear;
  }
  if (year > 2099 || year < 2000) {
    return false;  // Out of RTC range
  }

  // Find month
  uint8_t month = 1;
  for (; month <= 12; ++month) {
    uint8_t dim = daysInMonth(year, month);
    if (days < dim) {
      break;
    }
    days -= dim;
  }
  if (month > 12) {
    return false;
  }

  out.year = year;
  out.month = month;
  out.day = static_cast<uint8_t>(days + 1);
  out.hour = static_cast<uint8_t>(rem / 3600UL);
  rem %= 3600UL;
  out.minute = static_cast<uint8_t>(rem / 60UL);
  out.second = static_cast<uint8_t>(rem % 60UL);
  out.weekday = weekdayFromValidDate(out.year, out.month, out.day);

  return true;
}

Status RV3032::readValidity(ValidityFlags& out) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }

  uint8_t values[2] = {};
  Status st = readRegs(cmd::REG_STATUS, values, sizeof(values));
  if (!st.ok()) {
    return st;
  }
  const uint8_t status = values[0];
  const uint8_t tempLsb = values[1];

  out.voltageLow = (status & (1u << cmd::STATUS_VLF_BIT)) != 0;
  out.powerOnReset = (status & (1u << cmd::STATUS_PORF_BIT)) != 0;
  out.backupSwitched = (tempLsb & (1u << cmd::TEMP_BSF_BIT)) != 0;
  out.timeInvalid = out.powerOnReset || out.voltageLow;

  return Status::Ok();
}

Status RV3032::clearPowerOnResetFlag() {
  return clearStatus(static_cast<uint8_t>(1u << cmd::STATUS_PORF_BIT));
}

Status RV3032::clearVoltageLowFlag() {
  return clearStatus(static_cast<uint8_t>(1u << cmd::STATUS_VLF_BIT));
}

Status RV3032::clearBackupSwitchFlag() {
  return startTempLsbFlagClear(cmd::TEMP_BSF_MASK);
}

// ===== User RAM Operations =====

Status RV3032::readUserRam(uint8_t offset, uint8_t* buf, size_t len) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (buf == nullptr || len == 0) {
    return Status::Error(Err::INVALID_PARAM, "Invalid user RAM read buffer");
  }
  if (offset >= kUserRamSize || len > static_cast<size_t>(kUserRamSize - offset)) {
    return Status::Error(Err::INVALID_PARAM, "User RAM read out of range");
  }

  return readRegs(static_cast<uint8_t>(cmd::REG_USER_RAM_START + offset), buf, len);
}

Status RV3032::writeUserRam(uint8_t offset, const uint8_t* buf, size_t len) {
  if (!_initialized) {
    return Status::Error(Err::NOT_INITIALIZED, "Call begin() first");
  }
  if (buf == nullptr || len == 0) {
    return Status::Error(Err::INVALID_PARAM, "Invalid user RAM write buffer");
  }
  if (offset >= kUserRamSize || len > static_cast<size_t>(kUserRamSize - offset)) {
    return Status::Error(Err::INVALID_PARAM, "User RAM write out of range");
  }

  if (len <= REGISTER_WRITE_PAYLOAD_CAPACITY) {
    return writeRegs(static_cast<uint8_t>(cmd::REG_USER_RAM_START + offset),
                     buf, len);
  }
  return startWriteUserRamJob(offset, buf, len);
}

// ===== Public Static Conversion Functions =====

Status RV3032::unixToDateTime(uint32_t timestamp, DateTime& out) {
  if (timestamp < kEpoch2000 || timestamp > kEndOf2099) {
    return Status::Error(Err::INVALID_DATETIME,
                         "Unix timestamp outside 2000..2099");
  }
  DateTime converted{};
  if (!unixToDate(timestamp, converted)) {
    return Status::Error(Err::INVALID_DATETIME,
                         "Unix timestamp conversion failed");
  }
  out = converted;
  return Status::Ok();
}

Status RV3032::dateTimeToUnix(const DateTime& time, uint32_t& timestamp) {
  if (!isValidDateTime(time)) {
    return Status::Error(Err::INVALID_DATETIME, "Invalid date/time");
  }
  const uint32_t days = dateToDays(time.year, time.month, time.day);
  const uint32_t converted = days * 86400UL
      + static_cast<uint32_t>(time.hour) * 3600UL
      + static_cast<uint32_t>(time.minute) * 60UL
      + static_cast<uint32_t>(time.second);
  if (converted < kEpoch2000 || converted > kEndOf2099) {
    return Status::Error(Err::INVALID_DATETIME,
                         "Date/time outside Unix conversion range");
  }
  timestamp = converted;
  return Status::Ok();
}

}  // namespace RV3032
