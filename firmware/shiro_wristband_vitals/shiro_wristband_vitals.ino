/*
 * =========================================================================================
 *   SHIRO Wristband Tag - Physiological & Kinematic Telemetry Node (V5.7 - Protocol 2)
 *   Hardware: Seeed Studio XIAO ESP32-C6
 *   Sensors:  HW-605 (MAX30102 PPG) + MPU-6050 (6-DOF IMU) via I2C (SDA: D4, SCL: D5)
 *   Battery:  100k/100k Divider on BAT+ to D0
 *   Power:    Adaptive Throttling (3-min Passive Sleep Cycle + Active 1Hz Escalation)
 *   Safety:   On-Chip Triple-Phase Kinematic Fall State Machine (Chapter 4, Algorithm 3)
 *   Protocol: BLE broadcast, telemetry packet version 2 (docs/protocol.md) + GATT control
 *   Project:  MR-Patient Connect (SHIRO) - Final Year Project (RSWG7)
 *
 *   Serial log (USB, 115200): a [BROADCAST] line 5 times a second, and from V5.2 a
 *   [FALL CHECK] line for every drop-like event, saying how it ended and why.
 *   V5.3: 1 Hz live mode lasts 120 s (was 60 s), on a request and after a fall.
 *   V5.4 (final fixes): the accelerometer fills its own FIFO at 50 Hz, so a pause of the
 *   loop no longer loses samples (the 496 ms gap of bench finding 22); walking is found
 *   from the step rhythm (motion_classifier.h, F-3); live mode takes a length
 *   ("ACTIVE:<seconds>", 30-600) and can be stopped ("PASSIVE"); every [FALL CHECK] line
 *   and a [MOTION] line once a second give the direction of gravity on the sensor's axes
 *   (for the forearm-orientation rule).
 *   V5.5 (final fixes C1 and F-3, from the bench recording of 28 Nov 2026): a fall needs
 *   only one sample below 0.6 g before the impact (falls from kneeling were below 0.5 g
 *   for 20-80 ms), and the forearm must then lie flat and have turned at least 50 degrees
 *   (fall_detector.h, phase 4); walking also needs the forearm hanging, and the step
 *   rhythm is the strongest repeat at 0.36-1.3 s (motion_classifier.h).
 *   V5.6 (final fixes, 29 Nov 2026): the battery level no longer jumps when the cable is
 *   plugged in or pulled (battery_gauge.h): the charger's rise is taken off, and the level
 *   moves one way at most 1 % a minute. A [BATTERY] line every 10 s gives its numbers.
 *   V5.7 (final fixes, 29 Nov 2026): the pulse sensor (HW-605) was checked only at start-up;
 *   one that did not answer then stayed "PPG FAULT" until a restart. It is now set up
 *   again every 5 s while in fault, and a sensor that stops delivering samples for 3 s
 *   while awake goes to fault (and so is retried). The battery level is kept in flash and
 *   a restart shows the lower of it and the voltage's (a restart just after charging
 *   showed 48 % for a battery at 39 %); while charging it rises at most 1 % per 3 minutes.
 *
 *   Files in this sketch folder:
 *     fall_detector.h  - fall state machine, its fall-check report and its self-test
 *     shiro_packet.h   - telemetry packet (identical copy in shiro_anchor_node)
 *     vitals_filter.h  - accepted vitals range and beat smoothing
 *     motion_classifier.h - motion state from the step rhythm and the forearm (V5.4, V5.5)
 *     battery_gauge.h  - battery level from the voltage, charging and its settling (V5.6)
 *   The wristband and ALL anchors must run the same protocol version: flash them together.
 * =========================================================================================
 */

#include <Wire.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLEAdvertising.h>
#include "driver/usb_serial_jtag.h"
#include "esp_random.h"
#include "MAX30105.h"
#include "fall_detector.h"
#include "shiro_packet.h"
#include "vitals_filter.h"
#include "pulse_estimator.h"
#include "motion_classifier.h"
#include "battery_gauge.h"
#include <Preferences.h>

// Set to 1 for bench testing only: a firm shake (>= 1.8 g) then starts 1 Hz active
// mode without the dashboard. Must be 0 on a wristband worn by a patient.
#define SHIRO_DEBUG_SHAKE_WAKE 0

// Bench measurements: recorder for the raw pulse signal, USB serial only.
// Commands typed into the Serial Monitor (or sent by firmware/tools/record_ppg.bat),
// each followed by Enter:
//   rec [seconds]   record for 1 to 600 seconds (default 120)
//   stop            end the recording now
//   led <hex>       LED current for the next recording, 01 to FF (default 24)
// Nothing of this is sent by radio, and the normal operation is not changed
// while no recording runs.
#define SHIRO_PPG_RECORDER 1

// I2C Pin Configuration for Seeed Studio XIAO ESP32-C6
#define I2C_SDA D4
#define I2C_SCL D5
#define MPU_ADDR 0x68

// MPU-6050 registers and scaling
#define MPU_REG_SMPLRT_DIV   0x19
#define MPU_REG_CONFIG       0x1A
#define MPU_REG_ACCEL_CONFIG 0x1C
#define MPU_REG_FIFO_EN      0x23
#define MPU_REG_USER_CTRL    0x6A
#define MPU_REG_FIFO_COUNTH  0x72
#define MPU_REG_FIFO_R_W     0x74
#define MPU_REG_ACCEL_XOUT_H 0x3B
#define MPU_REG_PWR_MGMT_1   0x6B
#define MPU_REG_WHO_AM_I     0x75
#define MPU_ACCEL_RANGE_16G  0x18       // AFS_SEL = 3
const float MPU_LSB_PER_G = 2048.0f;    // sensitivity at +/-16 g

// V5.4: one accelerometer sample from the sensor's FIFO (see readMpuFifo)
struct ImuSample { float ax, ay, az, g; };
bool imuFifo = false;
const int IMU_BATCH_MAX = 40;          // read at most 0.8 s of samples per pass
unsigned long lastImuSampleMs = 0;     // time given to the newest sample (20 ms apart)
uint16_t imuFifoOverflows = 0;
// Bench build: 1 prints every accelerometer sample as a [RAW] line (for tuning on a computer;
// used for the recording of 28 Nov 2026). Off in the normal firmware.
#ifndef BENCH_RAW_LOG
#define BENCH_RAW_LOG 0
#endif
// The default +/-2 g range clips each axis at 2 g, so a 2.5 g impact could not
// be measured at all. In the bench tests of 14 Nov 2026 the +/-8 g range still
// clipped: most recorded impacts sat on its ceiling values (8.0, 11.3, 13.9 g).
// +/-16 g is the widest range of the sensor; one step is still below 0.001 g.

// Battery Sensing Configuration (XIAO ESP32-C6: 100k/100k Divider on BAT+ to D0)
#define BATTERY_ADC_PIN     D0
const float VOLTAGE_DIVIDER_RATIO = 2.0f; // Halved by 100k:100k divider

// Sensor Objects
MAX30105 particleSensor;
bool maxReady = false;
const uint8_t PPG_LED_CURRENT = 0x24;   // red and infrared LED current, about 7 mA
// V5.7: a pulse sensor in fault is set up again every 5 s; one that is awake but delivers
// no sample for 3 s (lost its power or its wires for a moment) goes to fault
unsigned long lastPpgRetry = 0;
unsigned long lastPpgSampleMs = 0;
bool ppgWasAwake = false;
const unsigned long PPG_RETRY_INTERVAL_MS = 5000;
const unsigned long PPG_SILENT_FAULT_MS = 3000;

// Raw pulse-signal recorder (see SHIRO_PPG_RECORDER above)
bool ppgRecording = false;
#if SHIRO_PPG_RECORDER
unsigned long ppgRecEndMs = 0;
uint32_t ppgSampleNo = 0;
uint8_t ppgLedLevel = PPG_LED_CURRENT;
char ppgCmd[24];
uint8_t ppgCmdLen = 0;
#endif

// -----------------------------------------------------------------------------
// Heart rate and SpO2: measured by pulse_estimator.h from the raw sensor signal.
// 0 = no reading (no skin contact, movement, or a pulse too weak to be sure).
// -----------------------------------------------------------------------------
PulseEstimator pulse;
int beatAvg = 0;
int spo2Avg = 0;
const uint32_t PPG_CONTACT_MIN = 50000;   // infrared level with skin in front of the sensor

long latestIR = 0;
long latestRed = 0;
int touchState = 0;
unsigned long lastValidContactTime = 0;

// -----------------------------------------------------------------------------
// Algorithm 3: On-Chip Triple-Phase Kinematic Fall State Machine (Chapter 4, Section 4.5.3)
// Implemented in fall_detector.h; thresholds are in defaultFallConfig() there.
// -----------------------------------------------------------------------------
FallDetector fallDetector;
bool isFallEmergency = false;   // mirrors fallDetector.emergency()

// -----------------------------------------------------------------------------
// Sensor health: a sensor that stops answering is reported, never papered over
// -----------------------------------------------------------------------------
bool imuFault = false;                              // accelerometer not delivering data
uint8_t imuFailStreak = 0;
uint8_t mpuWhoAmI = 0;
unsigned long lastImuRecoveryAttempt = 0;
const uint8_t IMU_FAULT_AFTER_FAILURES = 5;         // 5 failed reads in a row = 100 ms
const unsigned long IMU_RECOVERY_INTERVAL_MS = 2000;

// -----------------------------------------------------------------------------
// Adaptive Vitals Sampling & Power-Saving Engine (Chapter 4, Section 4.2.1)
// -----------------------------------------------------------------------------
enum VitalsSamplingMode {
  MODE_PASSIVE_SLEEP,
  MODE_PASSIVE_BURST,
  MODE_ACTIVE_STREAM
};

VitalsSamplingMode vitalsMode = MODE_PASSIVE_BURST; // Start with initial burst
bool maxSensorSleeping = false;
unsigned long lastVitalsBurstTime = 0;
unsigned long burstStartTime = 0;
unsigned long activeModeEndTime = 0;

const unsigned long PASSIVE_CYCLE_INTERVAL = 180000; // 3 Minutes (180s)
// A passive measurement runs until it has delivered a heart rate for 10 seconds, which
// takes about 22 s with a still arm (the first value needs about 12 s). When the arm
// moves or the signal is poor it keeps trying, for 90 s at most. It ends after 5 s when
// the sensor sees no skin at all (wristband not worn).
// Bench test of 14 Nov 2026: with a fixed length of 30 s, nine measurements in a row
// ended without a single value while the tester was using the keyboard.
const unsigned long BURST_MAX_DURATION     = 90000;  // 90 Seconds
const unsigned long BURST_NO_SKIN_TIMEOUT  = 5000;   // 5 Seconds
const uint8_t       BURST_READINGS_WANTED  = 10;     // seconds with a heart rate
uint8_t burstReadings = 0;
const unsigned long ACTIVE_STREAM_TIMEOUT  = 120000; // 120 s of 1 Hz streaming per trigger (V5.3; was 60 s)

// Kinematic Vector & Motion Classifier
float currentG = 1.0f;
const char* currentMotion = "STATIONARY";
MotionClassifier motionClassifier;   // V5.4: step rhythm over 2.5 s (motion_classifier.h)

const char* motionStateName(MotionState s) {
  return s == MOTION_STATE_WALKING ? "WALKING" : s == MOTION_STATE_HAND_MOVEMENT ? "HAND_MOVEMENT" : "STATIONARY";
}

// Direction of gravity on the sensor's axes: the acceleration averaged over about 0.4 s
// (V5.4, for the forearm-orientation rule). After a fall the arm lies on the floor; after
// an arm dropped while standing it hangs down: gravity falls on different axes.
float gravX = 0.0f, gravY = 0.0f, gravZ = 1.0f;

// Kept for reference only (V5.3): the 10-sample rule that F-3 replaced. Not used.
#if 0
const int MOTION_WINDOW_SIZE = 10;
float gHistory[MOTION_WINDOW_SIZE];
int gHistorySpot = 0;
int gHistoryCount = 0;

const char* classifyWristbandMotion(float g) {
  gHistory[gHistorySpot++] = g;
  gHistorySpot %= MOTION_WINDOW_SIZE;
  if (gHistoryCount < MOTION_WINDOW_SIZE) gHistoryCount++;

  if (gHistoryCount < 5) return "STATIONARY";

  float sumDiffSq = 0;
  float minG = 999.0;
  float maxG = -999.0;
  for (int i = 0; i < gHistoryCount; i++) {
    float diff = gHistory[i] - 1.0f;
    sumDiffSq += diff * diff;
    if (gHistory[i] < minG) minG = gHistory[i];
    if (gHistory[i] > maxG) maxG = gHistory[i];
  }
  float variance = sumDiffSq / gHistoryCount;
  float p2p = maxG - minG;

  int zeroCrossings = 0;
  for (int i = 1; i < gHistoryCount; i++) {
    float prevDev = gHistory[i - 1] - 1.0f;
    float curDev = gHistory[i] - 1.0f;
    if ((prevDev > 0.04 && curDev < -0.04) || (prevDev < -0.04 && curDev > 0.04)) {
      zeroCrossings++;
    }
  }

  if (isFallEmergency) {
    return "FALL_EMERGENCY";
  }
  if (p2p >= 1.4 || maxG >= 2.2 || minG <= 0.3) {
    return "HAND_MOVEMENT";
  }
  if (zeroCrossings >= 3 && p2p >= 0.28 && variance >= 0.012) {
    return "WALKING";
  }
  if (p2p >= 0.16 || fabs(g - 1.0f) > 0.15 || variance >= 0.004) {
    return "HAND_MOVEMENT";
  }
  return "STATIONARY";
}
#endif

// -----------------------------------------------------------------------------
// Battery Sensing & Charging Logic (V5.6: battery_gauge.h)
// -----------------------------------------------------------------------------
// The level comes from BatteryGauge: the median and average of the readings, the
// charger's rise taken off while charging, and a level that moves one way only, at most
// 1 % a minute. Charging: the USB cable to a PC, or the voltage's step up on a charger.
BatteryGauge batteryGauge;
int currentBatteryPct = 100;
float currentVBat = 4.2f;
bool isCharging = false;
unsigned long lastBatteryCheckTime = 0;
const unsigned long BATTERY_CHECK_INTERVAL = 1000;
unsigned long lastBatteryLine = 0;
const unsigned long BATTERY_LINE_INTERVAL = 10000;

float readBatteryVoltage() {
  uint32_t rawMvSum = 0;
  const int SAMPLES = 16;
  for (int i = 0; i < SAMPLES; i++) {
    rawMvSum += analogReadMilliVolts(BATTERY_ADC_PIN);
    delayMicroseconds(500);
  }
  float vPin = (rawMvSum / (float)SAMPLES) / 1000.0f;
  float vBat = vPin * VOLTAGE_DIVIDER_RATIO;
  return vBat;
}

// V5.7: the level shown is kept in flash (when it changes, from 15 s after start), so a
// restart does not show the voltage's level while the battery is still raised by charging
Preferences batteryStore;
bool batteryStoreOpen = false;
int batteryPctSaved = -1;

void restoreBatteryLevel() {
  batteryStoreOpen = batteryStore.begin("shiro_bat", false);
  if (!batteryStoreOpen) return;
  batteryPctSaved = batteryStore.getShort("pct", -1);
  if (batteryPctSaved >= 0) batteryGauge.restoreLevel(batteryPctSaved, (uint32_t)millis());
}

void updateBattery(unsigned long now) {
  batteryGauge.update(readBatteryVoltage(), usb_serial_jtag_is_connected(), (uint32_t)now);
  currentVBat = batteryGauge.voltage();
  currentBatteryPct = batteryGauge.percent();
  isCharging = batteryGauge.isCharging();
  if (batteryStoreOpen && now >= 15000 && currentBatteryPct != batteryPctSaved) {
    batteryStore.putShort("pct", (int16_t)currentBatteryPct);
    batteryPctSaved = currentBatteryPct;
  }
}

// -----------------------------------------------------------------------------
// HW-605 (MAX30102) set-up, at start and again while it is in fault (V5.7)
// -----------------------------------------------------------------------------
bool initPulseSensor() {
  bool ok = particleSensor.begin(Wire, I2C_SPEED_STANDARD);
  if (ok) {
    // 400 samples per second averaged by 4 = 100 samples per second, red + infrared
    particleSensor.setup(PPG_LED_CURRENT, 4, 2, 400, 411, 4096);
    particleSensor.setPulseAmplitudeRed(PPG_LED_CURRENT);
    particleSensor.setPulseAmplitudeGreen(0);
  }
  // The library's begin() starts the bus on its default pins: back to ours (the MPU-6050 shares it)
  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(100000);
  return ok;
}

// -----------------------------------------------------------------------------
// BLE Dynamic Broadcast & GATT Control Receiver
// -----------------------------------------------------------------------------
#define SHIRO_SERVICE_UUID        "4fafc201-1fb5-459e-8fcc-c5c9c331914b"
#define SHIRO_CONTROL_CHAR_UUID   "beb5483e-36e1-4688-b7f5-ea07361b26a8"

bool deviceConnected = false;

class MyServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* pServer) {
    deviceConnected = true;
    Serial.println("\n[BLE SERVER] Central Client Connected!");
  }
  void onDisconnect(BLEServer* pServer) {
    deviceConnected = false;
    Serial.println("[BLE SERVER] Central Client Disconnected. Resuming advertisement.");
    BLEDevice::startAdvertising();
  }
};

class ControlCallback : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* pCharacteristic) {
    // KEY LOGIC (V5.4): "PASSIVE" ends live vitals now (a fall alert keeps them on until its
    // hold is over); "ACTIVE:<seconds>" streams for that long (30-600 s); anything else,
    // including the plain "ACTIVE" of older anchors, streams for 120 s.
    String value = pCharacteristic->getValue();
    value.trim();
    if (value.length() == 0) return;
    if (value.equalsIgnoreCase("PASSIVE")) {
      activeModeEndTime = millis();
      Serial.println("[BLE GATT CMD] Received 'PASSIVE' -> live vitals stopped; back to a measurement every 3 minutes.");
      return;
    }
    unsigned long seconds = ACTIVE_STREAM_TIMEOUT / 1000UL;
    if (value.startsWith("ACTIVE:")) {
      long asked = value.substring(7).toInt();
      if (asked >= 30 && asked <= 600) seconds = (unsigned long)asked;
    }
    Serial.printf("[BLE GATT CMD] Received '%s' -> 1 Hz Active Mode for %lu s!\n", value.c_str(), seconds);
    activeModeEndTime = millis() + seconds * 1000UL;
  }
};

unsigned long lastBleTransmitTime = 0;
const unsigned long BLE_TRANSMIT_INTERVAL = 200; // 5 Hz update rate

uint8_t currentMotionCode() {
  if (isFallEmergency || strcmp(currentMotion, "FALL_EMERGENCY") == 0) return shiro::MOTION_FALL_EMERGENCY;
  if (strcmp(currentMotion, "WALKING") == 0) return shiro::MOTION_WALKING;
  if (strcmp(currentMotion, "HAND_MOVEMENT") == 0) return shiro::MOTION_HAND_MOVEMENT;
  return shiro::MOTION_STATIONARY;
}

// KEY LOGIC: the wristband never connects to anything for normal monitoring. It puts its
// readings (the 15-byte packet of shiro_packet.h: heart rate, SpO2, motion, battery,
// fall flags) into the "manufacturer data" of its BLE advertisement, which it repeats
// every 62.5-100 ms. Every anchor in range hears the same broadcast: one anchor measures
// the signal strength (for the position) and decodes the vitals at the same time.
void updateBleAdvertisement() {
  if (deviceConnected) {
    // Crucial: Do NOT modify BLE advertisement while a GATT client connection is active
    return;
  }

  BLEAdvertising* pAdvertising = BLEDevice::getAdvertising();

  BLEAdvertisementData advData;
  advData.setFlags(0x06); // General Discoverable Mode, BR/EDR Not Supported

  // Telemetry packet version 2: layout in shiro_packet.h and docs/protocol.md
  shiro::Telemetry t;
  t.bpm = (uint8_t)beatAvg;                // 0 = no valid reading
  t.spo2 = (uint8_t)spo2Avg;               // 0 = no valid reading
  t.motion = currentMotionCode();
  t.battery = shiro::clampPercent(currentBatteryPct);
  t.charging = isCharging;
  t.contact = (touchState != 0);
  t.fall = isFallEmergency;
  t.active = (vitalsMode == MODE_ACTIVE_STREAM);
  t.imuFault = imuFault;
  t.ppgFault = !maxReady;
  t.g = imuFault ? 0.0f : currentG;
  t.fallSeq = fallDetector.eventCounter();
  t.impactG = fallDetector.peakImpactG();
  t.freefallG = fallDetector.minFreefallG();
  t.stillG = fallDetector.stillnessG();

  uint8_t mData[shiro::PACKET_V2_LENGTH];
  shiro::encodePacketV2(t, mData);

  advData.setManufacturerData(String((char*)mData, shiro::PACKET_V2_LENGTH));
  pAdvertising->setAdvertisementData(advData);
}

// -----------------------------------------------------------------------------
// MPU-6050 Helper Functions
// -----------------------------------------------------------------------------
bool mpuWrite(uint8_t reg, uint8_t value) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission(true) == 0;
}

bool mpuRead(uint8_t reg, uint8_t* buffer, uint8_t count) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) {
    return false;
  }
  if (Wire.requestFrom((uint8_t)MPU_ADDR, count, (uint8_t)true) != count) {
    return false;
  }
  for (uint8_t i = 0; i < count; i++) {
    buffer[i] = (uint8_t)Wire.read();
  }
  return true;
}

// Wakes the sensor, selects the +/-16 g range and reads the setting back.
// Returns false when the sensor does not answer or did not accept the range.
bool initMPU6050() {
  uint8_t who = 0;
  if (!mpuRead(MPU_REG_WHO_AM_I, &who, 1)) return false;
  mpuWhoAmI = who;

  if (!mpuWrite(MPU_REG_PWR_MGMT_1, 0x00)) return false;   // wake from sleep
  delay(30);
  if (!mpuWrite(MPU_REG_ACCEL_CONFIG, MPU_ACCEL_RANGE_16G)) return false;

  uint8_t accelConfig = 0;
  if (!mpuRead(MPU_REG_ACCEL_CONFIG, &accelConfig, 1)) return false;
  if ((accelConfig & 0x18) != MPU_ACCEL_RANGE_16G) return false;
  imuFifo = startMpuFifo();   // V5.4; on failure the sensor is read directly, 50 times a second
  lastImuSampleMs = millis();
  return true;
}

// ----- V5.4: the sensor's own FIFO -----
// KEY LOGIC: the MPU-6050 samples at exactly 50 Hz into its 1024-byte FIFO (6 bytes a
// sample: about 3.4 s). The loop reads whatever has piled up, so a pause of the loop
// (a BLE connection, Serial output, the battery reading) no longer loses a sample, or the
// peak of an impact. Without the FIFO the sensor is read directly, as before.

bool startMpuFifo() {
  if (!mpuWrite(MPU_REG_CONFIG, 0x01)) return false;        // low-pass 184 Hz, 1 kHz internal rate
  if (!mpuWrite(MPU_REG_SMPLRT_DIV, 19)) return false;      // 1 kHz / (1 + 19) = 50 Hz
  if (!mpuWrite(MPU_REG_FIFO_EN, 0x00)) return false;
  if (!mpuWrite(MPU_REG_USER_CTRL, 0x04)) return false;     // empty the FIFO
  delay(2);
  if (!mpuWrite(MPU_REG_FIFO_EN, 0x08)) return false;       // accelerometer only
  if (!mpuWrite(MPU_REG_USER_CTRL, 0x40)) return false;     // FIFO on
  return true;
}

bool toSample(const uint8_t* raw, ImuSample& s) {
  int16_t rawX = (int16_t)((raw[0] << 8) | raw[1]);
  int16_t rawY = (int16_t)((raw[2] << 8) | raw[3]);
  int16_t rawZ = (int16_t)((raw[4] << 8) | raw[5]);
  if (rawX == 0 && rawY == 0 && rawZ == 0) return false;   // sensor reset into sleep
  s.ax = rawX / MPU_LSB_PER_G;
  s.ay = rawY / MPU_LSB_PER_G;
  s.az = rawZ / MPU_LSB_PER_G;
  s.g = sqrt(s.ax * s.ax + s.ay * s.ay + s.az * s.az);
  return true;
}

// Reads the samples waiting in the FIFO (oldest first). Returns false on a read error.
bool readMpuFifo(ImuSample* out, int& n) {
  n = 0;
  uint8_t c[2];
  if (!mpuRead(MPU_REG_FIFO_COUNTH, c, 2)) return false;
  uint16_t bytes = (uint16_t)((c[0] << 8) | c[1]);
  if (bytes >= 1020) {
    // Full: the oldest samples are already lost. Start again cleanly.
    imuFifoOverflows++;
    mpuWrite(MPU_REG_USER_CTRL, 0x44);   // reset + on
    Serial.printf("[IMU] FIFO overflow #%u (the loop paused > 3 s): samples lost, FIFO restarted.\n", (unsigned)imuFifoOverflows);
    return true;
  }
  int waiting = bytes / 6;
  if (waiting > IMU_BATCH_MAX) waiting = IMU_BATCH_MAX;
  uint8_t raw[120];                      // up to 20 samples per I2C read
  while (n < waiting) {
    int chunk = waiting - n > 20 ? 20 : waiting - n;
    if (!mpuRead(MPU_REG_FIFO_R_W, raw, (uint8_t)(chunk * 6))) return false;
    for (int i = 0; i < chunk; i++) {
      if (toSample(raw + i * 6, out[n])) n++;
      else { waiting--; }
    }
  }
  return true;
}

// Reads the total acceleration in g. Returns false when the read failed; the
// caller must then treat the sample as missing (it is never replaced by 1.0 g).
bool readMPU6050TotalG(float& totalG) {
  uint8_t raw[6];
  if (!mpuRead(MPU_REG_ACCEL_XOUT_H, raw, 6)) {
    return false;
  }

  int16_t rawX = (int16_t)((raw[0] << 8) | raw[1]);
  int16_t rawY = (int16_t)((raw[2] << 8) | raw[3]);
  int16_t rawZ = (int16_t)((raw[4] << 8) | raw[5]);

  // All three axes exactly zero means the sensor has reset into sleep mode.
  // Real free-fall still shows sensor noise on at least one axis.
  if (rawX == 0 && rawY == 0 && rawZ == 0) {
    return false;
  }

  float ax = rawX / MPU_LSB_PER_G;
  float ay = rawY / MPU_LSB_PER_G;
  float az = rawZ / MPU_LSB_PER_G;
  totalG = sqrt(ax * ax + ay * ay + az * az);
  return true;
}

#if SHIRO_PPG_RECORDER
// -----------------------------------------------------------------------------
// Raw pulse-signal recorder (bench measurements over USB serial)
//
// Lines written while a recording runs:
//   P,<sample>,<infrared>,<red>,<g x 100>     every sample (100 per second)
//   E,<sample>,<rate>,<strength x 100>,<BPM reported>,<SpO2 reported>,<microseconds>   every estimate (one per second)
//   T,<sample>,<millis>                       every 100 samples, to check the sample rate
// -----------------------------------------------------------------------------
void ppgSetLed(uint8_t level) {
  if (!maxReady) return;
  particleSensor.setPulseAmplitudeIR(level);
  particleSensor.setPulseAmplitudeRed(level);
  ppgLedLevel = level;
}

void ppgStop(const char* reason) {
  if (!ppgRecording) return;
  ppgRecording = false;
  Serial.printf("[PPG-REC] end samples=%lu reason=%s\n", (unsigned long)ppgSampleNo, reason);
  // A changed LED current applies to one recording only
  if (ppgLedLevel != PPG_LED_CURRENT) ppgSetLed(PPG_LED_CURRENT);
}

void ppgHandleCommand(const char* cmd) {
  if (strncmp(cmd, "rec", 3) == 0) {
    if (!maxReady) {
      Serial.println("[PPG-REC] error: the pulse sensor is not available");
      return;
    }
    long seconds = atol(cmd + 3);
    if (seconds <= 0) seconds = 120;
    if (seconds > 600) seconds = 600;
    unsigned long now = millis();
    ppgRecEndMs = now + (unsigned long)seconds * 1000UL;
    activeModeEndTime = ppgRecEndMs + 1000;   // keeps the pulse sensor awake for the recording
    ppgSampleNo = 0;
    ppgRecording = true;
    Serial.printf("[PPG-REC] start seconds=%ld led=0x%02X sample_hz=100\n", seconds, (unsigned)ppgLedLevel);
  } else if (strncmp(cmd, "stop", 4) == 0) {
    ppgStop("command");
  } else if (strncmp(cmd, "led", 3) == 0) {
    long level = strtol(cmd + 3, NULL, 16);
    if (level < 1 || level > 255) {
      Serial.println("[PPG-REC] error: led needs a hex value from 01 to FF");
      return;
    }
    ppgSetLed((uint8_t)level);
    Serial.printf("[PPG-REC] led=0x%02X\n", (unsigned)ppgLedLevel);
  } else {
    Serial.println("[PPG-REC] commands: rec [seconds] | stop | led <hex 01..FF>");
  }
}

void ppgPollSerial() {
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n' || c == '\r') {
      if (ppgCmdLen > 0) {
        ppgCmd[ppgCmdLen] = '\0';
        ppgCmdLen = 0;
        ppgHandleCommand(ppgCmd);
      }
    } else if (ppgCmdLen < sizeof(ppgCmd) - 1) {
      ppgCmd[ppgCmdLen++] = c;
    }
  }
}
#endif  // SHIRO_PPG_RECORDER

// -----------------------------------------------------------------------------
// Fall-check report (V5.2): one Serial line for every drop-like event, saying
// how it ended and why, so a drop that raised no alarm shows which phase failed.
// Serial only; nothing is sent. Also says when the 45 s alert hold is over.
// -----------------------------------------------------------------------------
static uint16_t reportedFallChecks = 0;
static bool reportedFallHold = false;

void reportFallChecks() {
  // Left out while a raw pulse recording runs (the lines would sit between the samples)
  if (ppgRecording) {
    reportedFallChecks = fallDetector.checkCount();
    reportedFallHold = fallDetector.emergency();
    return;
  }
  if (fallDetector.checkCount() != reportedFallChecks) {
    reportedFallChecks = fallDetector.checkCount();
    const FallCheck& c = fallDetector.lastCheck();
    const FallConfig& k = fallDetector.config();
    const char* mode = vitalsMode == MODE_ACTIVE_STREAM ? "1Hz ACTIVE" : (vitalsMode == MODE_PASSIVE_BURST ? "3m BURST" : "3m SLEEP");
    switch (c.outcome) {
      case FALL_CHECK_CONFIRMED:
        Serial.printf("[FALL CHECK] FALL | free-fall %lu ms (needs %lu), lowest %.2f g | impact %.2f g (needs %.2f) | motion after %.2f g (limit %.2f) | forearm %.2f g (limit %.2f), turned %.0f deg (needs %.0f) | largest sample gap %lu ms | %s\n",
                      (unsigned long)c.freefallMs, (unsigned long)k.freefallMinMs, c.lowestG, c.impactG, k.impactG,
                      c.motionG, c.limitG, c.forearmLevel, k.maxForearmLevel, c.turnDeg, k.minTurnDeg,
                      (unsigned long)c.largestGapMs, mode);
        break;
      case FALL_CHECK_FOREARM:
        // V5.5: still after an impact, but the forearm hangs, is slanted or did not turn
        Serial.printf("[FALL CHECK] no alarm: FOREARM NOT LYING FLAT | impact %.2f g, lowest %.2f g before it | motion after %.2f g | forearm %.2f g (limit %.2f), turned %.0f deg (needs %.0f) | %s\n",
                      c.impactG, c.lowestG, c.motionG, c.forearmLevel, k.maxForearmLevel, c.turnDeg, k.minTurnDeg, mode);
        break;
      case FALL_CHECK_MOVING:
        Serial.printf("[FALL CHECK] no alarm: MOVING after the impact | free-fall %lu ms, lowest %.2f g | impact %.2f g | motion after %.2f g, limit %.2f%s | largest sample gap %lu ms | %s\n",
                      (unsigned long)c.freefallMs, c.lowestG, c.impactG, c.motionG, c.limitG,
                      c.impactG < k.softImpactG ? " (impact below 4 g)" : "", (unsigned long)c.largestGapMs, mode);
        break;
      case FALL_CHECK_NO_IMPACT:
        Serial.printf("[FALL CHECK] no alarm: NO IMPACT | free-fall %lu ms, lowest %.2f g | highest after it %.2f g, needs above %.2f within %lu ms | largest sample gap %lu ms | %s\n",
                      (unsigned long)c.freefallMs, c.lowestG, c.impactG, k.impactG, (unsigned long)k.impactMaxMs,
                      (unsigned long)c.largestGapMs, mode);
        break;
      case FALL_CHECK_FREEFALL_SHORT:
        Serial.printf("[FALL CHECK] no alarm: FREE-FALL TOO SHORT | below %.2f g for %lu ms (needs %lu), lowest %.2f g | highest after it %.2f g | largest sample gap %lu ms | %s\n",
                      k.freefallG, (unsigned long)c.freefallMs, (unsigned long)k.freefallMinMs, c.lowestG, c.impactG,
                      (unsigned long)c.largestGapMs, mode);
        break;
      default:
        break;
    }
    // V5.4: where gravity falls on the sensor's axes right now (about 0.4 s average): lying
    // on the floor and an arm hanging down differ here (forearm-orientation rule)
    if (imuFifo) {
      Serial.printf("[FALL CHECK]   gravity on the sensor: x %.2f y %.2f z %.2f g\n", gravX, gravY, gravZ);
    }
  }
  const bool hold = fallDetector.emergency();
  if (reportedFallHold && !hold) Serial.println("[FALL] Alert hold over: watching for falls again.");
  reportedFallHold = hold;
}

// -----------------------------------------------------------------------------
// Arduino Setup
// -----------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(1500);

  Serial.println("\n==========================================================");
  Serial.println("  SHIRO Wristband Tag - Adaptive Telemetry (V5.7 - Protocol 2)");
  Serial.println("  Hardware: Seeed Studio XIAO ESP32-C6");
  Serial.println("==========================================================");

  // 1. Initialize Hardware I2C (100 kHz Standard Speed)
  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(100000);

  // 2. Initialize MPU-6050 (+/-16 g) and verify that it answers
  imuFault = !initMPU6050();
  if (!imuFault) {
    Serial.printf("[OK] MPU-6050 ready: +/-16 g range, WHO_AM_I = 0x%02X, %s.\n", mpuWhoAmI,
                  imuFifo ? "50 Hz into its FIFO (no sample lost in a pause)" : "FIFO not available: read directly");
    if (mpuWhoAmI != 0x68 && mpuWhoAmI != 0x70 && mpuWhoAmI != 0x71 && mpuWhoAmI != 0x72 && mpuWhoAmI != 0x98) {
      Serial.println("[WARN] Unexpected WHO_AM_I value: check the readings of this sensor before trusting them.");
    }
  } else {
    Serial.println("[FAIL] MPU-6050 not responding or range not accepted.");
    Serial.println("       Fall detection is OFF. The fault is reported in every packet.");
  }

  // 3. Self-test of the fall state machine with built-in traces (no sensor involved)
  FallSelfTestResult selfTest = runFallSelfTest();
  Serial.printf("[SELF-TEST] Fall detector: %s (fall: %s, soft fall: %s, no free-fall: %s, movement: %s, arm drop while standing: %s)\n",
                selfTest.passed() ? "PASS" : "FAIL",
                selfTest.fallDetected ? "detected" : "MISSED",
                selfTest.softFallDetected ? "detected" : "MISSED",
                selfTest.shortDipIgnored ? "ignored" : "FALSE ALARM",
                selfTest.movementIgnored ? "ignored" : "FALSE ALARM",
                selfTest.armDropIgnored ? "ignored" : "FALSE ALARM");

  // 4. Initialize HW-605 (MAX30102)
  maxReady = initPulseSensor();
  if (maxReady) {
    Serial.println("[OK] HW-605 (MAX30102) Initialized.");
  } else {
    Serial.println("[FAIL] HW-605 not responding. Vitals are OFF until it answers (tried again every 5 s).");
    Serial.println("       The fault is reported in every packet.");
  }
  lastPpgRetry = millis();

  // 5. Initialize Battery Sense ADC (Pin D0)
  pinMode(BATTERY_ADC_PIN, INPUT);
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  restoreBatteryLevel();
  if (batteryPctSaved >= 0) Serial.printf("[OK] Battery level kept from before the restart: %d%%\n", batteryPctSaved);
  updateBattery(millis());
  Serial.printf("[OK] Battery Monitoring Initialized: %.2fV (%d%%)%s\n", currentVBat, currentBatteryPct,
                isCharging ? ", charging" : "");

  // 6. Initialize BLE Device, GATT Server & Control Characteristic
  BLEDevice::init("SHIRO-WRISTBAND");
  BLEServer* pServer = BLEDevice::createServer();
  pServer->setCallbacks(new MyServerCallbacks());
  BLEService* pService = pServer->createService(SHIRO_SERVICE_UUID);
  BLECharacteristic* pChar = pService->createCharacteristic(
                               SHIRO_CONTROL_CHAR_UUID,
                               BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR
                             );
  pChar->setCallbacks(new ControlCallback());
  pService->start();

  // The fall counter starts at a random value, so a wristband that restarts
  // cannot repeat the counter of a fall it reported shortly before.
  fallDetector.seedCounter((uint8_t)(esp_random() & 0xFF));

  // 7. Start Continuous BLE Broadcast
  BLEAdvertising* pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->setMinInterval(100);
  pAdvertising->setMaxInterval(160);

  BLEAdvertisementData scanRespData;
  scanRespData.setName("SHIRO-WRISTBAND");
  scanRespData.setCompleteServices(BLEUUID(SHIRO_SERVICE_UUID));
  pAdvertising->setScanResponseData(scanRespData);

  updateBleAdvertisement();
  pAdvertising->start();

  burstStartTime = millis();
  lastVitalsBurstTime = millis();

  Serial.printf("[OK] Dual BLE Broadcast + GATT Server Active! MAC: %s\n", BLEDevice::getAddress().toString().c_str());
  Serial.printf("[OK] Telemetry packet version %u, %u bytes.\n", (unsigned)shiro::PACKET_VERSION, (unsigned)shiro::PACKET_V2_LENGTH);
  Serial.println(">>> Ready: 3-min passive cycle + 1Hz on-demand/fall escalation <<<\n");
}

// -----------------------------------------------------------------------------
// Arduino Main Loop
// -----------------------------------------------------------------------------
void loop() {
  unsigned long now = millis();

#if SHIRO_PPG_RECORDER
  ppgPollSerial();
  if (ppgRecording && (long)(now - ppgRecEndMs) >= 0) ppgStop("time");
#endif

  // 1. High-Frequency Kinematic Sampling (~50 Hz) for Algorithm 3 Fall Detection
  //    V5.4: the samples come from the sensor's FIFO, each 20 ms after the one before
  static unsigned long lastImuTime = 0;
  if (now - lastImuTime >= 20) {
    lastImuTime = now;

    ImuSample batch[IMU_BATCH_MAX];
    int batchCount = 0;
    bool sampleOk = false;
    bool attempted = true;
    if (!imuFault) {
      if (imuFifo) sampleOk = readMpuFifo(batch, batchCount);
      else { float g = 0.0f; sampleOk = readMPU6050TotalG(g); if (sampleOk) { batch[0] = { gravX, gravY, gravZ, g }; batchCount = 1; } }
    } else if (now - lastImuRecoveryAttempt >= IMU_RECOVERY_INTERVAL_MS) {
      // A failed sensor is retried every 2 seconds, not 50 times a second, so a
      // stuck I2C bus cannot slow down the pulse sensor and the broadcast.
      lastImuRecoveryAttempt = now;
      sampleOk = initMPU6050();
      batchCount = 0;
    } else {
      attempted = false;
    }

    if (sampleOk) {
      imuFailStreak = 0;
      if (imuFault) {
        imuFault = false;
        Serial.println("[IMU] Accelerometer is delivering data again. Fall detection is back ON.");
      }
      // Times: 20 ms apart; brought back to the clock when they drift (after an overflow)
      if ((long)(now - lastImuSampleMs) > 200 + 20L * batchCount || (long)(lastImuSampleMs - now) > 200) {
        lastImuSampleMs = now - 20UL * batchCount;
      }
#if BENCH_RAW_LOG
      // Bench build only: every sample in milli-g (x,y,z) so the motion and fall rules can be
      // tuned on a computer from real walks and falls
      if (batchCount > 0) {
        static char rawLine[24 + IMU_BATCH_MAX * 20];
        int pos = snprintf(rawLine, sizeof(rawLine), "[RAW] %lu", now);
        for (int i = 0; i < batchCount && pos < (int)sizeof(rawLine) - 20; i++) {
          pos += snprintf(rawLine + pos, sizeof(rawLine) - pos, " %d,%d,%d",
                          (int)(batch[i].ax * 1000.0f), (int)(batch[i].ay * 1000.0f), (int)(batch[i].az * 1000.0f));
        }
        Serial.println(rawLine);
      }
#endif
      for (int i = 0; i < batchCount; i++) {
        const ImuSample& s = batch[i];
        const unsigned long t = imuFifo ? (lastImuSampleMs += 20) : now;
        currentG = s.g;
        if (imuFifo) {
          gravX += (s.ax - gravX) * 0.05f;
          gravY += (s.ay - gravY) * 0.05f;
          gravZ += (s.az - gravZ) * 0.05f;
        }
        motionClassifier.update(s.g, imuFifo ? s.ax : NAN);   // V5.5: the forearm axis too
        if (imuFifo ? fallDetector.update(s.g, t, s.ax, s.ay, s.az) : fallDetector.update(s.g, t)) {
          activeModeEndTime = now + ACTIVE_STREAM_TIMEOUT; // Automatically engage 1 Hz streaming on emergency
          Serial.printf("\n[ALERT] *** ON-CHIP KINEMATIC FALL CONFIRMED! #%u | free-fall min %.2fg | impact %.2fg | post-impact motion %.2fg ***\n",
                        (unsigned)fallDetector.eventCounter(), fallDetector.minFreefallG(),
                        fallDetector.peakImpactG(), fallDetector.stillnessG());
        }
      }
      if (batchCount == 0) fallDetector.service(now);
    } else {
      // No sample: keep an existing alert running, but never feed a made-up value
      fallDetector.service(now);

      if (attempted && !imuFault) {
        if (imuFailStreak < 255) imuFailStreak++;
        if (imuFailStreak >= IMU_FAULT_AFTER_FAILURES) {
          imuFault = true;
          lastImuRecoveryAttempt = now;
          fallDetector.cancelPending();
          currentG = 0.0f;
          Serial.println("[IMU] FAULT: accelerometer stopped answering. Fall detection is OFF until it recovers.");
        }
      }
    }

    isFallEmergency = fallDetector.emergency();
    reportFallChecks();

    if (isFallEmergency) {
      currentMotion = "FALL_EMERGENCY";
    } else if (imuFault) {
      currentMotion = "STATIONARY"; // unknown; the fault flag tells receivers not to trust it
    } else if (sampleOk) {
      currentMotion = motionStateName(motionClassifier.state());
#if SHIRO_DEBUG_SHAKE_WAKE
      // Bench testing only: firm tap / shake triggers 1 Hz active mode
      static unsigned long lastTapWakeTime = 0;
      if (currentG >= 1.80f && (now - lastTapWakeTime > 3000)) {
        lastTapWakeTime = now;
        activeModeEndTime = now + ACTIVE_STREAM_TIMEOUT;
        Serial.println("[MOTION WAKE] Firm tap/shake detected -> Escalated to 1 Hz Active Mode!");
      }
#endif
    }
  }

  // KEY LOGIC: two power modes. Passive (normal): the pulse sensor sleeps and measures once
  // every 3 minutes. Active (1 Hz streaming for 120 s): after a confirmed fall, or when the
  // edge server asks for live vitals (the anchor writes "ACTIVE" over a short BLE connection).
  // 2. Power-Saving & Throttling Management (Section 4.2.1)
  // Decoupled from touchState: Active 1Hz mode only triggers on confirmed fall emergency or remote inspection
  bool shouldBeActive = isFallEmergency || (now < activeModeEndTime);

  if (shouldBeActive) {
    if (vitalsMode != MODE_ACTIVE_STREAM) {
      vitalsMode = MODE_ACTIVE_STREAM;
      if (maxSensorSleeping && maxReady) {
        particleSensor.wakeUp();
        maxSensorSleeping = false;
        Serial.println("[POWER] Escalated to 1 Hz Active Streaming (MAX30102 Awake)");
      }
    }
  } else {
    // Normal 3-minute passive cycle
    if (vitalsMode == MODE_ACTIVE_STREAM) {
      vitalsMode = MODE_PASSIVE_SLEEP;
      lastVitalsBurstTime = now;
      beatAvg = 0;
      spo2Avg = 0;
      touchState = 0;
      pulse.reset();
      if (!maxSensorSleeping && maxReady) {
        particleSensor.shutDown();
        maxSensorSleeping = true;
        Serial.println("[POWER] Active stream finished. MAX30102 entering low-power sleep. Vitals reset to 0.");
      }
    }

    if (vitalsMode == MODE_PASSIVE_SLEEP) {
      if (now - lastVitalsBurstTime >= PASSIVE_CYCLE_INTERVAL) {
        vitalsMode = MODE_PASSIVE_BURST;
        burstStartTime = now;
        burstReadings = 0;
        if (maxSensorSleeping && maxReady) {
          particleSensor.wakeUp();
          maxSensorSleeping = false;
          Serial.println("[POWER] Waking MAX30102 for a scheduled vitals measurement (up to 90 s).");
        }
      }
    } else if (vitalsMode == MODE_PASSIVE_BURST) {
      const unsigned long burstElapsed = now - burstStartTime;
      const bool enoughReadings = burstReadings >= BURST_READINGS_WANTED;
      const bool notWorn = burstElapsed >= BURST_NO_SKIN_TIMEOUT && touchState == 0;
      if (enoughReadings || notWorn || burstElapsed >= BURST_MAX_DURATION) {
        Serial.printf("[POWER] Vitals measurement ended after %lu s: %s (%u s with a heart rate).\n",
                      burstElapsed / 1000UL,
                      enoughReadings ? "done" : (notWorn ? "no skin contact" : "no steady pulse found"),
                      (unsigned)burstReadings);
        vitalsMode = MODE_PASSIVE_SLEEP;
        lastVitalsBurstTime = now;
        beatAvg = 0;
        spo2Avg = 0;
        touchState = 0;
        pulse.reset();
        if (!maxSensorSleeping && maxReady) {
          particleSensor.shutDown();
          maxSensorSleeping = true;
          Serial.println("[POWER] MAX30102 sleeping for 3 minutes. Vitals reset to 0.");
        }
      }
    }
  }

  // 3a. V5.7: the pulse sensor in fault is set up again every 5 s. Once it answers it
  //     joins the present mode: asleep in the 3-minute pause, awake in a measurement.
  if (!maxReady && now - lastPpgRetry >= PPG_RETRY_INTERVAL_MS) {
    lastPpgRetry = now;
    if (initPulseSensor()) {
      maxReady = true;
      ppgWasAwake = false;
      if (vitalsMode == MODE_PASSIVE_SLEEP) {
        particleSensor.shutDown();
        maxSensorSleeping = true;
      } else {
        maxSensorSleeping = false;
      }
      Serial.println("[PPG] HW-605 answers again: vitals are back on.");
    }
  }

  // 3. Process MAX30102 I2C Samples (Only when sensor is awake)
  if (maxReady && !maxSensorSleeping) {
    if (!ppgWasAwake) { ppgWasAwake = true; lastPpgSampleMs = now; }
    if (particleSensor.check() > 0) lastPpgSampleMs = now;

    while (particleSensor.available()) {
      uint32_t irVal  = particleSensor.getFIFOIR();
      uint32_t redVal = particleSensor.getFIFORed();
      particleSensor.nextSample();

      latestIR  = irVal;
      latestRed = redVal;

#if SHIRO_PPG_RECORDER
      if (ppgRecording) {
        if (ppgSampleNo % 100 == 0) Serial.printf("T,%lu,%lu\n", (unsigned long)ppgSampleNo, (unsigned long)millis());
        Serial.printf("P,%lu,%lu,%lu,%d\n", (unsigned long)ppgSampleNo, (unsigned long)irVal,
                      (unsigned long)redVal, (int)(currentG * 100.0f + 0.5f));
        ppgSampleNo++;
      }
#endif

      // Skin contact: lost only after 3.5 s without it, so a short slip does not flicker
      if (irVal > PPG_CONTACT_MIN) {
        touchState = 1;
        lastValidContactTime = now;
      } else if (now - lastValidContactTime > 3500) {
        touchState = 0;
      }

      // Heart rate and SpO2 (pulse_estimator.h). The estimator restarts by itself
      // when the sensor sees no skin or is at its ceiling for half a second.
#if SHIRO_PPG_RECORDER
      const unsigned long estimateStartUs = micros();
#endif
      const bool newEstimate = pulse.addSample(irVal, redVal);
      beatAvg = pulse.bpm();
      spo2Avg = pulse.spo2();
      if (newEstimate && beatAvg != 0 && burstReadings < 255) burstReadings++;   // one estimate per second
#if SHIRO_PPG_RECORDER
      if (ppgRecording && newEstimate) {
        // The last number is the time the estimate took, in microseconds
        Serial.printf("E,%lu,%d,%d,%d,%d,%lu\n", (unsigned long)ppgSampleNo, (int)(pulse.candidateBpm() + 0.5f),
                      (int)(pulse.strength() * 100.0f), beatAvg, spo2Avg, (unsigned long)(micros() - estimateStartUs));
      }
#else
      (void)newEstimate;
#endif
    }

    // Awake but no sample for 3 s: the sensor lost its power or its wires for a moment
    if (now - lastPpgSampleMs >= PPG_SILENT_FAULT_MS) {
      maxReady = false;
      ppgWasAwake = false;
      maxSensorSleeping = false;
      lastPpgRetry = now;
      beatAvg = 0;
      spo2Avg = 0;
      touchState = 0;
      pulse.reset();
#if SHIRO_PPG_RECORDER
      ppgStop("sensor fault");
#endif
      Serial.println("[PPG] FAULT: HW-605 delivered no sample for 3 s. Vitals are OFF until it answers (tried every 5 s).");
    }
  } else {
    ppgWasAwake = false;
  }

  // 4. Periodic Battery Check (Every 1 second)
  if (now - lastBatteryCheckTime >= BATTERY_CHECK_INTERVAL) {
    lastBatteryCheckTime = now;
    updateBattery(now);
  }
  // V5.6: the battery's numbers every 10 s (the level, the voltage, and while charging
  // the rise taken off: "measured" at the plug-in step, or the default)
  if (!ppgRecording && now - lastBatteryLine >= BATTERY_LINE_INTERVAL) {
    lastBatteryLine = now;
    Serial.printf("[BATTERY] %d%% shown, %d%% from the voltage | %.3f V, without the charger %.3f V | %s",
                  currentBatteryPct, batteryGauge.targetPercent(), currentVBat, batteryGauge.restVoltage(),
                  isCharging ? "charging" : "on battery");
    if (isCharging) Serial.printf(", rise %.3f V (%s)", batteryGauge.chargeRise(),
                                  batteryGauge.chargeRiseMeasured() ? "measured" : "default");
    Serial.println();
  }

  // 4b. V5.4: the motion state's numbers and the direction of gravity, once a second
  static unsigned long lastMotionLine = 0;
  if (!ppgRecording && now - lastMotionLine >= 1000) {
    lastMotionLine = now;
    Serial.printf("[MOTION] %s | sd %.3f g | rhythm %.2f at %.2f s | gravity x %.2f y %.2f z %.2f g\n",
                  currentMotion, motionClassifier.sd(), motionClassifier.rhythm(), motionClassifier.periodS(),
                  gravX, gravY, gravZ);
  }

  // 5. Update Dynamic BLE Broadcast (Every 200ms = 5 Hz)
  if (now - lastBleTransmitTime >= BLE_TRANSMIT_INTERVAL) {
    lastBleTransmitTime = now;
    updateBleAdvertisement();

    // The status line is left out while a raw recording runs (it would sit between the samples)
    if (!ppgRecording) {
      Serial.printf("[BROADCAST %s] BPM: %d | SpO2: %d%% | Bat: %d%%%s | G: %.2f | Motion: %s [%s]%s%s\n",
                    BLEDevice::getAddress().toString().c_str(),
                    beatAvg, spo2Avg, currentBatteryPct,
                    isCharging ? " (⚡ CHG)" : "", currentG, currentMotion,
                    vitalsMode == MODE_ACTIVE_STREAM ? "1Hz ACTIVE" : (vitalsMode == MODE_PASSIVE_BURST ? "3m BURST" : "3m SLEEP"),
                    imuFault ? " | IMU FAULT" : "", !maxReady ? " | PPG FAULT" : "");
    }
  }

  delay(5);
}
