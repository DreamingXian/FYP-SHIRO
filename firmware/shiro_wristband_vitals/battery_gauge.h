/*
 * =========================================================================================
 *   SHIRO Wristband - Battery level from the battery voltage (V5.6, final fixes)
 *
 *   Plain C++ with no Arduino dependency, so the same file is compiled into the
 *   wristband firmware and into the PC test program (firmware/tests).
 *
 *   The wristband has no charge counter, only the battery voltage (100k/100k divider
 *   on D0). The voltage is not the charge:
 *     - While charging, the charger pushes the voltage up by its current times the
 *       battery's internal resistance. Seen 29 Nov 2026: plugging the cable in moved
 *       the level from 7 % to 13 % at once; unplugging after an hour moved it from
 *       50 % to 36 % in seconds and on to 31 % in 4 minutes.
 *     - After charging, the voltage keeps sinking for minutes (the cell settles).
 *     - The ADC reading is noisy (radio bursts, the PPG LEDs): single readings jump
 *       by several percent.
 *   So the level is computed like this, once a second:
 *     1. The median of the last 9 readings, then a slow average (about 10 s).
 *     2. While charging, the charger's rise is taken off. It is measured at the moment
 *        the cable goes in (the step from the last voltage without it), default
 *        0.09 V when the wristband started on the cable. It fades near full (4.20 V),
 *        where the charger's current tapers off.
 *     3. The level shown only rises while charging and only falls while not: a rise of at
 *        most 1 % per 3 minutes (what the charger can add), a fall of at most 1 % a
 *        minute (1 % per 10 s below 15 %, so an empty battery is never hidden). A small
 *        difference (1 %) must last 2 minutes before it counts.
 *     4. Only when the voltage says 5 % more than shown for 5 minutes without charging, and
 *        30 minutes after any charging (the cell has settled), does the level jump up (a
 *        charger that was not noticed, a battery swapped, a level held back while charging).
 *   Charging is known from the USB connection, or, on a plain charger, from the step
 *   up of the voltage; it ends when the voltage falls clearly below its highest value
 *   since charging began (the step down when the cable is pulled).
 *
 *     5. V5.7: the level is kept across a restart (restoreLevel, from the firmware's flash).
 *        The battery cannot gain charge while the wristband is off, so after a restart the
 *        level is the lower of the kept one and the voltage's; seen 29 Nov 2026: a restart
 *        10 minutes after charging showed 48 % (the voltage still raised), the battery 39 %.
 *        The 30 minutes without a jump up (4.) also count from the restart.
 *
 *   Feed one reading per second to update(). Time is passed in, never read here.
 * =========================================================================================
 */
#ifndef SHIRO_BATTERY_GAUGE_H
#define SHIRO_BATTERY_GAUGE_H

#include <stdint.h>

// Battery level from the (discharge) voltage: the curve of V5.0, measured under the
// wristband's own load.
inline int batteryPercentFromVoltage(float v) {
  if (v >= 4.18f) return 100;
  if (v <= 3.30f) return 0;
  if (v >= 4.00f) return 85 + (int)((v - 4.00f) / (4.18f - 4.00f) * 15.0f);
  if (v >= 3.75f) return 50 + (int)((v - 3.75f) / (4.00f - 3.75f) * 35.0f);
  if (v >= 3.60f) return 20 + (int)((v - 3.60f) / (3.75f - 3.60f) * 30.0f);
  return (int)((v - 3.30f) / (3.60f - 3.30f) * 20.0f);
}

class BatteryGauge {
 public:
  static constexpr float DEFAULT_CHARGE_RISE = 0.09f;  // V: the step seen on 29 Nov 2026
  static constexpr float MIN_CHARGE_RISE = 0.03f;
  static constexpr float MAX_CHARGE_RISE = 0.20f;
  static constexpr float CHARGER_STEP = 0.05f;         // V: a rise this big within 5 s = a charger
  static constexpr float UNPLUG_DROP = 0.035f;          // V below the highest value while charging = unplugged
  static constexpr float FULL_V = 4.20f;
  static constexpr uint32_t RISE_MEASURE_MS = 10000;    // the step is read 10 s after the cable went in
  static constexpr uint32_t STEP_MS = 60000;            // at most 1 % a minute
  // While charging: at most 1 % per 3 minutes (20 % an hour), what the charger adds while
  // the wristband runs. The voltage overstates the charge more and more while charging (the
  // cell's own rise builds up on top of the step), so following it ran ahead: 29 Nov 2026,
  // 12 % -> 57 % shown in an hour, then a fall of 1 % a minute after the cable was pulled;
  // the battery itself had reached 32 % (20 % an hour).
  static constexpr uint32_t CHARGE_STEP_MS = 180000;
  static constexpr uint32_t LOW_STEP_MS = 10000;        // below LOW_PCT: 1 % per 10 s
  static constexpr int LOW_PCT = 15;
  static constexpr uint32_t SMALL_HOLD_MS = 120000;     // a 1 % difference must last 2 minutes
  static constexpr int RESYNC_PCT = 5;
  static constexpr uint32_t RESYNC_MS = 300000;
  static constexpr uint32_t SETTLE_MS = 1800000;      // no resync for 30 min after charging (the cell settles)

  BatteryGauge() { reset(); }

  // The level shown before the restart (0-100), before the first update(); nowMs: the time now.
  void restoreLevel(int pct, uint32_t nowMs) {
    if (pct < 0 || pct > 100) return;
    saved = pct;
    chargedOnce = true;     // as if just charged: no jump up for 30 minutes
    lastChargeMs = nowMs;
  }

  void reset() {
    count = 0;
    head = 0;
    started = false;
    smooth = 0.0f;
    charging = false;
    usbCharging = false;
    rise = DEFAULT_CHARGE_RISE;
    riseMeasured = false;
    riseDue = false;
    beforeCharge = 0.0f;
    chargeStartMs = 0;
    chargePeak = 0.0f;
    shown = 0;
    lastStepMs = 0;
    smallSinceMs = 0;
    smallPending = false;
    historyHead = 0;
    historyCount = 0;
    lastHistoryMs = 0;
    beforeSmooth = 0.0f;
    farPending = false;
    farSinceMs = 0;
    chargedOnce = false;
    lastChargeMs = 0;
    saved = -1;
  }

  // One battery reading (V, at the battery) and whether the USB cable carries data
  // (a PC: then it is surely charging). Call about once a second.
  void update(float volts, bool usb, uint32_t nowMs) {
    if (!(volts > 2.5f && volts < 5.0f)) return;   // not a battery reading (NaN, divider open)
    raw[head] = volts;
    head = (head + 1) % WINDOW;
    if (count < WINDOW) count++;
    const float med = median();
    smooth = started ? smooth + (med - smooth) * 0.1f : med;

    // The voltage of 5 s ago, for the charger's step up
    if (!started || (uint32_t)(nowMs - lastHistoryMs) >= 1000) {
      lastHistoryMs = nowMs;
      history[historyHead] = med;
      historyHead = (historyHead + 1) % HISTORY;
      if (historyCount < HISTORY) historyCount++;
    }
    const float fiveSecondsAgo = historyCount >= HISTORY ? history[historyHead] : med;

    const bool wasCharging = charging;
    if (usb) {
      charging = true;
      usbCharging = true;
    } else {
      if (usbCharging) { charging = false; usbCharging = false; }   // the PC cable was pulled
      if (!charging && started && med - fiveSecondsAgo >= CHARGER_STEP) charging = true;   // a plain charger
      if (charging && wasCharging && smooth < chargePeak - UNPLUG_DROP) charging = false;
    }

    if (charging && !wasCharging) {
      chargeStartMs = nowMs;
      chargePeak = smooth;
      // The voltage just before the cable went in; unknown when the wristband started on it
      if (started) {
        beforeCharge = historyCount >= HISTORY ? fiveSecondsAgo : beforeSmooth;
        riseDue = true;
      } else {
        riseDue = false;
        riseMeasured = false;
        rise = DEFAULT_CHARGE_RISE;
      }
    }
    if (charging) {
      chargedOnce = true;
      lastChargeMs = nowMs;
      if (smooth > chargePeak) chargePeak = smooth;
      if (riseDue && (uint32_t)(nowMs - chargeStartMs) >= RISE_MEASURE_MS) {
        riseDue = false;
        float r = med - beforeCharge;
        if (r < MIN_CHARGE_RISE || r > MAX_CHARGE_RISE) r = DEFAULT_CHARGE_RISE;   // not a clean step
        rise = r;
        riseMeasured = true;
      }
    } else {
      beforeSmooth = smooth;
    }

    const int target = batteryPercentFromVoltage(restVoltage());
    started = true;
    if (count < WINDOW) {   // the first 9 s after start: the level follows the readings
      shown = (saved >= 0 && saved < target) ? saved : target;   // never above the kept level
      lastStepMs = nowMs;
      return;
    }
    // Above the level shown by 5 % for 5 minutes without charging, 30 minutes after any
    // charging: charged on a charger that was not noticed, the battery swapped, or the
    // level held back by the charging limit. The level then jumps to the voltage's.
    const bool settled = !chargedOnce || (uint32_t)(nowMs - lastChargeMs) >= SETTLE_MS;
    if (!charging && settled && target - shown >= RESYNC_PCT) {
      if (!farPending) { farPending = true; farSinceMs = nowMs; }
      if ((uint32_t)(nowMs - farSinceMs) >= RESYNC_MS) { shown = target; lastStepMs = nowMs; farPending = false; return; }
    } else {
      farPending = false;
    }
    step(target, nowMs);
  }

  int percent() const { return shown; }
  bool isCharging() const { return charging; }
  float voltage() const { return smooth; }                 // smoothed battery voltage
  float chargeRise() const { return rise; }                // V taken off while charging
  bool chargeRiseMeasured() const { return riseMeasured; }
  // The voltage without the charger's rise: what the battery would show without the cable
  float restVoltage() const {
    if (!charging) return smooth;
    // The rise fades over the last 0.05 V to full: the charger's current tapers off there
    float fade = (FULL_V - smooth) / 0.05f;
    if (fade > 1.0f) fade = 1.0f;
    if (fade < 0.3f) fade = 0.3f;
    return smooth - rise * fade;
  }
  int targetPercent() const { return batteryPercentFromVoltage(restVoltage()); }

 private:
  static const int WINDOW = 9;
  static const int HISTORY = 5;

  float median() const {
    float s[WINDOW];
    for (int i = 0; i < count; i++) s[i] = raw[i];
    for (int i = 1; i < count; i++) {   // insertion sort, at most 9 values
      const float v = s[i];
      int j = i - 1;
      while (j >= 0 && s[j] > v) { s[j + 1] = s[j]; j--; }
      s[j + 1] = v;
    }
    return count % 2 ? s[count / 2] : 0.5f * (s[count / 2 - 1] + s[count / 2]);
  }

  // KEY LOGIC: the level shown moves only one way (up while charging, down while not),
  // up at most 1 % per 2.5 minutes, down at most 1 % a minute, and a 1 % difference must
  // last 2 minutes.
  void step(int target, uint32_t nowMs) {
    const int diff = target - shown;
    const bool wanted = charging ? diff > 0 : diff < 0;
    if (!wanted) { smallPending = false; return; }
    const int size = diff > 0 ? diff : -diff;
    if (size == 1) {
      if (!smallPending) { smallPending = true; smallSinceMs = nowMs; }
      if ((uint32_t)(nowMs - smallSinceMs) < SMALL_HOLD_MS) return;
    }
    const uint32_t every = charging ? CHARGE_STEP_MS : (shown <= LOW_PCT ? LOW_STEP_MS : STEP_MS);
    if ((uint32_t)(nowMs - lastStepMs) < every) return;
    shown += diff > 0 ? 1 : -1;
    lastStepMs = nowMs;
    smallPending = false;
  }

  float raw[WINDOW];
  int count, head;
  bool started;
  float smooth;
  bool charging, usbCharging;
  float rise;
  bool riseMeasured, riseDue;
  float beforeCharge, beforeSmooth;
  uint32_t chargeStartMs;
  float chargePeak;
  int shown;
  uint32_t lastStepMs, smallSinceMs;
  bool smallPending;
  bool farPending;
  uint32_t farSinceMs;
  bool chargedOnce;
  uint32_t lastChargeMs;
  int saved;   // the level kept from before a restart, -1: none
  float history[HISTORY];
  int historyHead, historyCount;
  uint32_t lastHistoryMs;
};

#endif  // SHIRO_BATTERY_GAUGE_H
