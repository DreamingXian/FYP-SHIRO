/*
 * =========================================================================================
 *   SHIRO Wristband - Motion state from the acceleration (V5.4, final fixes B4 / F-3)
 *
 *   Plain C++ with no Arduino dependency (also compiled by firmware/tests).
 *
 *   Why it changed: up to V5.3 the state came from the last 10 samples (0.2 s at 50 Hz)
 *   and "walking" needed three swings inside them. Walking moves the wrist about once
 *   or twice a second, so walking was almost always shown as hand movement (F-3).
 *
 *   KEY LOGIC: walking is a RHYTHM. Every half second the last 2.5 s of total
 *   acceleration (50 per second) are checked:
 *     - how much it varies (standard deviation, g)
 *     - how well it repeats itself: the autocorrelation peak at a lag of 0.36 to 1.2 s
 *       (steps at about 0.8 to 2.8 per second, or the arm's swing)
 *   STATIONARY     the last 1 s varies less than stillSd
 *   WALKING        varies at least walkSd AND repeats: the autocorrelation first dips, then
 *                  rises to a peak of at least walkRhythm (and walkProminence above the
 *                  dip), and that FIRST repeat is in the step range. A fast movement
 *                  (typing, tremor at 5 per second) repeats first at under 0.36 s, so its
 *                  later repeats in the step range do not count.
 *   HAND_MOVEMENT  anything else that moves (gestures, eating, turning in bed)
 *   A new state counts only after two checks in a row (1 s), so one odd window does not
 *   flicker the state; leaving "walking" needs three (1.5 s), as a pause between steps
 *   is not stopping.
 * =========================================================================================
 */
#ifndef SHIRO_MOTION_CLASSIFIER_H
#define SHIRO_MOTION_CLASSIFIER_H

#include <math.h>
#include <stdint.h>

enum MotionState : uint8_t {
  MOTION_STATE_STATIONARY = 0,
  MOTION_STATE_HAND_MOVEMENT = 1,
  MOTION_STATE_WALKING = 2
};

struct MotionConfig {
  float stillSd;       // g: below this the wrist is still
  float walkSd;        // g: walking moves at least this much
  float walkRhythm;    // autocorrelation peak (0..1) that counts as a rhythm
  float walkProminence; // the peak must rise this much above the dip before it
  int stillWindow;     // samples: stillness is judged on the last 1 s
  int minLag;          // samples (50 Hz): 0.36 s
  int maxLag;          // samples: 1.2 s
  int enterChecks;     // checks in a row before a new state counts
  int leaveWalkChecks; // checks in a row before walking ends
};

inline MotionConfig defaultMotionConfig() {
  MotionConfig c;
  c.stillSd = 0.03f;
  c.walkSd = 0.06f;
  c.walkRhythm = 0.40f;
  c.walkProminence = 0.30f;
  c.stillWindow = 50;
  c.minLag = 18;
  c.maxLag = 60;
  c.enterChecks = 2;
  c.leaveWalkChecks = 3;
  return c;
}

class MotionClassifier {
 public:
  static const int WINDOW = 125;      // 2.5 s at 50 Hz
  static const int CHECK_EVERY = 25;  // every 0.5 s

  explicit MotionClassifier(const MotionConfig& config = defaultMotionConfig()) : cfg(config) { reset(); }

  void reset() {
    count = 0; head = 0; sinceCheck = 0;
    shown = MOTION_STATE_STATIONARY; candidate = MOTION_STATE_STATIONARY; candidateChecks = 0;
    lastSd = 0.0f; lastRhythm = 0.0f; lastLag = 0;
  }

  /** One total-acceleration sample (g), 50 per second. Returns the state shown now. */
  MotionState update(float g) {
    if (!(g >= 0.0f)) return shown;   // NaN or negative: ignored
    buf[head] = g;
    head = (head + 1) % WINDOW;
    if (count < WINDOW) count++;
    if (++sinceCheck >= CHECK_EVERY && count >= WINDOW / 2) {
      sinceCheck = 0;
      decide(classifyWindow());
    }
    return shown;
  }

  MotionState state() const { return shown; }
  float sd() const { return lastSd; }            // g, of the last check
  float rhythm() const { return lastRhythm; }    // autocorrelation peak of the last check
  float periodS() const { return lastLag / 50.0f; }

 private:
  MotionConfig cfg;
  float buf[WINDOW];
  int count, head, sinceCheck;
  MotionState shown, candidate;
  int candidateChecks;
  float lastSd, lastRhythm;
  int lastLag;

  float at(int i) const {   // i = 0 oldest .. count-1 newest
    int start = (head - count + WINDOW) % WINDOW;
    return buf[(start + i) % WINDOW];
  }

  MotionState classifyWindow() {
    double mean = 0.0;
    for (int i = 0; i < count; i++) mean += at(i);
    mean /= count;
    double var = 0.0;
    for (int i = 0; i < count; i++) { double d = at(i) - mean; var += d * d; }
    var /= count;
    lastSd = (float)sqrt(var);
    lastRhythm = 0.0f;
    lastLag = 0;

    // Stillness on the last second only, so stopping shows soon
    const int recent = count < cfg.stillWindow ? count : cfg.stillWindow;
    double rMean = 0.0, rVar = 0.0;
    for (int i = count - recent; i < count; i++) rMean += at(i);
    rMean /= recent;
    for (int i = count - recent; i < count; i++) { double d = at(i) - rMean; rVar += d * d; }
    if (sqrt(rVar / recent) < cfg.stillSd) return MOTION_STATE_STATIONARY;
    if (var <= 0.0) return MOTION_STATE_HAND_MOVEMENT;

    // Normalised autocorrelation from lag 1: the first dip, then the first peak after it
    double dip = 1.0, peak = -1.0;
    int peakLag = 0;
    bool dipped = false;
    double prev2 = 1.0, prev1 = 1.0;
    for (int lag = 1; lag <= cfg.maxLag + 1 && lag < count - 10; lag++) {
      double s = 0.0;
      for (int i = 0; i + lag < count; i++) s += (at(i) - mean) * (at(i + lag) - mean);
      double r = s / ((count - lag) * var);
      if (r < dip) dip = r;
      if (!dipped && lag >= 2 && prev1 < prev2 && prev1 <= r) dipped = true;          // a local minimum
      else if (dipped && lag >= 2 && prev1 > prev2 && prev1 >= r) { peak = prev1; peakLag = lag - 1; break; }  // the first peak after it
      prev2 = prev1;
      prev1 = r;
    }
    lastRhythm = peak > 0.0 ? (float)peak : 0.0f;
    lastLag = peakLag;
    const bool inStepRange = peakLag >= cfg.minLag && peakLag <= cfg.maxLag;
    if (lastSd >= cfg.walkSd && inStepRange && peak >= cfg.walkRhythm && peak - dip >= cfg.walkProminence)
      return MOTION_STATE_WALKING;
    return MOTION_STATE_HAND_MOVEMENT;
  }

  void decide(MotionState now) {
    if (now == shown) { candidateChecks = 0; return; }
    if (now != candidate) { candidate = now; candidateChecks = 0; }
    candidateChecks++;
    const int needed = shown == MOTION_STATE_WALKING ? cfg.leaveWalkChecks : cfg.enterChecks;
    if (candidateChecks >= needed) { shown = candidate; candidateChecks = 0; }
  }
};

#endif  // SHIRO_MOTION_CLASSIFIER_H
