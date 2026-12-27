#pragma once

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <string>

inline uint32_t arduinoStubMillis = 0;
inline uint32_t arduinoStubMicros = 0;

inline uint32_t millis() {
  return arduinoStubMillis;
}

inline uint32_t micros() {
  return arduinoStubMicros;
}

inline void delay(uint32_t delayMs) {
  arduinoStubMillis += delayMs;
  arduinoStubMicros += delayMs * 1000U;
}

inline void delayMicroseconds(uint32_t delayUs) {
  arduinoStubMicros += delayUs;
  arduinoStubMillis += delayUs / 1000U;
}

static constexpr int INPUT_PULLUP = 0x02;
static constexpr int OUTPUT = 0x03;
static constexpr int OUTPUT_OPEN_DRAIN = 0x13;
static constexpr int LOW = 0;
static constexpr int HIGH = 1;

struct ArduinoStubPin {
  int mode = INPUT_PULLUP;
  int level = HIGH;
  bool heldLow = false;
  uint32_t lowReadsRemaining = 0;
};
inline ArduinoStubPin arduinoStubPins[64];
inline uint32_t arduinoStubActiveHighWrites = 0;

inline void resetArduinoStubPins() {
  for (auto& pin : arduinoStubPins) pin = ArduinoStubPin{};
  arduinoStubActiveHighWrites = 0;
}
inline void pinMode(int pin, int mode) { arduinoStubPins[pin].mode = mode; }
inline void digitalWrite(int pin, int value) {
  auto& state = arduinoStubPins[pin];
  state.level = value;
  if (value == HIGH && state.mode == OUTPUT) ++arduinoStubActiveHighWrites;
}
inline int digitalRead(int pin) {
  auto& state = arduinoStubPins[pin];
  if (state.heldLow) return LOW;
  if (state.lowReadsRemaining > 0) {
    --state.lowReadsRemaining;
    return LOW;
  }
  return state.level;
}

inline void yield() {}

class HardwareSerial {
 public:
  void resetInput() {
    _input.clear();
    _readIndex = 0;
    _rxQueueReady = true;
  }
  void setRxQueueReady(bool ready) { _rxQueueReady = ready; }
  void inject(const std::string& input) {
    _input.append(input);
  }
  void resetOutput() { _output.clear(); }
  const std::string& output() const { return _output; }
  int available() const {
    if (!_rxQueueReady) return -1;
    return static_cast<int>(_input.length() - _readIndex);
  }
  int read() {
    if (!_rxQueueReady || _readIndex >= _input.length()) {
      return -1;
    }
    return static_cast<unsigned char>(_input[_readIndex++]);
  }
  void begin(uint32_t) {}
  explicit operator bool() const { return true; }

  void printf(const char* format, ...) {
    char buffer[1024] = {};
    va_list args;
    va_start(args, format);
    const int written = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    if (written > 0) {
      const size_t length = static_cast<size_t>(written) < sizeof(buffer)
                                ? static_cast<size_t>(written)
                                : sizeof(buffer) - 1U;
      _output.append(buffer, length);
    }
  }
  void print(const char* value) {
    if (value != nullptr) _output += value;
  }
  void println(const char* value) {
    print(value);
    _output += '\n';
  }
  void println() { _output += '\n'; }

 private:
  std::string _input;
  std::string _output;
  size_t _readIndex = 0;
  bool _rxQueueReady = true;
};

inline HardwareSerial Serial;

// ESP32 diagnostics used by the example's version command.
struct EspClass {
  const char* getChipModel() const { return "native ESP32 stub"; }
  uint16_t getChipRevision() const { return 0; }
  uint32_t getFlashChipSize() const { return 0; }
  uint32_t getPsramSize() const { return 0; }
  const char* getCoreVersion() const { return "stub"; }
  const char* getSdkVersion() const { return "stub"; }
};
inline EspClass ESP;
inline bool psramFound() { return false; }
