// merged_software_controls.ino
//
// Pressure diagnostics and five independent pump channels with HX710B boards,
// using Rob Tillaart's HX710AB library (tested against version 0.3.1).
//
// What it checks:
//   1. Wiring and power: does the chip ever say "data ready"?
//   2. The channel: the read rate should be about 40 Hz. The library sends
//      27 clock pulses, which selects the pressure input at 40 Hz on an HX710B.
//      The 'v' command shows the supply-voltage channel that 26 pulses select
//      (the HX711-library "channel B / gain 32" mistake), for comparison.
//   3. Saturation: whether the raw count at rest is near the 24-bit limit
//      (+8388607 or -8388608), and how much room is left for pressure.
//   4. The sign: raw counts are printed as signed 32-bit numbers.
//
// How to use:
//   - Wiring: see DATA_PINs, CLOCK_PINs and motorPins in thumb-to-pinky order.
//   - Serial Monitor at 9600 baud, line ending "Newline".
//   - Keep the sensor port open to air during startup: that reading is the zero.
//   - Then blow gently into the tube and watch "raw" and "delta".
//
// Commands (type into the Serial Monitor and press Enter):
//   f <1-5>    select the finger (thumb to pinky, ring is 4)
//   z          re-zero the enabled live-control sensors
//   Z          re-zero the selected sensor (vent it first)
//   c <kPa>    calibrate: hold a known pressure (for example, from a water
//              U-tube: 10.2 cm of water = 1 kPa) and type, say, "c 2.5"
//   v          read the supply-voltage channel once (what 26 pulses select)
//   r          measure the read rate again
//   m          print min, max and saturation count since the last 'm', then reset them
//   p          switch between CSV output and Serial Plotter output
//   s          pause or resume streaming
//   h          help
//   a          start the configured fixed-curvature pump test after zeroing and calibration
//   b          hold a fixed 3.0 kPa on the selected finger
//   x          stop an active pressure test
//   Live control protocol at 9600 baud (newline-delimited):
//   ? checks readiness, V arms, N releases the target.
//   F,<thumb>,<index>,<middle>,<ring>,<pinky> sends all five curvatures in 1/m.
//   C,<index> updates only the index target for the original single-finger sender.

#include <stdlib.h>
#include <string.h>
#include "HX710AB.h"

// ---------------- CHANGE THESE to match your wiring ----------------
const uint8_t NUM_SENSORS = 5;
// All arrays use thumb, index, middle, ring, pinky order.
const uint8_t DATA_PINs[NUM_SENSORS] = {A5, 7, 3, A1, A3};
const uint8_t CLOCK_PINs[NUM_SENSORS] = {A4, 8, 2, A0, A2};
const int motorPins[NUM_SENSORS] = {6, 9, 5, 11, 10};
const char *const FINGER_NAMES[NUM_SENSORS] = {"thumb", "index", "middle", "ring", "pinky"};
const uint8_t INDEX_FINGER = 1;
const uint8_t PINKY_FINGER = 4;
// -------------------------------------------------------------------

// Test channels in thumb-to-pinky order. Set CONTROL_ALL_FINGERS to use all five.
const bool CONTROL_ALL_FINGERS = false;
const bool LIVE_TEST_FINGERS[NUM_SENSORS] = {false, true, true, false, true};

// Per-finger software cutoffs and full-bend pressure targets, in kPa.
const float THUMB_PRESSURE_CUTOFF_KPA = 4.5f;
const float INDEX_PRESSURE_CUTOFF_KPA = 8.5f;
const float MIDDLE_PRESSURE_CUTOFF_KPA = 8.5f;
const float RING_PRESSURE_CUTOFF_KPA = 8.5f;
const float PINKY_PRESSURE_CUTOFF_KPA = 9.0f;
const float PRESSURE_CUTOFF_KPA[NUM_SENSORS] = {
  THUMB_PRESSURE_CUTOFF_KPA, INDEX_PRESSURE_CUTOFF_KPA, MIDDLE_PRESSURE_CUTOFF_KPA,
  RING_PRESSURE_CUTOFF_KPA, PINKY_PRESSURE_CUTOFF_KPA
};
const float BENCH_PRESSURE_CEILING_KPA = 9.0f;

// Bench-test settings. Zero placeholders keep the pump disabled until configured.
const float TEST_CURVATURE_PER_M = 0.0f;
const float FULL_BEND_CURVATURE_PER_M = 0.0f;
const float FIXED_PRESSURE_TARGET_KPA = 3.0f;
// Live vision maps zero to full bend linearly, up to each finger's cutoff.
const float VISION_FULL_CURVATURE_PER_M = 30.0f;
const uint32_t VISION_COMMAND_TIMEOUT_MS = 400;
// Signed counts per kPa for each sensor. Zero disables that pump until calibrated.
const float VERIFIED_SENSOR_COUNTS_PER_KPA[NUM_SENSORS] = {1000000.0f, 1000000.0f, 1000000.0f, 1000000.0f, 1000000.0f};
const int BENCH_PUMP_PWM = 120;  // Bench duty while filling, 1–255 to enable
const float PRESSURE_DEADBAND_KPA = 0.10f;
const float MIN_VALID_PRESSURE_KPA = -0.25f;  // Allow a small offset around vented zero.
const uint32_t BENCH_SENSOR_TIMEOUT_MS = 150;
const uint32_t BENCH_TELEMETRY_INTERVAL_MS = 100;

// Rough sensitivity until you calibrate with 'c'. From the MPS20N0040D span
// (about 50-100 mV at 5 V over 40 kPa) and the HX710B's fixed gain of 128,
// expect roughly 0.5 to 1.1 million counts per kPa. The sign depends on how
// the sensor is wired, so it may come out negative; 'c' handles that.
const float ESTIMATED_COUNTS_PER_KPA = 750000.0f;

const int32_t RAW_MAX = 8388607;     // +2^23 - 1
const int32_t RAW_MIN = -8388608;    // -2^23
const int32_t SAT_MARGIN = 2000;     // this close to a limit counts as saturated
const uint32_t READY_TIMEOUT_MS = 500;
const int ZERO_SAMPLES = 40;

HX710B hx[NUM_SENSORS] = {
  HX710B(DATA_PINs[0], CLOCK_PINs[0]), HX710B(DATA_PINs[1], CLOCK_PINs[1]),
  HX710B(DATA_PINs[2], CLOCK_PINs[2]), HX710B(DATA_PINs[3], CLOCK_PINs[3]),
  HX710B(DATA_PINs[4], CLOCK_PINs[4])
};

// Summary of a batch of readings. Defined before any function so the
// Arduino IDE's auto-generated prototypes can see it.
struct Stats {
  int n = 0, failures = 0, saturated = 0;
  double mean = 0, m2 = 0;
  int32_t minv = RAW_MAX, maxv = RAW_MIN;
  float sd() const { return n > 1 ? sqrt(m2 / (n - 1)) : 0; }
};

struct FingerChannel {
  int32_t zeroRaw = 0;
  float countsPerKPa = ESTIMATED_COUNTS_PER_KPA;
  float targetKPa = 0.0f;
  float measuredKPa = 0.0f;
  uint32_t lastReadingMs = 0;
  uint8_t pwm = 0;
  uint8_t consecutiveZeroReadings = 0;
  bool zeroValid = false;
  bool calibrated = false;
  bool armed = false;
  bool needsPriming = false;
};

FingerChannel channels[NUM_SENSORS];
uint8_t diagnosticFinger = CONTROL_ALL_FINGERS ? INDEX_FINGER : PINKY_FINGER;
uint8_t nextReportFinger = 0;
bool benchActive = false;
bool benchUsesVision = false;
char visionCommand[64];
uint8_t visionCommandLength = 0;
uint32_t lastVisionCommandMs = 0;
uint32_t lastVisionReportMs = 0;
uint32_t lastBenchReportMs = 0;
bool plotterMode = false;
bool streaming = true;
int32_t seenMin = RAW_MAX, seenMax = RAW_MIN;
uint32_t seenSat = 0, seenReads = 0;

// ------------------------------------------------------------------
// Reading
// ------------------------------------------------------------------

// Waits for "data ready", then clocks the 24 bits out with interrupts off
// (an interrupt that holds the clock pin high for over about 60 us powers
// the chip down). The library's own read() would return 0 on a timeout,
// which looks like a real reading, so this waits itself.
// nextDifferential: true keeps the next conversion on the pressure input
// (27 pulses); false selects the supply-voltage channel (26 pulses).
int32_t fetchRaw(uint8_t finger, bool nextDifferential) {
  noInterrupts();
  int32_t raw = hx[finger].fetch(nextDifferential);
  interrupts();
  return raw;
}

// Returns false if the chip never signalled ready: a wiring or power problem.
bool readRaw(uint8_t finger, int32_t &raw, bool nextDifferential = true) {
  hx[finger].request();
  uint32_t t0 = millis();
  while (!hx[finger].is_ready()) {
    if (millis() - t0 > READY_TIMEOUT_MS) return false;
    yield();
  }
  raw = fetchRaw(finger, nextDifferential);
  return true;
}

bool isSaturated(int32_t raw) {
  return raw >= RAW_MAX - SAT_MARGIN || raw <= RAW_MIN + SAT_MARGIN;
}

float toKPa(uint8_t finger, int32_t raw) {
  const FingerChannel &channel = channels[finger];
  return (float)(raw - channel.zeroRaw) / channel.countsPerKPa;
}

float usablePressureRangeKPa(uint8_t finger) {
  const FingerChannel &channel = channels[finger];
  const int32_t rawLimit = channel.countsPerKPa > 0 ? RAW_MAX - SAT_MARGIN : RAW_MIN + SAT_MARGIN;
  return toKPa(finger, rawLimit);
}

void printPressureRange(uint8_t finger) {
  const float cutoffKPa = PRESSURE_CUTOFF_KPA[finger];
  Serial.print(FINGER_NAMES[finger]);
  Serial.print(F(": cutoff "));
  Serial.print(cutoffKPa, 3);
  Serial.print(F(" kPa, "));
  if (!channels[finger].calibrated) {
    Serial.println(F("range unknown until signed calibration."));
    return;
  }
  const float rangeKPa = usablePressureRangeKPa(finger);
  Serial.print(F("estimated range to "));
  Serial.print(rangeKPa, 3);
  Serial.println(rangeKPa > cutoffKPa ? F(" kPa (enough for cutoff).")
                                    : F(" kPa (insufficient for cutoff)."));
}

// Update the sample mean and variance without summing large ADC counts.
void recordSample(Stats &s, int32_t raw) {
  s.n++;
  double d = raw - s.mean;
  s.mean += d / s.n;
  s.m2 += d * (raw - s.mean);
  if (raw < s.minv) s.minv = raw;
  if (raw > s.maxv) s.maxv = raw;
  if (isSaturated(raw)) s.saturated++;
}

Stats sample(uint8_t finger, int n) {
  Stats s;
  for (int i = 0; i < n; i++) {
    int32_t raw;
    if (!readRaw(finger, raw)) { s.failures++; continue; }
    recordSample(s, raw);
  }
  return s;
}

void measureRate() {
  const int N = 20;
  int32_t raw;
  readRaw(diagnosticFinger, raw);  // line up with a fresh conversion
  uint32_t t0 = millis();
  int ok = 0;
  for (int i = 0; i < N; i++) if (readRaw(diagnosticFinger, raw)) ok++;
  float hz = ok * 1000.0 / max((uint32_t)1, millis() - t0);
  Serial.print(F("Read rate: "));
  Serial.print(hz, 1);
  Serial.println(F(" Hz"));
  if (hz > 30) {
    Serial.println(F("  OK: about 40 Hz, the pressure input at 40 Hz (27 pulses)."));
  } else if (hz > 7) {
    Serial.println(F("  About 10 Hz: the chip isn't taking the 27-pulse setting. It may be an"));
    Serial.println(F("  HX710A or another chip; check the marking on the board's chip."));
  } else {
    Serial.println(F("  Very slow or stalled: check wiring and power."));
  }
}

void saveZero(uint8_t finger, const Stats &s) {
  FingerChannel &channel = channels[finger];
  channel.zeroValid = false;
  Serial.print(FINGER_NAMES[finger]);
  Serial.print(F(": "));
  if (s.n != ZERO_SAMPLES || s.saturated > 0) {
    Serial.println(F("Zero failed: missing or saturated samples."));
    return;
  }
  if (s.minv == 0 && s.maxv == 0) {
    Serial.println(F("Zero failed: all raw samples are 0. Check DOUT, SCK, and sensor power."));
    return;
  }
  channel.zeroRaw = (int32_t)lround(s.mean);
  channel.zeroValid = true;

  Serial.print(F("At rest: mean ")); Serial.print(channel.zeroRaw);
  Serial.print(F(", noise (1 sd) ")); Serial.print(s.sd(), 0);
  Serial.print(F(" counts, range ")); Serial.print(s.minv);
  Serial.print(F(" to ")); Serial.println(s.maxv);
  printPressureRange(finger);
}

void zeroSelectedSensor() {
  Serial.println(F("Zeroing: keep the sensor vented (port open to air)..."));
  const FingerChannel &channel = channels[diagnosticFinger];
  Stats s = sample(diagnosticFinger, ZERO_SAMPLES);
  saveZero(diagnosticFinger, s);
  if (!channel.zeroValid) return;

  float kpaPerCount = 1.0 / fabs(channel.countsPerKPa);
  Serial.print(F("  Noise is about ")); Serial.print(s.sd() * kpaPerCount, 3);
  Serial.println(channel.calibrated ? F(" kPa") : F(" kPa (estimated, not yet calibrated)"));
  Serial.print(F("  Room before saturation: "));
  Serial.print((RAW_MAX - channel.zeroRaw) * kpaPerCount, 1);
  Serial.print(F(" kPa if pressure raises the count, "));
  Serial.print((channel.zeroRaw - RAW_MIN) * kpaPerCount, 1);
  Serial.println(F(" kPa if it lowers it."));
}

bool liveFingerEnabled(uint8_t finger) {
  return CONTROL_ALL_FINGERS || LIVE_TEST_FINGERS[finger];
}

void zeroLiveSensors() {
  Serial.println(F("Zeroing enabled fingers: leave their chambers open to room air."));
  Stats samples[NUM_SENSORS];
  bool primed[NUM_SENSORS] = {};
  uint8_t remaining = 0;
  for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) {
    if (liveFingerEnabled(finger)) remaining++;
  }
  uint32_t started = millis();
  // Sample the sensors in parallel, including at 10 Hz. A missing sensor cannot block startup.
  while (remaining > 0 && millis() - started < 100UL * ZERO_SAMPLES + READY_TIMEOUT_MS) {
    for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) {
      if (!liveFingerEnabled(finger)) continue;
      Stats &s = samples[finger];
      if (s.n == ZERO_SAMPLES || !hx[finger].is_ready()) continue;
      int32_t raw = fetchRaw(finger, true);
      if (!primed[finger]) {
        primed[finger] = true;
        continue;
      }
      recordSample(s, raw);
      if (s.n == ZERO_SAMPLES) remaining--;
    }
  }
  for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) {
    if (liveFingerEnabled(finger)) saveZero(finger, samples[finger]);
  }
}

void readSupplyChannel() {
  int32_t raw, supply;
  readRaw(diagnosticFinger, raw, false);                 // this read's 26 pulses select the supply channel next
  if (!readRaw(diagnosticFinger, supply, true)) {        // this conversion is the supply channel; 27 pulses switch back
    Serial.println(F("No data."));
    return;
  }
  readRaw(diagnosticFinger, raw, true);                  // discard one conversion after switching back
  Serial.print(F("Supply-voltage channel (what 26 pulses select): "));
  Serial.println(supply);
  Serial.println(F("  If the old code's numbers sat near this and barely moved with pressure,"));
  Serial.println(F("  it was reading the wrong channel (HX711 'channel B' / 'gain 32' setting)."));
}

void calibrate(float kpa) {
  FingerChannel &channel = channels[diagnosticFinger];
  if (!channel.zeroValid) { Serial.println(F("Zero the vented sensor first with 'Z'.")); return; }
  if (!isfinite(kpa) || kpa == 0) {
    Serial.println(F("Give a finite nonzero pressure, for example: c 2.5"));
    return;
  }
  Serial.print(F("Calibrating at ")); Serial.print(kpa, 3);
  Serial.println(F(" kPa: hold the pressure steady..."));
  Stats s = sample(diagnosticFinger, ZERO_SAMPLES);
  if (s.n != ZERO_SAMPLES) { Serial.println(F("  Missing readings. Try again.")); return; }
  if (s.saturated > 0) {
    Serial.println(F("  Saturated at this pressure: calibrate at a lower pressure.")); return;
  }
  float cpk = (s.mean - channel.zeroRaw) / kpa;
  if (!isfinite(cpk) || fabs(cpk) < 1000) {
    Serial.println(F("  The count barely moved: check for leaks, or the wrong channel ('v')."));
    return;
  }
  channel.countsPerKPa = cpk;
  channel.calibrated = true;
  Serial.print(F("  Counts per kPa: ")); Serial.println(channel.countsPerKPa, 0);
  printPressureRange(diagnosticFinger);
  Serial.println(F("  Expected roughly 0.5 to 1.1 million (either sign). Re-run 'Z' after venting"));
  Serial.println(F("  if the zero has drifted; repeat 'c' at a second pressure to check it's linear."));
}

void setPumpPwm(uint8_t finger, uint8_t pwm) {
  FingerChannel &channel = channels[finger];
  if (channel.pwm != pwm) {
    analogWrite(motorPins[finger], pwm);
    channel.pwm = pwm;
  }
}

void setPressureTarget(uint8_t finger, float target) {
  channels[finger].targetKPa = target;
  if (target == 0.0f) setPumpPwm(finger, 0);
}

void stopBench(const __FlashStringHelper *reason, int8_t faultFinger = -1) {
  for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) {
    channels[finger].armed = false;
    setPressureTarget(finger, 0.0f);
  }
  benchActive = false;
  if (faultFinger >= 0) {
    Serial.print(FINGER_NAMES[faultFinger]);
    Serial.print(F(": "));
  }
  Serial.println(reason);
  if (benchUsesVision) {
    Serial.println(F("VISION_STOPPED"));
    benchUsesVision = false;
  }
}

bool startBench(float target, bool useVision) {
  if (BENCH_PUMP_PWM < 1 || BENCH_PUMP_PWM > 255) {
    Serial.println(F("Pump disabled: set PWM from 1 to 255."));
    return false;
  }

  uint8_t armedCount = 0;
  for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) {
    if (useVision ? !liveFingerEnabled(finger) : finger != diagnosticFinger) continue;
    const float cutoffKPa = PRESSURE_CUTOFF_KPA[finger];
    if (!isfinite(cutoffKPa) || cutoffKPa <= 0.0f || cutoffKPa > BENCH_PRESSURE_CEILING_KPA) {
      Serial.print(FINGER_NAMES[finger]);
      Serial.print(F(" pump disabled: set a positive cutoff at or below "));
      Serial.print(BENCH_PRESSURE_CEILING_KPA, 1);
      Serial.println(F(" kPa."));
      continue;
    }
    if (!useVision && (!isfinite(target) || target <= 0.0f || target > cutoffKPa)) {
      Serial.println(F("Pump disabled: need a positive target at or below the selected finger's cutoff."));
      return false;
    }

    FingerChannel &channel = channels[finger];
    if (!channel.zeroValid || !channel.calibrated) {
      Serial.print(FINGER_NAMES[finger]);
      Serial.println(channel.zeroValid ? F(" pump disabled: signed calibration required.")
                                       : F(" pump disabled: vented zero required."));
      continue;
    }
    if (cutoffKPa >= usablePressureRangeKPa(finger)) {
      Serial.print(FINGER_NAMES[finger]);
      Serial.println(F(" pump disabled: insufficient sensor range."));
      printPressureRange(finger);
      continue;
    }
    channel.armed = true;
    channel.needsPriming = true;
    channel.consecutiveZeroReadings = 0;
    channel.measuredKPa = NAN;
    setPressureTarget(finger, useVision ? 0.0f : target);
    hx[finger].request();
    armedCount++;
    Serial.print(FINGER_NAMES[finger]);
    Serial.println(F(" pump armed."));
  }
  if (!armedCount) return false;

  Serial.println(F("Bench test active. Send x to stop."));
  if (useVision) Serial.println(F("P,finger,target_kPa,measured_kPa,pwm"));
  else Serial.println(F("target_kPa,measured_kPa,pwm"));
  uint32_t now = millis();
  for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) {
    channels[finger].lastReadingMs = now;
  }
  nextReportFinger = 0;
  lastBenchReportMs = now;
  benchUsesVision = useVision;
  visionCommandLength = 0;
  lastVisionCommandMs = now;
  lastVisionReportMs = now;
  benchActive = true;
  return true;
}

void startCurvatureBench() {
  if (!isfinite(TEST_CURVATURE_PER_M) || TEST_CURVATURE_PER_M <= 0 ||
      !isfinite(FULL_BEND_CURVATURE_PER_M) || FULL_BEND_CURVATURE_PER_M <= 0) {
    Serial.println(F("Pump disabled: configure the two curvature settings."));
    return;
  }
  float fraction = min(1.0f, TEST_CURVATURE_PER_M / FULL_BEND_CURVATURE_PER_M);
  startBench(PRESSURE_CUTOFF_KPA[diagnosticFinger] * fraction, false);
}

void startVisionBench() {
  if (!isfinite(VISION_FULL_CURVATURE_PER_M) || VISION_FULL_CURVATURE_PER_M <= 0) {
    Serial.println(F("Set a positive full-scale vision curvature."));
    Serial.println(F("VISION_REJECTED"));
  } else if (startBench(0.0f, true)) {
    Serial.println(F("VISION_ARMED"));
  } else {
    Serial.println(F("VISION_REJECTED"));
  }
}

bool parseVisionCurvatures(const char *field, float *curvatures, uint8_t count) {
  for (uint8_t i = 0; i < count; i++) {
    char *end;
    float curvature = strtod(field, &end);
    char separator = i + 1 < count ? ',' : '\0';
    if (end == field || *end != separator || !isfinite(curvature) || curvature < 0) {
      return false;
    }
    curvatures[i] = curvature;
    if (separator == ',') field = end + 1;
  }
  return true;
}

void applyVisionCommand() {
  if (visionCommand[0] == 'N' && visionCommand[1] == '\0') {
    for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) setPressureTarget(finger, 0.0f);
  } else if ((visionCommand[0] == 'F' || visionCommand[0] == 'C') && visionCommand[1] == ',') {
    bool allFingers = visionCommand[0] == 'F';
    float curvatures[NUM_SENSORS] = {};
    float *first = allFingers ? curvatures : curvatures + INDEX_FINGER;
    if (!parseVisionCurvatures(visionCommand + 2, first, allFingers ? NUM_SENSORS : 1)) {
      stopBench(F("Invalid curvature command. Pump off."));
      return;
    }
    for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) {
      if (!channels[finger].armed) continue;
      float fraction = min(1.0f, curvatures[finger] / VISION_FULL_CURVATURE_PER_M);
      setPressureTarget(finger, PRESSURE_CUTOFF_KPA[finger] * fraction);
    }

    // Echo accepted five-finger packets only when the full reply fits in the TX buffer.
    uint32_t now = millis();
    if (CONTROL_ALL_FINGERS && allFingers && now - lastVisionReportMs >= BENCH_TELEMETRY_INTERVAL_MS &&
        Serial.availableForWrite() >= (int)strlen(visionCommand) + 2) {
      Serial.println(visionCommand);
      lastVisionReportMs = now;
    }
  } else {
    stopBench(F("Unknown vision command. Pump off."));
    return;
  }

  lastVisionCommandMs = millis();
}

void updateBench() {
  while (Serial.available() > 0) {
    char byte = Serial.read();
    if (byte == 'x') {
      stopBench(F("Bench test stopped. Pump off."));
      return;
    }
    if (!benchUsesVision || byte == '\r') continue;
    if (byte == '\n') {
      if (visionCommandLength) {
        visionCommand[visionCommandLength] = '\0';
        visionCommandLength = 0;
        applyVisionCommand();
        if (!benchActive) return;
      }
    } else if (byte == '\0' || visionCommandLength >= sizeof(visionCommand) - 1) {
      stopBench(F("Invalid vision frame. Pump off."));
      return;
    } else {
      visionCommand[visionCommandLength++] = byte;
    }
  }

  uint32_t now = millis();
  if (benchUsesVision && now - lastVisionCommandMs >= VISION_COMMAND_TIMEOUT_MS) {
    stopBench(F("Vision command timeout. Pump off."));
    return;
  }
  for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) {
    FingerChannel &channel = channels[finger];
    if (!channel.armed) continue;
    if (!hx[finger].is_ready()) {
      if (now - channel.lastReadingMs >= BENCH_SENSOR_TIMEOUT_MS) {
        stopBench(F("Sensor timeout. Pumps off."), finger);
        return;
      }
      continue;
    }

    int32_t raw = fetchRaw(finger, true);
    channel.lastReadingMs = now;
    // The first pending conversion may be from before the current bench run.
    if (channel.needsPriming) {
      channel.needsPriming = false;
      continue;
    }
    if (raw == 0) {
      if (++channel.consecutiveZeroReadings >= 3) {
        stopBench(F("Sensor returned repeated raw zeros. Pumps off."), finger);
        return;
      }
    } else {
      channel.consecutiveZeroReadings = 0;
    }
    float pressureKPa = toKPa(finger, raw);
    if (isSaturated(raw) || !isfinite(pressureKPa)) {
      stopBench(F("Invalid pressure reading. Pumps off."), finger);
      return;
    }
    if (pressureKPa < MIN_VALID_PRESSURE_KPA) {
      stopBench(F("Pressure below vented baseline. Check zero and sensor. Pumps off."), finger);
      return;
    }

    channel.measuredKPa = pressureKPa;
    // Leave headroom below the cutoff. Even above the cutoff, stay armed so
    // the pump can resume once pressure drops below the restart threshold.
    const float cutoffKPa = PRESSURE_CUTOFF_KPA[finger];
    float cutoffMargin = min(PRESSURE_DEADBAND_KPA, cutoffKPa / 2.0f);
    float pumpOffKPa = min(channel.targetKPa, cutoffKPa - cutoffMargin);
    float band = min(PRESSURE_DEADBAND_KPA, pumpOffKPa / 2.0f);
    if (pumpOffKPa <= 0.0f || pressureKPa >= pumpOffKPa) {
      setPumpPwm(finger, 0);
    } else if (pressureKPa <= pumpOffKPa - band) {
      setPumpPwm(finger, BENCH_PUMP_PWM);
    }
  }

  // Rotate through the armed channels so telemetry fits at 9600 baud.
  if (now - lastBenchReportMs >= BENCH_TELEMETRY_INTERVAL_MS &&
      Serial.availableForWrite() >= 48) {
    for (uint8_t i = 0; i < NUM_SENSORS; i++) {
      uint8_t finger = nextReportFinger;
      nextReportFinger = (nextReportFinger + 1) % NUM_SENSORS;
      const FingerChannel &channel = channels[finger];
      if (!channel.armed || !isfinite(channel.measuredKPa)) continue;
      if (benchUsesVision) {
        Serial.print(F("P,"));
        Serial.print(FINGER_NAMES[finger]);
        Serial.print(',');
      }
      Serial.print(channel.targetKPa, 3);
      Serial.print(',');
      Serial.print(channel.measuredKPa, 3);
      Serial.print(',');
      Serial.println(channel.pwm);
      lastBenchReportMs = now;
      break;
    }
  }
}

void printMinMax() {
  Serial.print(F("Since last 'm': ")); Serial.print(seenReads);
  Serial.print(F(" readings, min ")); Serial.print(seenMin);
  Serial.print(F(", max ")); Serial.print(seenMax);
  Serial.print(F(", saturated ")); Serial.println(seenSat);
  seenMin = RAW_MAX; seenMax = RAW_MIN; seenSat = 0; seenReads = 0;
}

void printHelp() {
  Serial.println(F("Commands: z zero enabled fingers | Z zero selected | c <kPa> calibrate"));
  Serial.println(F("          v supply channel | r rate"));
  Serial.println(F("          m min/max | p CSV/plotter | s pause/resume | h help"));
  Serial.println(F("          f <1-5> select finger (thumb to pinky)"));
  Serial.println(F("          a curvature test | b hold 3.0 kPa | V arm vision | x stop pumps"));
}

void printHeader() {
  if (!plotterMode) Serial.println(F("t_ms,raw,delta,kPa,flag"));
}

// ------------------------------------------------------------------

void setup() {
  for (uint8_t finger = 0; finger < NUM_SENSORS; finger++) {
    pinMode(motorPins[finger], OUTPUT);
    digitalWrite(motorPins[finger], LOW);
    float scale = VERIFIED_SENSOR_COUNTS_PER_KPA[finger];
    if (isfinite(scale) && fabs(scale) >= 1000) {
      channels[finger].countsPerKPa = scale;
      channels[finger].calibrated = true;
    }
    hx[finger].begin();
  }
  Serial.begin(9600);
  Serial.setTimeout(50);
  delay(1500);
  Serial.print(F("HX710B pressure control, HX710AB library "));
  Serial.println(HX710AB_LIB_VERSION);
  zeroLiveSensors();
  printHelp();
  printHeader();
  Serial.println(F("VISION_READY"));
}

void loop() {
  if (benchActive) {
    updateBench();
    return;
  }

  if (Serial.available()) {
    String line = Serial.readStringUntil('\n');
    line.trim();
    if (line.length() > 0) {
      char cmd = line[0];
      float arg = line.substring(1).toFloat();
      switch (cmd) {
        case 'f':
          if (arg >= 1 && arg <= NUM_SENSORS && arg == (uint8_t)arg) {
            diagnosticFinger = (uint8_t)arg - 1;
            printMinMax();
            Serial.print(F("Selected finger: "));
            Serial.println(FINGER_NAMES[diagnosticFinger]);
            if (!channels[diagnosticFinger].zeroValid) {
              Serial.println(F("Vent this finger and send Z to zero it."));
            }
          } else {
            Serial.println(F("Select a finger from 1 to 5 (thumb to pinky)."));
          }
          break;
        case 'z': if (line == "z") zeroLiveSensors(); break;
        case 'Z': if (line == "Z") zeroSelectedSensor(); break;
        case 'c': calibrate(arg); break;
        case 'v': readSupplyChannel(); break;
        case 'r': measureRate(); break;
        case 'm': printMinMax(); break;
        case 'p': plotterMode = !plotterMode; break;
        case 's': streaming = !streaming; break;
        case 'a': if (line == "a") startCurvatureBench(); return;
        case 'b': if (line == "b") startBench(FIXED_PRESSURE_TARGET_KPA, false); return;
        case '?': if (line == "?") Serial.println(F("VISION_READY")); return;
        case 'V': if (line == "V") startVisionBench(); return;
        case 'F':
        case 'C':
        case 'N': return;
        case 'x': Serial.println(F("Pump off.")); break;
        default:  printHelp(); break;
      }
      if (streaming) printHeader();
    }
  }

  if (!streaming) return;

  int32_t raw;
  if (!readRaw(diagnosticFinger, raw)) {
    Serial.println(F("NO DATA (timeout)"));
    return;
  }

  bool sat = isSaturated(raw);
  seenReads++;
  if (sat) seenSat++;
  if (raw < seenMin) seenMin = raw;
  if (raw > seenMax) seenMax = raw;

  const FingerChannel &channel = channels[diagnosticFinger];
  float kpa = channel.zeroValid ? toKPa(diagnosticFinger, raw) : NAN;
  if (plotterMode) {
    Serial.print(F("kPa:")); Serial.print(kpa, 3);
    Serial.print(F(",saturated:")); Serial.println(sat ? 1 : 0);
  } else {
    Serial.print(millis()); Serial.print(',');
    Serial.print(raw); Serial.print(',');
    if (channel.zeroValid) Serial.print(raw - channel.zeroRaw);
    Serial.print(',');
    Serial.print(kpa, 3); Serial.print(',');
    if (sat) Serial.print(F("SAT"));
    else if (!channel.zeroValid) Serial.print(F("unzeroed"));
    else if (!channel.calibrated) Serial.print(F("est"));
    Serial.println();
  }
  delay(100);  

}
