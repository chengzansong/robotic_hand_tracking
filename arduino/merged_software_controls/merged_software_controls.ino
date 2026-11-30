// merged_software_controls.ino
//
// Pressure diagnostics and single-finger pump bench test for an HX710B board,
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
//   - Wiring: OUT -> pin 6, SCK -> pin 7, VCC -> 5V, GND -> GND.
//   - Serial Monitor at 9600 baud, line ending "Newline".
//   - Keep the sensor port open to air during startup: that reading is the zero.
//   - Then blow gently into the tube and watch "raw" and "delta".
//
// Commands (type into the Serial Monitor and press Enter):
//   z          re-zero (vent the sensor to air first)
//   c <kPa>    calibrate: hold a known pressure (for example, from a water
//              U-tube: 10.2 cm of water = 1 kPa) and type, say, "c 2.5"
//   v          read the supply-voltage channel once (what 26 pulses select)
//   r          measure the read rate again
//   m          print min, max and saturation count since the last 'm', then reset them
//   p          switch between CSV output and Serial Plotter output
//   s          pause or resume streaming
//   h          help
//   a          start the configured fixed-curvature pump test after zeroing and calibration
//   b          hold a fixed 3.0 kPa with the same calibrated pressure feedback
//   x          stop an active pressure test
//   Live control protocol at 9600 baud (newline-delimited):
//   ? checks readiness, V arms, C,<curvature in 1/m> updates the target, N releases it.

#include <stdlib.h>
#include "HX710AB.h"

// ---------------- CHANGE THESE to match your wiring ----------------
const uint8_t DATA_PIN  = 6;    // HX710B "OUT" / "DOUT" pin
const uint8_t CLOCK_PIN = 7;    // HX710B "SCK" / "CLK" pin
const uint8_t motorPin = 9;     // PWM signal to the pump MOSFET
// -------------------------------------------------------------------

// Bench-test settings. Zero placeholders keep the pump disabled until configured.
const float TEST_CURVATURE_PER_M = 0.0f;
const float FULL_BEND_CURVATURE_PER_M = 0.0f;
const float FULL_BEND_PRESSURE_KPA = 6.0f;  // Provisional calibration endpoint
const float FIXED_PRESSURE_TARGET_KPA = 3.0f;
// Live vision uses a temporary linear map bounded by the established 3 kPa bench target.
const float VISION_FULL_CURVATURE_PER_M = 30.0f;
const float VISION_MAX_PRESSURE_KPA = FIXED_PRESSURE_TARGET_KPA;
const uint32_t VISION_COMMAND_TIMEOUT_MS = 400;
const float BENCH_PRESSURE_CEILING_KPA = 6.0f;
const float BENCH_PRESSURE_CUTOFF_KPA = 5.5f;  // Verified stop threshold, below the ceiling
const float VERIFIED_SENSOR_COUNTS_PER_KPA = 1000000.0f;  // Signed scale for this sensor, or use 'c'
const int BENCH_PUMP_PWM = 120;  // Bench duty while filling, 1–255 to enable
const float PRESSURE_DEADBAND_KPA = 0.10f;
const uint32_t BENCH_SENSOR_TIMEOUT_MS = 150;
const uint32_t BENCH_TELEMETRY_INTERVAL_MS = 100;

// Rough sensitivity until you calibrate with 'c'. From the MPS20N0040D span
// (about 50-100 mV at 5 V over 40 kPa) and the HX710B's fixed gain of 128,
// expect roughly 0.5 to 1.1 million counts per kPa. The sign depends on how
// the sensor is wired, so it may come out negative; 'c' handles that.
float countsPerKPa = 750000.0;
bool calibrated = false;

const int32_t RAW_MAX = 8388607;     // +2^23 - 1
const int32_t RAW_MIN = -8388608;    // -2^23
const int32_t SAT_MARGIN = 2000;     // this close to a limit counts as saturated
const uint32_t READY_TIMEOUT_MS = 500;
const int ZERO_SAMPLES = 40;

HX710B hx(DATA_PIN, CLOCK_PIN);

// Summary of a batch of readings. Defined before any function so the
// Arduino IDE's auto-generated prototypes can see it.
struct Stats {
  int n = 0, failures = 0, saturated = 0;
  double mean = 0, m2 = 0;
  int32_t minv = RAW_MAX, maxv = RAW_MIN;
  float sd() const { return n > 1 ? sqrt(m2 / (n - 1)) : 0; }
};

int32_t zeroRaw = 0;
bool zeroValid = false;
bool benchActive = false;
bool benchUsesVision = false;
char visionCommand[24];
uint8_t visionCommandLength = 0;
uint32_t lastVisionCommandMs = 0;
bool benchNeedsPriming = false;
uint8_t pumpPwm = 0;
uint8_t consecutiveZeroReadings = 0;
float benchTargetKPa = 0.0f;
uint32_t lastBenchReadingMs = 0;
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
int32_t fetchRaw(bool nextDifferential) {
  noInterrupts();
  int32_t raw = hx.fetch(nextDifferential);
  interrupts();
  return raw;
}

// Returns false if the chip never signalled ready: a wiring or power problem.
bool readRaw(int32_t &raw, bool nextDifferential = true) {
  hx.request();
  uint32_t t0 = millis();
  while (!hx.is_ready()) {
    if (millis() - t0 > READY_TIMEOUT_MS) return false;
    yield();
  }
  raw = fetchRaw(nextDifferential);
  return true;
}

bool isSaturated(int32_t raw) {
  return raw >= RAW_MAX - SAT_MARGIN || raw <= RAW_MIN + SAT_MARGIN;
}

float toKPa(int32_t raw) {
  return (float)(raw - zeroRaw) / countsPerKPa;
}

// Averages n readings (Welford's method, so large counts don't overflow).
Stats sample(int n) {
  Stats s;
  for (int i = 0; i < n; i++) {
    int32_t raw;
    if (!readRaw(raw)) { s.failures++; continue; }
    s.n++;
    double d = raw - s.mean;
    s.mean += d / s.n;
    s.m2 += d * (raw - s.mean);
    if (raw < s.minv) s.minv = raw;
    if (raw > s.maxv) s.maxv = raw;
    if (isSaturated(raw)) s.saturated++;
  }
  return s;
}

// ------------------------------------------------------------------
// Checks
// ------------------------------------------------------------------

bool waitForChip() {
  int32_t raw;
  while (!readRaw(raw)) {
    Serial.println(F("NO DATA: the chip never pulled DOUT low (data ready)."));
    Serial.println(F("  Check: board power and ground, DATA_PIN and CLOCK_PIN, and that"));
    Serial.println(F("  OUT goes to DATA_PIN and SCK to CLOCK_PIN (not swapped). Retrying in 2 s..."));
    delay(2000);
  }
  return true;
}

void measureRate() {
  const int N = 20;
  int32_t raw;
  readRaw(raw);                      // line up with a fresh conversion
  uint32_t t0 = millis();
  int ok = 0;
  for (int i = 0; i < N; i++) if (readRaw(raw)) ok++;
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

void zero() {
  Serial.println(F("Zeroing: keep the sensor vented (port open to air)..."));
  Stats s = sample(ZERO_SAMPLES);
  zeroValid = false;
  if (s.n != ZERO_SAMPLES || s.saturated > 0) {
    Serial.println(F("  Zero failed: missing or saturated samples."));
    return;
  }
  if (s.minv == 0 && s.maxv == 0) {
    Serial.println(F("  Zero failed: all raw samples are 0. Check DOUT, SCK, and sensor power."));
    return;
  }
  zeroRaw = (int32_t)lround(s.mean);
  zeroValid = true;

  Serial.print(F("  At rest: mean ")); Serial.print(zeroRaw);
  Serial.print(F(", noise (1 sd) ")); Serial.print(s.sd(), 0);
  Serial.print(F(" counts, range ")); Serial.print(s.minv);
  Serial.print(F(" to ")); Serial.println(s.maxv);

  float kpaPerCount = 1.0 / fabs(countsPerKPa);
  float roomUp = (RAW_MAX - zeroRaw) * kpaPerCount;
  float roomDown = (zeroRaw - RAW_MIN) * kpaPerCount;
  Serial.print(F("  Noise is about ")); Serial.print(s.sd() * kpaPerCount, 3);
  Serial.println(calibrated ? F(" kPa") : F(" kPa (estimated, not yet calibrated)"));
  Serial.print(F("  Room before the converter saturates: about "));
  Serial.print(roomUp, 1); Serial.print(F(" kPa if pressure raises the count, "));
  Serial.print(roomDown, 1); Serial.println(F(" kPa if it lowers it"));

  // Pressure raises the count on this module, and the offset resistor
  // deliberately trades suction-side room for pressure-side room.
  if (roomUp < 8.0) {
    Serial.println(F("  WARNING: under 8 kPa of room for pressure. Readings may clip"));
    Serial.println(F("  within the finger's range (see offset_resistor_mod.png)."));
  }
  if (roomDown < 1.5) {
    Serial.println(F("  WARNING: under 1.5 kPa of room below zero. Temperature drift could"));
    Serial.println(F("  saturate the reading at rest; use a larger offset resistor."));
  }
}

void readSupplyChannel() {
  int32_t raw, supply;
  readRaw(raw, false);                 // this read's 26 pulses select the supply channel next
  if (!readRaw(supply, true)) {        // this conversion is the supply channel; 27 pulses switch back
    Serial.println(F("No data."));
    return;
  }
  readRaw(raw, true);                  // discard one conversion after switching back
  Serial.print(F("Supply-voltage channel (what 26 pulses select): "));
  Serial.println(supply);
  Serial.println(F("  If the old code's numbers sat near this and barely moved with pressure,"));
  Serial.println(F("  it was reading the wrong channel (HX711 'channel B' / 'gain 32' setting)."));
}

void calibrate(float kpa) {
  if (!zeroValid) { Serial.println(F("Zero the vented sensor first with 'z'.")); return; }
  if (!isfinite(kpa) || kpa == 0) {
    Serial.println(F("Give a finite nonzero pressure, for example: c 2.5"));
    return;
  }
  Serial.print(F("Calibrating at ")); Serial.print(kpa, 3);
  Serial.println(F(" kPa: hold the pressure steady..."));
  Stats s = sample(ZERO_SAMPLES);
  if (s.n != ZERO_SAMPLES) { Serial.println(F("  Missing readings. Try again.")); return; }
  if (s.saturated > 0) {
    Serial.println(F("  Saturated at this pressure: calibrate at a lower pressure.")); return;
  }
  float cpk = (s.mean - zeroRaw) / kpa;
  if (!isfinite(cpk) || fabs(cpk) < 1000) {
    Serial.println(F("  The count barely moved: check for leaks, or the wrong channel ('v')."));
    return;
  }
  countsPerKPa = cpk;
  calibrated = true;
  Serial.print(F("  Counts per kPa: ")); Serial.println(countsPerKPa, 0);
  Serial.println(F("  Expected roughly 0.5 to 1.1 million (either sign). Re-run 'z' after venting"));
  Serial.println(F("  if the zero has drifted; repeat 'c' at a second pressure to check it's linear."));
}

void setPumpPwm(uint8_t pwm) {
  if (pumpPwm != pwm) {
    analogWrite(motorPin, pwm);
    pumpPwm = pwm;
  }
}

void stopBench(const __FlashStringHelper *reason) {
  setPumpPwm(0);
  benchActive = false;
  Serial.println(reason);
  if (benchUsesVision) {
    Serial.println(F("VISION_STOPPED"));
    benchUsesVision = false;
  }
}

bool startBench(float target, bool useVision) {
  if (!zeroValid || !calibrated) {
    Serial.println(F("Pump disabled: vent and zero with 'z', then use a verified sensor scale or 'c'."));
    return false;
  }
  if (!isfinite(BENCH_PRESSURE_CUTOFF_KPA) ||
      BENCH_PRESSURE_CUTOFF_KPA <= 0 || BENCH_PRESSURE_CUTOFF_KPA >= BENCH_PRESSURE_CEILING_KPA ||
      BENCH_PUMP_PWM < 1 || BENCH_PUMP_PWM > 255) {
    Serial.println(F("Pump disabled: set PWM and a verified cutoff below 6 kPa."));
    return false;
  }

  int32_t rawLimit = countsPerKPa > 0 ? RAW_MAX - SAT_MARGIN : RAW_MIN + SAT_MARGIN;
  float sensorLimit = toKPa(rawLimit);
  if (!isfinite(target) || target <= 0 || target >= BENCH_PRESSURE_CUTOFF_KPA ||
      BENCH_PRESSURE_CUTOFF_KPA >= sensorLimit) {
    Serial.println(F("Pump disabled: need target < cutoff < sensor range."));
    return false;
  }

  benchTargetKPa = useVision ? 0.0f : target;
  Serial.println(F("Bench test active. Send x to stop."));
  Serial.println(F("target_kPa,measured_kPa,pwm"));
  hx.request();
  lastBenchReadingMs = millis();
  lastBenchReportMs = lastBenchReadingMs;
  benchNeedsPriming = true;
  consecutiveZeroReadings = 0;
  benchUsesVision = useVision;
  visionCommandLength = 0;
  lastVisionCommandMs = lastBenchReadingMs;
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
  startBench(FULL_BEND_PRESSURE_KPA * fraction, false);
}

void startVisionBench() {
  if (!isfinite(VISION_FULL_CURVATURE_PER_M) || VISION_FULL_CURVATURE_PER_M <= 0) {
    Serial.println(F("Set a positive full-scale vision curvature."));
    Serial.println(F("VISION_REJECTED"));
  } else if (startBench(VISION_MAX_PRESSURE_KPA, true)) {
    Serial.println(F("VISION_ARMED"));
  } else {
    Serial.println(F("VISION_REJECTED"));
  }
}

void applyVisionCommand() {
  if (visionCommand[0] == 'N' && visionCommand[1] == '\0') {
    benchTargetKPa = 0.0f;
  } else if (visionCommand[0] == 'C' && visionCommand[1] == ',') {
    char *end;
    const char *payload = visionCommand + 2;
    float curvature = strtod(payload, &end);
    if (end == payload || *end != '\0' || !isfinite(curvature) || curvature < 0) {
      stopBench(F("Invalid curvature command. Pump off."));
      return;
    }
    float fraction = min(1.0f, curvature / VISION_FULL_CURVATURE_PER_M);
    benchTargetKPa = VISION_MAX_PRESSURE_KPA * fraction;
  } else {
    stopBench(F("Unknown vision command. Pump off."));
    return;
  }

  lastVisionCommandMs = millis();
  if (benchTargetKPa == 0.0f) setPumpPwm(0);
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
  if (!hx.is_ready()) {
    if (now - lastBenchReadingMs >= BENCH_SENSOR_TIMEOUT_MS) {
      stopBench(F("Sensor timeout. Pump off."));
    }
    return;
  }

  int32_t raw = fetchRaw(true);
  lastBenchReadingMs = now;
  // Discard the first conversion in case the supply channel was selected.
  if (benchNeedsPriming) {
    benchNeedsPriming = false;
    return;
  }
  // A single zero can be a valid conversion; consecutive exact zeros indicate a stuck input.
  if (raw == 0) {
    if (++consecutiveZeroReadings >= 3) {
      stopBench(F("Sensor returned repeated raw zeros. Pump off."));
      return;
    }
  } else {
    consecutiveZeroReadings = 0;
  }
  float pressureKPa = toKPa(raw);
  if (isSaturated(raw) || !isfinite(pressureKPa)) {
    stopBench(F("Invalid pressure reading. Pump off."));
    return;
  }
  if (pressureKPa >= BENCH_PRESSURE_CUTOFF_KPA) {
    stopBench(F("Pressure cutoff reached. Pump off."));
    return;
  }

  float band = min(PRESSURE_DEADBAND_KPA, benchTargetKPa / 2.0f);
  if (benchTargetKPa <= 0.0f || pressureKPa >= benchTargetKPa) {
    setPumpPwm(0);
  } else if (pressureKPa <= benchTargetKPa - band) {
    setPumpPwm(BENCH_PUMP_PWM);
  }

  // Keep telemetry from blocking pressure sampling at 9600 baud.
  if (now - lastBenchReportMs >= BENCH_TELEMETRY_INTERVAL_MS &&
      Serial.availableForWrite() >= 48) {
    Serial.print(benchTargetKPa, 3);
    Serial.print(',');
    Serial.print(pressureKPa, 3);
    Serial.print(',');
    Serial.println(pumpPwm);
    lastBenchReportMs = now;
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
  Serial.println(F("Commands: z re-zero | c <kPa> calibrate | v supply channel | r rate"));
  Serial.println(F("          m min/max | p CSV/plotter | s pause/resume | h help"));
  Serial.println(F("          a curvature test | b hold 3.0 kPa | V arm vision | x stop pump"));
}

void printHeader() {
  if (!plotterMode) Serial.println(F("t_ms,raw,delta,kPa,flag"));
}

// ------------------------------------------------------------------

void setup() {
  pinMode(motorPin, OUTPUT);
  digitalWrite(motorPin, LOW);
  Serial.begin(9600);
  Serial.setTimeout(50);
  delay(1500);
  Serial.println();
  Serial.print(F("HX710B pressure test, HX710AB library "));
  Serial.println(HX710AB_LIB_VERSION);
  Serial.print(F("DATA_PIN ")); Serial.print(DATA_PIN);
  Serial.print(F(", CLOCK_PIN ")); Serial.println(CLOCK_PIN);

  if (isfinite(VERIFIED_SENSOR_COUNTS_PER_KPA) && fabs(VERIFIED_SENSOR_COUNTS_PER_KPA) >= 1000) {
    countsPerKPa = VERIFIED_SENSOR_COUNTS_PER_KPA;
    calibrated = true;
  }
  hx.begin();
  waitForChip();

  int32_t raw;
  for (int i = 0; i < 3; i++) readRaw(raw);   // the first conversion may be on the power-up channel

  measureRate();
  zero();
  printHelp();
  Serial.println(F("Now blow gently into the tube: 'delta' should move by 100k-1M counts."));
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
        case 'z': zero(); break;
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
  if (!readRaw(raw)) {
    Serial.println(F("NO DATA (timeout)"));
    return;
  }

  bool sat = isSaturated(raw);
  seenReads++;
  if (sat) seenSat++;
  if (raw < seenMin) seenMin = raw;
  if (raw > seenMax) seenMax = raw;

  float kpa = toKPa(raw);
  if (plotterMode) {
    Serial.print(F("kPa:")); Serial.print(kpa, 3);
    Serial.print(F(",saturated:")); Serial.println(sat ? 1 : 0);
  } else {
    Serial.print(millis()); Serial.print(',');
    Serial.print(raw); Serial.print(',');
    Serial.print(raw - zeroRaw); Serial.print(',');
    Serial.print(kpa, 3); Serial.print(',');
    if (sat) Serial.print(F("SAT"));
    else if (!calibrated) Serial.print(F("est"));
    Serial.println();
  }
  delay(100);  

}
