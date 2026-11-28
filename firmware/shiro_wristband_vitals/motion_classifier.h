/*
 * =========================================================================================
 *   SHIRO Wristband - Motion state from the acceleration (V5.4, V5.5; final fixes B4 / F-3)
 *
 *   Plain C++ with no Arduino dependency (also compiled by firmware/tests).
 *
 *   Why it changed: up to V5.3 the state came from the last 10 samples (0.2 s at 50 Hz)
 *   and "walking" needed three swings inside them. Walking moves the wrist about once
 *   or twice a second, so walking was almost always shown as hand movement (F-3).
 *
 *   KEY LOGIC: walking is a RHYTHM with the arm HANGING. Every half second the last
 *   2.5 s (50 samples a second) are checked:
 *     - how much the total acceleration varies (standard deviation, g)
 *     - how well it repeats itself: the strongest autocorrelation peak at a lag of
 *       0.36 to 1.3 s (steps at about 0.8 to 2.8 per second, or the arm's swing)
 *     - where the forearm points: gravity along the sensor's x axis (which runs along the
 *       forearm) averaged over the window; walking with the arm at the side gives 0.9 g
 *   STATIONARY     the last 1 s varies less than stillSd
 *   WALKING        varies at least walkSd, the rhythm peak is at least walkRhythm (and
 *                  walkProminence above the lowest point before it), and the forearm hangs
 *                  (at least hangMin of 1 g along it)
 *   HAND_MOVEMENT  anything else that moves (gestures, eating, typing, turning in bed)
 *   A new state counts only after two checks in a row (1 s), so one odd window does not
 *   flicker the state; leaving "walking" needs three (1.5 s), as a pause between steps
 *   is not stopping.
 *
 *   V5.5, from the bench recording of 28 Nov 2026 (firmware/tests/data/
 *   motion_bench_2026-11-28.csv): V5.4 took the FIRST repeat after a dip, and the small
 *   jolts of each heel strike (0.16-0.2 s apart) were found first, so normal walking showed
 *   as walking 30 % of the time; eating (hand to mouth about once a second) repeats like
 *   steps. With the strongest repeat and the forearm hanging: normal walk 100 %, slow walk
 *   90 %, walk holding a bottle 100 %, seated gestures, eating and typing 0 %.
 *   Known limit: walking while carrying something in front (forearm level) shows as hand
 *   movement.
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
  float stillSd;        // g: below this the wrist is still
  float walkSd;         // g: walking moves at least this much
  float walkRhythm;     // autocorrelation peak (0..1) that counts as a rhythm
  float walkProminence; // the peak must rise this much above the lowest point before it
  float hangMin;        // g of gravity along the forearm (of 1 g): the arm hangs
  int stillWindow;      // samples: stillness is judged on the last 1 s
  int minLag;           // samples (50 Hz): 0.36 s
  int maxLag;           // samples: 1.3 s
  int enterChecks;      // checks in a row before a new state counts
  int leaveWalkChecks;  // checks in a row before walking ends
};

inline MotionConfig defaultMotionConfig() {
  MotionConfig c;
  c.stillSd = 0.03f;
  c.walkSd = 0.05f;
  c.walkRhythm = 0.25f;
  c.walkProminence = 0.20f;
  c.hangMin = 0.75f;
  c.stillWindow = 50;
  c.minLag = 18;
  c.maxLag = 65;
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
    lastSd = 0.0f; lastRhythm = 0.0f; lastLag = 0; lastForearm = -1.0f;
  }

  /**
   * One sample, 50 per second: the total acceleration (g) and the acceleration along the
   * forearm (the sensor's x axis, g). Without the axis (NaN) the forearm is not checked.
   * Returns the state shown now.
   */
  MotionState update(float g, float forearmAxis = NAN) {
    if (!(g >= 0.0f)) return shown;   // NaN or negative: ignored
    buf[head] = g;
    axis[head] = forearmAxis;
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
  float forearm() const { return lastForearm; }  // g along the forearm (-1: not known)

 private:
  MotionConfig cfg;
  float buf[WINDOW];
  float axis[WINDOW];
  int count, head, sinceCheck;
  MotionState shown, candidate;
  int candidateChecks;
  float lastSd, lastRhythm, lastForearm;
  int lastLag;

  int index(int i) const {   // i = 0 oldest .. count-1 newest
    int start = (head - count + WINDOW) % WINDOW;
    return (start + i) % WINDOW;
  }
  float at(int i) const { return buf[index(i)]; }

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

    // Where the forearm points: mean of the axis over the window (all samples must have it)
    double axisSum = 0.0;
    bool axisKnown = true;
    for (int i = 0; i < count; i++) {
      const float a = axis[index(i)];
      if (!(a == a)) { axisKnown = false; break; }
      axisSum += a;
    }
    lastForearm = axisKnown && mean > 0.5 ? (float)(fabs(axisSum / count) / mean) : -1.0f;

    // Stillness on the last second only, so stopping shows soon
    const int recent = count < cfg.stillWindow ? count : cfg.stillWindow;
    double rMean = 0.0, rVar = 0.0;
    for (int i = count - recent; i < count; i++) rMean += at(i);
    rMean /= recent;
    for (int i = count - recent; i < count; i++) { double d = at(i) - rMean; rVar += d * d; }
    if (sqrt(rVar / recent) < cfg.stillSd) return MOTION_STATE_STATIONARY;
    if (var <= 0.0) return MOTION_STATE_HAND_MOVEMENT;

    // Normalised autocorrelation up to maxLag + 1; the strongest local peak in the step range
    double r[96];
    const int top = cfg.maxLag + 1 < 95 ? cfg.maxLag + 1 : 95;
    int last = 0;
    r[0] = 1.0;
    for (int lag = 1; lag <= top && lag < count - 10; lag++) {
      double s = 0.0;
      for (int i = 0; i + lag < count; i++) s += (at(i) - mean) * (at(i + lag) - mean);
      r[lag] = s / ((count - lag) * var);
      last = lag;
    }
    double peak = -1.0;
    int peakLag = 0;
    for (int lag = cfg.minLag; lag + 1 <= last && lag <= cfg.maxLag; lag++) {
      if (r[lag] > r[lag - 1] && r[lag] >= r[lag + 1] && r[lag] > peak) { peak = r[lag]; peakLag = lag; }
    }
    double dip = 1.0;
    for (int lag = 1; lag <= peakLag; lag++) if (r[lag] < dip) dip = r[lag];
    lastRhythm = peak > 0.0 ? (float)peak : 0.0f;
    lastLag = peakLag;
    const bool hanging = lastForearm < 0.0f || lastForearm >= cfg.hangMin;   // unknown: not checked
    if (peakLag > 0 && lastSd >= cfg.walkSd && peak >= cfg.walkRhythm && peak - dip >= cfg.walkProminence && hanging)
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
