/*
 * =========================================================================================
 *   SHIRO firmware logic tests - runs on a PC, no board needed.
 *
 *   Compiles the same fall_detector.h, shiro_packet.h and pulse_estimator.h that go
 *   into the firmware and checks them against synthetic traces and against the
 *   pulse recordings of the bench measurements (tests/data). Also checks the LiDAR
 *   node's RPLIDAR decoding and scan message (rplidar_protocol.h, scan_frame.h).
 *
 *   Windows (Visual Studio C++ tools):   run_host_tests.bat
 *   Any system with g++ or clang++:      g++ -std=c++17 -Wall -Wextra host_tests.cpp -o host_tests && ./host_tests
 *   Run from the firmware/tests folder.
 * =========================================================================================
 */
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../shiro_wristband_vitals/fall_detector.h"
#include "../shiro_wristband_vitals/pulse_estimator.h"
#include "../shiro_wristband_vitals/shiro_packet.h"
#include "../shiro_wristband_vitals/vitals_filter.h"
#include "../shiro_wristband_vitals/motion_classifier.h"
#include "../shiro_wristband_vitals/battery_gauge.h"
#include "../shiro_lidar_node/rplidar_protocol.h"
#include "../shiro_lidar_node/scan_frame.h"

static int g_checks = 0;
static int g_failures = 0;
static const char* g_section = "";

#define CHECK(cond)                                                                      \
  do {                                                                                   \
    g_checks++;                                                                          \
    if (!(cond)) {                                                                       \
      g_failures++;                                                                      \
      std::printf("  FAIL [%s] line %d: %s\n", g_section, __LINE__, #cond);              \
    }                                                                                    \
  } while (0)

static void section(const char* name) {
  g_section = name;
  std::printf("- %s\n", name);
}

static bool nearly(float a, float b, float tolerance = 0.011f) { return std::fabs(a - b) <= tolerance; }

// ---------------------------------------------------------------------------
// Trace helpers: 50 Hz samples, 20 ms apart, exactly like the firmware loop
// ---------------------------------------------------------------------------
struct Trace {
  FallDetector detector;
  uint32_t t;
  int confirmations;

  // Algorithm 3 as written in Chapter 4: these traces test the state machine itself.
  // The wristband's V5.5 rules (short free-fall, forearm) are tested further down.
  explicit Trace(uint32_t start = 1000, const FallConfig& cfg = thesisFallConfig())
      : detector(cfg), t(start), confirmations(0) {}

  Trace& hold(float g, uint32_t durationMs) {
    for (uint32_t elapsed = 0; elapsed < durationMs; elapsed += 20) sample(g);
    return *this;
  }
  Trace& sample(float g) {
    if (detector.update(g, t)) confirmations++;
    t += 20;
    return *this;
  }
  // Sinusoid around 1 g: amplitude in g, period in ms
  Trace& swing(float amplitude, uint32_t periodMs, uint32_t durationMs) {
    for (uint32_t elapsed = 0; elapsed < durationMs; elapsed += 20) {
      const float phase = 6.2831853f * (float)(elapsed % periodMs) / (float)periodMs;
      sample(1.0f + amplitude * std::sin(phase));
    }
    return *this;
  }
  // Canonical fall: rest, free-fall, impact, stillness
  Trace& fall(uint32_t freefallMs = 300, float freefallG = 0.15f, float impactG = 4.0f, float restG = 1.02f) {
    return hold(1.0f, 1000).hold(freefallG, freefallMs).hold(impactG, 40).hold(restG, 3000);
  }
};

// ---------------------------------------------------------------------------
static void testSelfTest() {
  section("built-in self-test");
  const FallSelfTestResult r = runFallSelfTest();
  CHECK(r.fallDetected);
  CHECK(r.softFallDetected);
  CHECK(r.shortDipIgnored);
  CHECK(r.movementIgnored);
  CHECK(r.armDropIgnored);
  CHECK(r.passed());
}

static void testCanonicalFall() {
  section("a fall is confirmed once, with its measurements");
  Trace tr;
  tr.fall();
  CHECK(tr.confirmations == 1);
  CHECK(tr.detector.emergency());
  CHECK(tr.detector.eventCounter() == 1);
  CHECK(nearly(tr.detector.peakImpactG(), 4.0f));
  CHECK(nearly(tr.detector.minFreefallG(), 0.15f));
  CHECK(tr.detector.stillnessG() < 0.20f);
  CHECK(tr.detector.stillnessG() > 0.0f);
}

static void testFreefallDuration() {
  section("free-fall must last at least 150 ms");
  {
    Trace tr;  // 140 ms: 7 samples
    tr.fall(140);
    CHECK(tr.confirmations == 0);
    CHECK(!tr.detector.emergency());
  }
  {
    Trace tr;  // 160 ms: 8 samples
    tr.fall(160);
    CHECK(tr.confirmations == 1);
  }
  {
    Trace tr;  // one single low sample, as the old firmware accepted
    tr.hold(1.0f, 1000).sample(0.3f).hold(4.0f, 40).hold(1.0f, 3000);
    CHECK(tr.confirmations == 0);
  }
}

static void testFreefallThreshold() {
  section("free-fall threshold is 0.50 g, exclusive");
  {
    Trace tr;
    tr.fall(300, 0.50f);  // exactly at the threshold is not free-fall
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;
    tr.fall(300, 0.49f);
    CHECK(tr.confirmations == 1);
  }
}

static void testImpactThreshold() {
  section("impact threshold is 2.50 g, exclusive");
  {
    Trace tr;
    tr.fall(300, 0.15f, 2.50f);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;
    tr.fall(300, 0.15f, 2.51f);
    CHECK(tr.confirmations == 1);
    CHECK(nearly(tr.detector.peakImpactG(), 2.51f));
  }
}

static void testImpactWindow() {
  section("impact must follow the free-fall within 500 ms");
  {
    Trace tr;  // 480 ms of normal gravity between free-fall and impact
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(1.0f, 480).hold(4.0f, 40).hold(1.0f, 3000);
    CHECK(tr.confirmations == 1);
  }
  {
    Trace tr;  // 600 ms: too late, unrelated knock
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(1.0f, 600).hold(4.0f, 40).hold(1.0f, 3000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // free-fall with no impact at all (wristband lowered gently)
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(1.0f, 5000);
    CHECK(tr.confirmations == 0);
    CHECK(tr.detector.currentPhase() == FALL_PHASE_MONITORING);
  }
}

static void testStillness() {
  section("post-impact stillness after a hard impact: mean motion below 0.20 g for 2 s, after 0.5 s settling");
  {
    Trace tr;  // lying still but breathing/trembling slightly
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(4.0f, 40).swing(0.10f, 400, 3000);
    CHECK(tr.confirmations == 1);
  }
  {
    Trace tr;  // gets up and walks away: clear movement
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(4.0f, 40).swing(0.60f, 400, 3000);
    CHECK(tr.confirmations == 0);
    CHECK(!tr.detector.emergency());
  }
  {
    Trace tr;  // not confirmed before settling plus the full 2 s have been observed
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(4.0f, 40).hold(1.0f, 2300);
    CHECK(tr.confirmations == 0);
    tr.hold(1.0f, 400);
    CHECK(tr.confirmations == 1);
  }
}

static void testImpactSettling() {
  section("the impact shock is not counted as post-impact movement");
  {
    // Bench finding of 14 Nov 2026: a hard landing lasts several samples and rings.
    // Averaged into the stillness window this alone gave 0.36 g and hid the fall.
    Trace tr;
    tr.hold(1.0f, 1000).hold(0.08f, 300).hold(13.0f, 80);
    for (int i = 0; i < 8; i++) tr.sample(i % 2 == 0 ? 2.2f : 0.3f);  // 160 ms of ringing
    tr.hold(1.02f, 3000);
    CHECK(tr.confirmations == 1);
    CHECK(nearly(tr.detector.peakImpactG(), 13.0f));
    CHECK(tr.detector.stillnessG() < 0.05f);  // reports the lying still, not the landing
  }
  {
    Trace tr;  // the highest value of the impact is kept even when it is not the first sample
    tr.hold(1.0f, 1000).hold(0.15f, 300).sample(3.0f).sample(9.0f).sample(5.0f).hold(1.0f, 3000);
    CHECK(tr.confirmations == 1);
    CHECK(nearly(tr.detector.peakImpactG(), 9.0f));
  }
  {
    Trace tr;  // still for the settling time only, then gets up: not a fall alarm
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(4.0f, 40).hold(1.0f, 500).swing(0.60f, 400, 3000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // an object that keeps bouncing or rolling after landing is still rejected
    tr.hold(1.0f, 1000).hold(0.10f, 300).hold(6.0f, 40);
    for (int i = 0; i < 5; i++) tr.hold(0.3f, 200).hold(3.5f, 40).hold(1.0f, 300);
    tr.swing(0.40f, 300, 2000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // the alarm is raised 2.5 s after the impact, not earlier and not later
    tr.hold(1.0f, 1000).hold(0.15f, 300);
    const uint32_t impactAt = tr.t;
    tr.hold(4.0f, 40);
    while (tr.confirmations == 0 && tr.t < impactAt + 10000) tr.sample(1.0f);
    CHECK(tr.confirmations == 1);
    CHECK(tr.t - 20 - impactAt == 2500);
  }
}

static void testHoldAndCounter() {
  section("alert hold, fall counter and repeated falls");
  Trace tr;
  tr.detector.seedCounter(254);
  tr.fall();
  CHECK(tr.detector.eventCounter() == 255);

  // During the 45 s hold nothing new is confirmed, even if the pattern repeats
  tr.fall();
  CHECK(tr.confirmations == 1);
  CHECK(tr.detector.emergency());

  tr.hold(1.0f, 45000);
  CHECK(!tr.detector.emergency());
  CHECK(tr.detector.eventCounter() == 255);          // the counter keeps its value after the hold
  CHECK(nearly(tr.detector.peakImpactG(), 4.0f));    // and so do the measurements

  tr.fall(300, 0.10f, 5.5f);
  CHECK(tr.confirmations == 2);
  CHECK(tr.detector.eventCounter() == 0);            // wraps from 255 to 0
  CHECK(nearly(tr.detector.peakImpactG(), 5.5f));
  CHECK(nearly(tr.detector.minFreefallG(), 0.10f));
}

static void testHoldEndsWithoutSamples() {
  section("the hold also ends while the sensor delivers nothing");
  Trace tr;
  tr.fall();
  CHECK(tr.detector.emergency());
  tr.detector.service(tr.t + 44000);
  CHECK(tr.detector.emergency());
  tr.detector.service(tr.t + 46000);
  CHECK(!tr.detector.emergency());
}

static void testClockWrap() {
  section("millis() wrapping around during a fall");
  Trace tr(0xFFFFFFFFu - 1500u);  // the 32-bit clock overflows in the middle of the trace
  tr.fall();
  CHECK(tr.confirmations == 1);
  CHECK(tr.t < 0x10000u);         // proves the clock really wrapped
}

static void testBadSamples() {
  section("invalid samples and sensor loss");
  {
    Trace tr;
    tr.hold(1.0f, 1000);
    tr.sample(std::nanf("")).sample(-1.0f);
    CHECK(tr.detector.currentPhase() == FALL_PHASE_MONITORING);
    tr.fall();
    CHECK(tr.confirmations == 1);
  }
  {
    Trace tr;  // sensor lost in the middle of an evaluation
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(4.0f, 40);
    CHECK(tr.detector.currentPhase() == FALL_PHASE_POST_IMPACT);
    tr.detector.cancelPending();
    CHECK(tr.detector.currentPhase() == FALL_PHASE_MONITORING);
    tr.hold(1.0f, 3000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // cancelPending must not clear a confirmed fall
    tr.fall();
    tr.detector.cancelPending();
    CHECK(tr.detector.emergency());
  }
}

static void testEverydayActivities() {
  section("everyday activities do not raise a fall");
  {
    Trace tr;  // vigorous arm swinging for one minute
    tr.swing(0.45f, 600, 60000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // hand clap: sharp impact, no free-fall before it
    for (int i = 0; i < 10; i++) tr.hold(1.0f, 800).hold(6.0f, 20).hold(1.0f, 400);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // sitting down hard: short dip, moderate bump
    for (int i = 0; i < 10; i++) tr.hold(1.0f, 1500).hold(0.40f, 80).hold(2.9f, 40).hold(1.0f, 3000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // jump and keep walking: free-fall and impact, but no stillness
    tr.hold(1.0f, 1000).hold(0.20f, 260).hold(3.6f, 40).swing(0.50f, 500, 4000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // wristband put down on a table: tiny knock at rest
    tr.hold(1.0f, 1000).hold(1.8f, 20).hold(1.0f, 5000);
    CHECK(tr.confirmations == 0);
  }
}

static void testSoftImpact() {
  section("after an impact below 4 g the wrist must be clearly still (below 0.08 g)");
  {
    // 21 Nov 2026, standing: the arm is lowered quickly, stops against the leg,
    // then small hand movements (stored: free-fall 0.25 g, impact 2.67 g, motion 0.10 g)
    Trace tr;
    tr.hold(1.0f, 1000).hold(0.25f, 200).hold(2.67f, 40).swing(0.16f, 400, 3000);
    CHECK(tr.confirmations == 0);
    CHECK(!tr.detector.emergency());
  }
  {
    Trace tr;  // 21 Nov 2026: 2.87 g, then 0.16 g
    tr.hold(1.0f, 1000).hold(0.28f, 200).hold(2.87f, 40).swing(0.25f, 400, 3000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // 16 Nov 2026: 3.47 g, then 0.13 g
    tr.hold(1.0f, 1000).hold(0.26f, 200).hold(3.47f, 40).swing(0.21f, 400, 3000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // a soft impact followed by lying still is still a fall (the 2.88 g arm drop of 14 Nov)
    tr.fall(300, 0.33f, 2.88f, 1.03f);
    CHECK(tr.confirmations == 1);
    CHECK(nearly(tr.detector.peakImpactG(), 2.88f));
  }
  {
    Trace tr;  // at the limit: 0.07 g of motion counts as still
    tr.fall(300, 0.15f, 3.0f, 1.07f);
    CHECK(tr.confirmations == 1);
  }
  {
    Trace tr;  // 0.09 g does not
    tr.fall(300, 0.15f, 3.0f, 1.09f);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // a hard impact keeps the 0.20 g limit: a patient who falls hard and moves a little
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(4.0f, 40).swing(0.21f, 400, 3000);
    CHECK(tr.confirmations == 1);
    CHECK(tr.detector.stillnessG() > 0.08f);
  }
  {
    Trace tr;  // the same movement after 3.99 g: a soft impact
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(3.99f, 40).swing(0.21f, 400, 3000);
    CHECK(tr.confirmations == 0);
  }
  {
    Trace tr;  // the peak of the whole impact decides, not its first sample
    tr.hold(1.0f, 1000).hold(0.15f, 300).sample(3.0f).sample(9.0f).sample(5.0f).swing(0.21f, 400, 3000);
    CHECK(tr.confirmations == 1);
  }
  {
    FallDetector d;
    CHECK(nearly(d.stillnessLimit(2.6f), 0.08f));
    CHECK(nearly(d.stillnessLimit(3.99f), 0.08f));
    CHECK(nearly(d.stillnessLimit(4.0f), 0.20f));
    CHECK(nearly(d.stillnessLimit(24.0f), 0.20f));
  }
}

// Values the edge server stored for real confirmed falls (tests/data/fall_values.csv)
struct RecordedFall {
  std::string kind;  // DROP or FALSE_ALARM
  float freefallG;
  float impactG;
  float stillnessG;
};

static std::vector<RecordedFall> loadRecordedFalls() {
  std::vector<RecordedFall> out;
  std::ifstream in("data/fall_values.csv");
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#' || line.compare(0, 5, "time,") == 0) continue;
    std::vector<std::string> fields;
    size_t start = 0;
    while (true) {
      const size_t comma = line.find(',', start);
      fields.push_back(line.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
      if (comma == std::string::npos) break;
      start = comma + 1;
    }
    if (fields.size() < 5) continue;
    RecordedFall r;
    r.kind = fields[1];
    r.freefallG = std::stof(fields[2]);
    r.impactG = std::stof(fields[3]);
    r.stillnessG = std::stof(fields[4]);
    out.push_back(r);
  }
  return out;
}

// Would a detector with this configuration confirm a fall with these measured values?
static bool confirms(const FallDetector& d, const RecordedFall& r) {
  const FallConfig& c = d.config();
  return r.freefallG < c.freefallG && r.impactG > c.impactG && r.stillnessG < d.stillnessLimit(r.impactG);
}

static void testRecordedFallValues() {
  section("stored values: every deliberate arm drop still confirmed, the three false alarms not");
  const std::vector<RecordedFall> falls = loadRecordedFalls();
  const FallDetector now(thesisFallConfig());
  FallConfig beforeConfig = thesisFallConfig();
  beforeConfig.softImpactG = 0.0f;  // the rule until 21 Nov 2026: 0.20 g after every impact
  const FallDetector before(beforeConfig);
  int drops = 0, dropsKept = 0, falseAlarms = 0, falseRaised = 0, falseRaisedBefore = 0;
  for (const RecordedFall& r : falls) {
    if (r.kind == "DROP") {
      drops++;
      if (confirms(now, r)) dropsKept++;
    } else if (r.kind == "FALSE_ALARM") {
      falseAlarms++;
      if (confirms(now, r)) falseRaised++;
      if (confirms(before, r)) falseRaisedBefore++;
    }
  }
  std::printf("  %d arm drops: %d still confirmed. %d false alarms: %d still raised (before the change: %d)\n",
              drops, dropsKept, falseAlarms, falseRaised, falseRaisedBefore);
  CHECK(drops >= 50);
  CHECK(falseAlarms == 3);
  CHECK(dropsKept == drops);
  CHECK(falseRaised == 0);
  CHECK(falseRaisedBefore == falseAlarms);  // the stored values really exercise the change
}

// The fall-check report (V5.2): one record per drop-like event, with the reason
static void testFallCheckReport() {
  section("fall-check report: one record per drop-like event, saying how it ended");
  {  // A fall
    Trace tr;
    tr.fall();
    const FallCheck& c = tr.detector.lastCheck();
    CHECK(tr.detector.checkCount() == 1);
    CHECK(c.outcome == FALL_CHECK_CONFIRMED);
    CHECK(c.freefallMs == 300);
    CHECK(nearly(c.lowestG, 0.15f));
    CHECK(nearly(c.impactG, 4.0f));
    CHECK(nearly(c.motionG, 0.02f));
    CHECK(nearly(c.limitG, 0.20f));
    CHECK(c.largestGapMs == 20);
    // Nothing is checked during the 45 s hold
    tr.fall();
    CHECK(tr.detector.checkCount() == 1);
  }
  {  // Free-fall and impact, then moving
    Trace tr;
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(4.0f, 40);
    for (int i = 0; i < 150; i++) tr.sample(i % 2 == 0 ? 0.6f : 1.6f);
    tr.hold(1.0f, 1000);
    const FallCheck& c = tr.detector.lastCheck();
    CHECK(tr.confirmations == 0);
    CHECK(tr.detector.checkCount() == 1);
    CHECK(c.outcome == FALL_CHECK_MOVING);
    CHECK(nearly(c.motionG, 0.5f));
    CHECK(nearly(c.limitG, 0.20f));
  }
  {  // Arm dropped while standing: soft impact, then small hand movements
    Trace tr;
    tr.hold(1.0f, 1000).hold(0.25f, 250).hold(3.0f, 40);
    for (int i = 0; i < 150; i++) tr.sample(i % 2 == 0 ? 0.88f : 1.12f);
    const FallCheck& c = tr.detector.lastCheck();
    CHECK(tr.confirmations == 0);
    CHECK(c.outcome == FALL_CHECK_MOVING);
    CHECK(c.freefallMs == 260);
    CHECK(nearly(c.impactG, 3.0f));
    CHECK(nearly(c.motionG, 0.12f));
    CHECK(nearly(c.limitG, 0.08f));
  }
  {  // Free-fall long enough, no impact
    Trace tr;
    tr.hold(1.0f, 1000).hold(0.15f, 300).hold(1.0f, 1000);
    const FallCheck& c = tr.detector.lastCheck();
    CHECK(tr.detector.checkCount() == 1);
    CHECK(c.outcome == FALL_CHECK_NO_IMPACT);
    CHECK(c.freefallMs == 300);
    CHECK(nearly(c.impactG, 1.0f));
  }
  {  // Free-fall too short, then an impact
    Trace tr;
    tr.hold(1.0f, 1000).hold(0.2f, 100).hold(4.0f, 40).hold(1.0f, 1000);
    const FallCheck& c = tr.detector.lastCheck();
    CHECK(tr.confirmations == 0);
    CHECK(tr.detector.checkCount() == 1);
    CHECK(c.outcome == FALL_CHECK_FREEFALL_SHORT);
    CHECK(c.freefallMs == 100);
    CHECK(nearly(c.lowestG, 0.2f));
    CHECK(nearly(c.impactG, 4.0f));
  }
  {  // A dip that never goes below 0.50 g, then an impact
    Trace tr;
    tr.hold(1.0f, 1000).hold(0.6f, 200).hold(5.0f, 40).hold(1.0f, 1000);
    const FallCheck& c = tr.detector.lastCheck();
    CHECK(tr.detector.checkCount() == 1);
    CHECK(c.outcome == FALL_CHECK_FREEFALL_SHORT);
    CHECK(c.freefallMs == 0);
    CHECK(nearly(c.lowestG, 0.6f));
    CHECK(nearly(c.impactG, 5.0f));
  }
  {  // Not drop-like, not recorded: a knock without a dip, a 40 ms dip, an arm swing
    Trace knock;
    knock.hold(1.0f, 1000).hold(3.0f, 40).hold(1.0f, 1000);
    CHECK(knock.detector.checkCount() == 0);
    Trace dip;
    dip.hold(1.0f, 1000).hold(0.3f, 40).hold(1.0f, 1000);
    CHECK(dip.detector.checkCount() == 0);
    Trace swing;
    swing.hold(1.0f, 1000).swing(0.3f, 1000, 5000);
    CHECK(swing.detector.checkCount() == 0);
  }
  {  // The largest time between two samples (a busy loop)
    Trace tr;
    tr.hold(1.0f, 1000).hold(0.15f, 100);
    tr.t += 40;  // the next sample comes 60 ms after the previous one
    tr.hold(0.15f, 100).hold(4.0f, 40).hold(1.02f, 3000);
    const FallCheck& c = tr.detector.lastCheck();
    CHECK(tr.confirmations == 1);
    CHECK(c.outcome == FALL_CHECK_CONFIRMED);
    CHECK(c.largestGapMs == 60);
    CHECK(c.freefallMs == 240);
  }
}

// ---------------------------------------------------------------------------
static shiro::Telemetry sampleTelemetry() {
  shiro::Telemetry t;
  t.bpm = 72;
  t.spo2 = 98;
  t.motion = shiro::MOTION_WALKING;
  t.battery = 87;
  t.charging = false;
  t.contact = true;
  t.fall = false;
  t.active = true;
  t.imuFault = false;
  t.ppgFault = false;
  t.g = 1.23f;
  t.fallSeq = 200;
  t.impactG = 4.37f;
  t.freefallG = 0.12f;
  t.stillG = 0.06f;
  return t;
}

static void testPacketLayout() {
  section("packet v2: exact byte layout");
  uint8_t p[shiro::PACKET_V2_LENGTH];
  shiro::encodePacketV2(sampleTelemetry(), p);

  // The reference packet documented in docs/protocol.md
  const uint8_t expected[shiro::PACKET_V2_LENGTH] = {
      0x53, 0x48, 0x02, 72, 98, 2, 87, 0x0A, 0x00, 0x7B, 200, 0x01, 0xB5, 12, 6};
  CHECK(std::memcmp(p, expected, sizeof(expected)) == 0);
  CHECK(shiro::PACKET_V2_LENGTH == 15);
  // Flags (3 bytes) + manufacturer data header (2 bytes) + packet must fit a 31-byte advertisement
  CHECK(3 + 2 + shiro::PACKET_V2_LENGTH <= 31);
}

static void testPacketRoundTrip() {
  section("packet v2: encode then decode gives the same values");
  shiro::Telemetry in = sampleTelemetry();
  in.charging = true;
  in.imuFault = true;
  in.ppgFault = true;
  uint8_t p[shiro::PACKET_V2_LENGTH];
  shiro::encodePacketV2(in, p);

  shiro::Telemetry out;
  CHECK(shiro::decodePacket(p, sizeof(p), out) == shiro::DECODE_OK);
  CHECK(out.bpm == 72 && out.spo2 == 98 && out.battery == 87);
  CHECK(out.motion == shiro::MOTION_WALKING);
  CHECK(out.charging && out.contact && out.active && out.imuFault && out.ppgFault);
  CHECK(!out.fall);
  CHECK(nearly(out.g, 1.23f));
  CHECK(out.fallSeq == 200);
  CHECK(nearly(out.impactG, 4.37f));
  CHECK(nearly(out.freefallG, 0.12f));
  CHECK(nearly(out.stillG, 0.06f));
}

static void testPacketFallFlag() {
  section("packet v2: the fall flag always reports FALL_EMERGENCY");
  shiro::Telemetry in = sampleTelemetry();
  in.fall = true;
  in.motion = shiro::MOTION_STATIONARY;
  uint8_t p[shiro::PACKET_V2_LENGTH];
  shiro::encodePacketV2(in, p);
  CHECK(p[5] == shiro::MOTION_FALL_EMERGENCY);
  CHECK((p[7] & shiro::FLAG_FALL) != 0);

  shiro::Telemetry out;
  CHECK(shiro::decodePacket(p, sizeof(p), out) == shiro::DECODE_OK);
  CHECK(out.fall);
  CHECK(std::strcmp(shiro::motionName(out.motion), "FALL_EMERGENCY") == 0);
}

static void testPacketLimits() {
  section("packet v2: out-of-range values are limited, never wrapped");
  shiro::Telemetry in = sampleTelemetry();
  in.g = 27.71f;         // the largest value a +/-16 g sensor can report
  in.impactG = 1000.0f;  // absurd: must saturate
  in.freefallG = 9.0f;   // one byte: saturates at 2.55
  in.stillG = std::nanf("");
  uint8_t p[shiro::PACKET_V2_LENGTH];
  shiro::encodePacketV2(in, p);

  shiro::Telemetry out;
  CHECK(shiro::decodePacket(p, sizeof(p), out) == shiro::DECODE_OK);
  CHECK(nearly(out.g, 27.71f));
  CHECK(nearly(out.impactG, 655.35f));
  CHECK(nearly(out.freefallG, 2.55f));
  CHECK(out.stillG == 0.0f);

  in.g = -3.0f;
  shiro::encodePacketV2(in, p);
  CHECK(p[8] == 0 && p[9] == 0);

  CHECK(shiro::clampPercent(-5) == 0);
  CHECK(shiro::clampPercent(140) == 100);
  CHECK(shiro::clampPercent(63) == 63);
}

static void testPacketRejection() {
  section("packet: foreign, old and damaged packets are rejected");
  shiro::Telemetry out;
  uint8_t good[shiro::PACKET_V2_LENGTH];
  shiro::encodePacketV2(sampleTelemetry(), good);

  // Another manufacturer's data
  const uint8_t apple[] = {0x4C, 0x00, 0x02, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  CHECK(shiro::decodePacket(apple, sizeof(apple), out) == shiro::DECODE_NOT_SHIRO);
  CHECK(shiro::decodePacket(NULL, 15, out) == shiro::DECODE_NOT_SHIRO);
  CHECK(shiro::decodePacket(good, 1, out) == shiro::DECODE_NOT_SHIRO);

  // Protocol 1: 9 bytes, heart rate where the version byte now is
  const uint8_t v1[] = {0x53, 0x48, 72, 98, 0, 87, 0x02, 0x00, 0x64};
  CHECK(shiro::decodePacket(v1, sizeof(v1), out) == shiro::DECODE_BAD_VERSION);

  // A future version must not be half-understood
  uint8_t v3[shiro::PACKET_V2_LENGTH];
  std::memcpy(v3, good, sizeof(good));
  v3[2] = 3;
  CHECK(shiro::decodePacket(v3, sizeof(v3), out) == shiro::DECODE_BAD_VERSION);

  // Truncated protocol 2 packet
  CHECK(shiro::decodePacket(good, shiro::PACKET_V2_LENGTH - 1, out) == shiro::DECODE_TOO_SHORT);

  // An unknown motion code falls back to STATIONARY
  uint8_t odd[shiro::PACKET_V2_LENGTH];
  std::memcpy(odd, good, sizeof(good));
  odd[5] = 9;
  CHECK(shiro::decodePacket(odd, sizeof(odd), out) == shiro::DECODE_OK);
  CHECK(out.motion == shiro::MOTION_STATIONARY);
}

static void testVitalsFilter() {
  section("vitals: accepted range");
  CHECK(!isValidBpm(29.9f) && isValidBpm(30.0f) && isValidBpm(220.0f) && !isValidBpm(220.1f));
  CHECK(!isValidSpo2(69.9f) && isValidSpo2(70.0f) && isValidSpo2(100.0f) && !isValidSpo2(100.1f));
  CHECK(isValidBpm(35.0f));   // bradycardia must not be discarded
  CHECK(isValidSpo2(78.0f));  // nor desaturation
}

static std::string readFile(const char* path) {
  std::ifstream in(path, std::ios::binary);
  std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  // Line endings differ between checkouts and do not matter
  std::string normalised;
  for (char c : content) {
    if (c != '\r') normalised += c;
  }
  return normalised;
}

static void testPacketHeaderCopies() {
  section("both copies of shiro_packet.h are identical");
  const std::string wristband = readFile("../shiro_wristband_vitals/shiro_packet.h");
  const std::string anchor = readFile("../shiro_anchor_node/shiro_packet.h");
  CHECK(!wristband.empty());
  CHECK(!anchor.empty());
  CHECK(wristband == anchor);
}

// ---------------------------------------------------------------------------
// Pulse estimator (heart rate and SpO2 from the raw sensor signal)
// ---------------------------------------------------------------------------
struct PulseRun {
  std::vector<int> bpm;    // reported rate after every estimate (one per second), 0 = no reading
  std::vector<int> spo2;
  int firstShownSample = -1;
  int samples = 0;

  int shown() const {
    int n = 0;
    for (int v : bpm) n += (v != 0);
    return n;
  }
  int last() const { return bpm.empty() ? 0 : bpm.back(); }
  // every reported rate lies between lo and hi
  bool allWithin(int lo, int hi) const {
    for (int v : bpm) {
      if (v != 0 && (v < lo || v > hi)) return false;
    }
    return true;
  }
  bool spo2Within(int lo, int hi) const {
    for (int v : spo2) {
      if (v != 0 && (v < lo || v > hi)) return false;
    }
    return true;
  }
  int spo2Shown() const {
    int n = 0;
    for (int v : spo2) n += (v != 0);
    return n;
  }
};

static void feedPulse(PulseEstimator& p, uint32_t ir, uint32_t red, PulseRun& run) {
  run.samples++;
  if (!p.addSample(ir, red)) return;
  run.bpm.push_back(p.bpm());
  run.spo2.push_back(p.spo2());
  if (p.bpm() != 0 && run.firstShownSample < 0) run.firstShownSample = run.samples;
}

// Repeatable noise, roughly normal with standard deviation 1
struct TestNoise {
  uint32_t state;
  explicit TestNoise(uint32_t seed) : state(seed) {}
  double next() {
    double sum = 0;
    for (int i = 0; i < 12; i++) {
      state = state * 1103515245u + 12345u;
      sum += ((state >> 8) & 0xFFFF) / 65536.0;
    }
    return sum - 6.0;
  }
};

// A pulse wave with harmonics on a slowly breathing level, as the sensor would deliver it.
// "ratio" is R of the SpO2 formula: (red pulse / red level) / (infrared pulse / infrared level).
struct PulseSignal {
  double bpm;
  double amplitude = 100;   // sensor counts
  double noise = 10;
  double drift = 200;       // breathing, 15 per minute
  double ratio = 0.5;
  double level = 130000;
  double harmonic = 0.5;    // second harmonic relative to the fundamental (third: half of it)
};

static void playPulse(PulseEstimator& p, PulseRun& run, const PulseSignal& s, int seconds, uint32_t seed = 7) {
  const double kPi = 3.14159265358979323846;
  TestNoise noise(seed);
  for (int i = 0; i < seconds * 100; i++) {
    const double t = i / 100.0;
    const double phase = 2.0 * kPi * (s.bpm / 60.0) * t;
    const double pulse = std::sin(phase) + s.harmonic * std::sin(2 * phase + 0.8) +
                         0.5 * s.harmonic * std::sin(3 * phase + 1.6);
    const double wander = s.drift * std::sin(2.0 * kPi * 0.25 * t);
    const double ir = s.level + s.amplitude * pulse + wander + s.noise * noise.next();
    const double red = s.level * 0.75 + s.amplitude * s.ratio * 0.75 * pulse + wander * 0.7 + s.noise * noise.next();
    feedPulse(p, (uint32_t)(ir + 0.5), (uint32_t)(red + 0.5), run);
  }
}

static PulseRun runPulse(const PulseSignal& s, int seconds, uint32_t seed = 7) {
  PulseEstimator p;
  PulseRun run;
  playPulse(p, run, s, seconds, seed);
  return run;
}

static void testPulseRange() {
  section("pulse: every rate from 30 to 220 BPM is measured");
  const int rates[] = {30, 35, 40, 48, 60, 75, 93, 120, 150, 180, 200, 220};
  for (int rate : rates) {
    PulseSignal s;
    s.bpm = rate;
    const PulseRun run = runPulse(s, 40);
    CHECK(run.shown() >= 25);                       // 30 estimates in 40 s, the first after 10 s
    CHECK(run.allWithin(rate - 1, rate + 1));
    CHECK(run.firstShownSample > 0 && run.firstShownSample <= 1400);   // first value within 14 s
  }

  // The reported range is the range of the packet and of the edge server
  const PulseConfig cfg = defaultPulseConfig();
  CHECK(cfg.validMinBpm == (uint8_t)BPM_VALID_MIN && cfg.validMaxBpm == (uint8_t)BPM_VALID_MAX);
}

static void testPulseWeakSignal() {
  section("pulse: a weak pulse on a breathing level is not pulled upwards");
  // Design finding: with a weaker high-pass filter, breathing lifted the short lags of the
  // autocorrelation and a weak pulse of 160 was reported as 177 with full confidence.
  const int rates[] = {93, 130, 160, 190};
  for (int rate : rates) {
    for (uint32_t seed = 1; seed <= 5; seed++) {
      PulseSignal s;
      s.bpm = rate;
      s.amplitude = 15;
      const PulseRun run = runPulse(s, 40, seed * 101);
      CHECK(run.shown() >= 20);
      CHECK(run.allWithin(rate - 3, rate + 3));
    }
  }
  // Slow and weak: it may take longer or stay unknown, but it must not be wrong
  PulseSignal slow;
  slow.bpm = 45;
  slow.amplitude = 15;
  CHECK(runPulse(slow, 40).allWithin(42, 48));
}

static void testPulseHalfAndDouble() {
  section("pulse: neither half nor double the true rate");
  // A slow pulse with a strong second harmonic has a bump at half its period. It must
  // not be taken for a pulse of twice the rate: a slow heart would be shown as normal.
  const int rates[] = {30, 35, 40, 45, 50, 60, 75, 100};
  for (int rate : rates) {
    PulseSignal s;
    s.bpm = rate;
    s.harmonic = 0.9;
    const PulseRun run = runPulse(s, 40);
    CHECK(run.shown() >= 20);
    CHECK(run.allWithin(rate - 2, rate + 2));
  }
  // The opposite error (half the rate after a jolt) is covered by the recording
  // "r2_outside" in testPulseRecordings.
}

static void testPulseNoReading() {
  section("pulse: no reading without a pulse");
  {
    PulseSignal s;
    s.bpm = 93;
    s.amplitude = 0;
    s.noise = 30;
    CHECK(runPulse(s, 60).shown() == 0);            // noise only
    s.noise = 20;
    s.drift = 2000;
    CHECK(runPulse(s, 60).shown() == 0);            // breathing or slow movement only
  }
  {
    // Movement: the level jumps several times a second
    PulseEstimator p;
    PulseRun run;
    TestNoise noise(3);
    for (int i = 0; i < 6000; i++) {
      const int stepNo = (i / 137) % 5;
      feedPulse(p, (uint32_t)(130000 + stepNo * 900 + 20 * noise.next()), (uint32_t)(97000 + stepNo * 700 + 20 * noise.next()), run);
    }
    CHECK(run.shown() == 0);
  }
  {
    PulseEstimator p;
    PulseRun run;
    for (int i = 0; i < 6000; i++) feedPulse(p, 262143, 262143, run);   // sensor at its ceiling
    CHECK(run.bpm.empty() && p.bpm() == 0 && p.spo2() == 0);
  }
  {
    PulseEstimator p;
    PulseRun run;
    for (int i = 0; i < 6000; i++) feedPulse(p, 3000, 2500, run);       // no skin
    CHECK(run.bpm.empty() && p.bpm() == 0 && p.spo2() == 0);
  }
}

static void testPulseWithdrawal() {
  section("pulse: a value is withdrawn when the pulse is gone");
  PulseSignal good;
  good.bpm = 80;
  {
    // Pulse, then the same level without a pulse (sensor slipped)
    PulseEstimator p;
    PulseRun run;
    playPulse(p, run, good, 30);
    CHECK(run.last() == 80 || run.last() == 79 || run.last() == 81);
    PulseSignal flat = good;
    flat.amplitude = 0;
    PulseRun after;
    playPulse(p, after, flat, 20, 99);
    CHECK(after.last() == 0);
    // within 12 s: the 8-second window has to empty first, then 4 s without confirmation
    CHECK(after.bpm.size() >= 12 && after.bpm[11] == 0);
  }
  {
    // Skin contact lost: gone after half a second, and the next measurement starts from zero
    PulseEstimator p;
    PulseRun run;
    playPulse(p, run, good, 30);
    CHECK(p.bpm() != 0);
    for (int i = 0; i < 20; i++) p.addSample(3000, 2500);   // a dip of 0.2 s changes nothing
    CHECK(p.bpm() != 0);
    for (int i = 0; i < 40; i++) p.addSample(3000, 2500);   // 0.6 s in total
    CHECK(p.bpm() == 0 && p.spo2() == 0);
    PulseRun again;
    playPulse(p, again, good, 9);
    CHECK(again.bpm.empty());                               // nothing before the window is full again
    playPulse(p, again, good, 10, 5);
    CHECK(p.bpm() >= 79 && p.bpm() <= 81);
  }
}

static void testPulseRateChange() {
  section("pulse: a real change of rate is followed");
  PulseEstimator p;
  PulseRun run;
  PulseSignal s;
  s.bpm = 70;
  playPulse(p, run, s, 30);
  s.bpm = 130;
  playPulse(p, run, s, 30, 11);
  CHECK(run.last() >= 129 && run.last() <= 131);
  bool onlyOldOrNew = true;
  for (int v : run.bpm) {
    const bool oldRate = v >= 62 && v <= 72;   // the window holds both rates for a few seconds
    const bool newRate = v >= 128 && v <= 132;
    if (v != 0 && !oldRate && !newRate) onlyOldOrNew = false;
  }
  CHECK(onlyOldOrNew);
  // the new rate is reported within 12 s of the change (estimate 20 is at second 30)
  CHECK(run.bpm.size() > 32 && run.bpm[32] >= 128);
}

static void testPulseSpo2() {
  section("pulse: SpO2 follows the red to infrared ratio");
  struct Case { double ratio; int lo; int hi; };
  const Case cases[] = {{0.4, 99, 100}, {0.5, 97, 98}, {0.8, 89, 91}, {1.0, 84, 86}};
  for (const Case& c : cases) {
    PulseSignal s;
    s.bpm = 75;
    s.ratio = c.ratio;
    const PulseRun run = runPulse(s, 40);
    CHECK(run.spo2Shown() >= 25);
    CHECK(run.spo2Within(c.lo, c.hi));
  }
  // No SpO2 without a confirmed heart rate
  PulseSignal noPulse;
  noPulse.bpm = 75;
  noPulse.amplitude = 0;
  CHECK(runPulse(noPulse, 40).spo2Shown() == 0);
}

// Bench recordings of 14 Nov 2026 (firmware/tests/data): the estimator must reproduce
// on this PC what was measured on the tester.
static bool loadRecording(const char* name, std::vector<uint32_t>& ir, std::vector<uint32_t>& red) {
  std::ifstream in(std::string("data/ppg_") + name + ".csv");
  if (!in) return false;
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    const size_t comma = line.find(',');
    if (comma == std::string::npos) continue;
    ir.push_back((uint32_t)std::strtoul(line.c_str(), nullptr, 10));
    red.push_back((uint32_t)std::strtoul(line.c_str() + comma + 1, nullptr, 10));
  }
  return !ir.empty();
}

static PulseRun replayRecording(const char* name, bool& loaded) {
  std::vector<uint32_t> ir, red;
  loaded = loadRecording(name, ir, red);
  PulseEstimator p;
  PulseRun run;
  for (size_t i = 0; i < ir.size(); i++) feedPulse(p, ir[i], red[i], run);
  std::printf("    %-13s %3d estimates, %3d with a rate", name, (int)run.bpm.size(), run.shown());
  int lo = 999, hi = 0;
  for (int v : run.bpm) {
    if (v != 0 && v < lo) lo = v;
    if (v > hi) hi = v;
  }
  if (run.shown() > 0) std::printf(" (%d to %d BPM)", lo, hi);
  std::printf("\n");
  return run;
}

static void testPulseRecordings() {
  section("pulse: recordings of the bench measurements");
  bool loaded = false;
  {
    // Fingertip, counted pulse 92: the library detector found 6 of about 92 beats here
    const PulseRun run = replayRecording("finger", loaded);
    CHECK(loaded);
    CHECK(run.shown() * 100 >= (int)run.bpm.size() * 85);
    CHECK(run.allWithin(82, 102));
    CHECK(run.firstShownSample > 0 && run.firstShownSample <= 1500);
    CHECK(run.spo2Shown() > 0 && run.spo2Within(96, 100));
  }
  {
    // Inner side of the wrist, counted pulse 92
    const PulseRun run = replayRecording("wrist_inside", loaded);
    CHECK(loaded);
    CHECK(run.shown() * 100 >= (int)run.bpm.size() * 60);
    CHECK(run.allWithin(82, 102));
  }
  {
    // Outer side of the wrist, counted pulse 93 (during seconds 20 to 80): the pulse is
    // visible only for a short time. Few values, and none of them far off.
    const PulseRun run = replayRecording("wrist_rest", loaded);
    CHECK(loaded);
    CHECK(run.allWithin(78, 103));
    CHECK(run.shown() * 100 <= (int)run.bpm.size() * 30);
  }
  {
    // Typing: the firmware of that day reported 53 to 175 BPM here. Now: no reading.
    const PulseRun run = replayRecording("wrist_typing", loaded);
    CHECK(loaded);
    CHECK(run.shown() == 0);
  }
  {
    // Recorded with the new estimator on the wristband, outer side of the wrist with a
    // good signal, counted pulse 88. A small jolt at second 82 made the first version
    // report 45 BPM for 4 seconds (half the rate). Now nothing is reported until the
    // pulse is clear again.
    const PulseRun run = replayRecording("r2_outside", loaded);
    CHECK(loaded);
    CHECK(run.shown() * 100 >= (int)run.bpm.size() * 85);
    CHECK(run.allWithin(78, 98));
  }
}

// ---------------------------------------------------------------------------
// LiDAR node (Phase 10): RPLIDAR protocol and the scan message
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Motion state (motion_classifier.h, V5.4): synthetic 50 Hz traces
// ---------------------------------------------------------------------------
static uint32_t g_motionSeed = 12345;
static float motionNoise(float sd) {   // repeatable, roughly normal (sum of uniforms)
  float s = 0.0f;
  for (int i = 0; i < 6; i++) {
    g_motionSeed = g_motionSeed * 1103515245u + 12345u;
    s += ((g_motionSeed >> 8) & 0xFFFF) / 65535.0f - 0.5f;
  }
  return s * sd * 1.41f;
}

/** Feeds seconds of a trace; returns the share of the last half that showed state.
 *  forearm: g of gravity along the forearm (0.95 hanging, 0.2 seated or level; NaN: not given). */
template <typename F>
static float feedMotion(MotionClassifier& m, float seconds, F trace, MotionState want, float& t, float forearm = 0.95f) {
  int n = (int)(seconds * 50.0f), hits = 0, counted = 0;
  for (int i = 0; i < n; i++, t += 0.02f) {
    const float g = trace(t);
    MotionState s = m.update(g, forearm == forearm ? -forearm * g : NAN);
    if (i >= n / 2) { counted++; if (s == want) hits++; }
  }
  return counted ? (float)hits / counted : 0.0f;
}

static void testMotionClassifier() {
  section("motion state: still, walking, hand movement (V5.4, V5.5 forearm)");
  const float pi = 3.14159265f;
  float t = 0.0f;

  // Still on a table, sensor noise only
  MotionClassifier m;
  CHECK(feedMotion(m, 6, [&](float) { return 1.0f + motionNoise(0.01f); }, MOTION_STATE_STATIONARY, t) > 0.99f);

  // Walking at 1.8 steps a second: step jolts plus the arm's swing at half that, with noise
  for (float steps : {1.4f, 1.8f, 2.2f}) {
    MotionClassifier w;
    float tw = 0.0f;
    auto walk = [&](float x) {
      return 1.0f + 0.18f * std::sin(2 * pi * steps * x) + 0.10f * std::sin(pi * steps * x + 0.7f) + motionNoise(0.04f);
    };
    CHECK(feedMotion(w, 8, walk, MOTION_STATE_WALKING, tw) > 0.9f);
  }

  // Walking with the arm held still (carrying something): small step jolts only
  {
    MotionClassifier w;
    float tw = 0.0f;
    auto steps = [&](float x) { return 1.0f + 0.09f * std::sin(2 * pi * 1.7f * x) + motionNoise(0.02f); };
    CHECK(feedMotion(w, 8, steps, MOTION_STATE_WALKING, tw) > 0.9f);
  }

  // Hand movement without a rhythm (gestures, eating): not walking
  {
    MotionClassifier h;
    float th = 0.0f;
    float level = 1.0f;
    auto gestures = [&](float) { level += motionNoise(0.05f); level += (1.0f - level) * 0.05f; return level + motionNoise(0.03f); };
    float walking = feedMotion(h, 10, gestures, MOTION_STATE_WALKING, th, 0.2f);
    CHECK(walking < 0.1f);
    CHECK(h.state() == MOTION_STATE_HAND_MOVEMENT);
  }

  // Typing or tremor: fast (5 Hz) small movement, outside the step rhythm
  {
    MotionClassifier h;
    float th = 0.0f;
    auto typing = [&](float x) { return 1.0f + 0.08f * std::sin(2 * pi * 5.0f * x) + motionNoise(0.02f); };
    CHECK(feedMotion(h, 8, typing, MOTION_STATE_WALKING, th, 0.2f) < 0.1f);
  }

  // V5.5: a step-like rhythm with the forearm level (eating, hand to mouth once a second)
  {
    MotionClassifier h;
    float th = 0.0f;
    auto eating = [&](float x) { return 1.0f + 0.15f * std::sin(2 * pi * 1.0f * x) + motionNoise(0.03f); };
    CHECK(feedMotion(h, 8, eating, MOTION_STATE_WALKING, th, 0.3f) < 0.1f);
    CHECK(h.state() == MOTION_STATE_HAND_MOVEMENT);
    CHECK(h.forearm() > 0.25f && h.forearm() < 0.35f);
    MotionClassifier w;   // the same rhythm with the arm hanging is walking
    float tw = 0.0f;
    CHECK(feedMotion(w, 8, eating, MOTION_STATE_WALKING, tw, 0.95f) > 0.9f);
    MotionClassifier u;   // without the axis the forearm is not checked
    float tu = 0.0f;
    CHECK(feedMotion(u, 8, eating, MOTION_STATE_WALKING, tu, NAN) > 0.9f);
    CHECK(u.forearm() < 0.0f);
  }

  // V5.5: the heel-strike jolts (5 per second) on top of the steps no longer hide them
  {
    MotionClassifier w;
    float tw = 0.0f;
    auto walk = [&](float x) {
      return 1.0f + 0.15f * std::sin(2 * pi * 1.8f * x) + 0.12f * std::sin(2 * pi * 5.4f * x) + motionNoise(0.03f);
    };
    CHECK(feedMotion(w, 8, walk, MOTION_STATE_WALKING, tw) > 0.9f);
  }

  // Walking, then stopping: still again within 3 s; a single 0.3 s pause is not stopping
  {
    MotionClassifier w;
    float tw = 0.0f;
    auto walk = [&](float x) { return 1.0f + 0.2f * std::sin(2 * pi * 1.8f * x) + motionNoise(0.03f); };
    feedMotion(w, 6, walk, MOTION_STATE_WALKING, tw);
    CHECK(w.state() == MOTION_STATE_WALKING);
    bool stillAfterPause = false;
    for (int i = 0; i < 15; i++, tw += 0.02f) if (w.update(1.0f + motionNoise(0.01f)) != MOTION_STATE_WALKING) stillAfterPause = true;
    CHECK(!stillAfterPause);
    feedMotion(w, 1, walk, MOTION_STATE_WALKING, tw);
    int samplesToStill = 0;
    while (w.state() != MOTION_STATE_STATIONARY && samplesToStill < 500) { w.update(1.0f + motionNoise(0.01f)); samplesToStill++; tw += 0.02f; }
    CHECK(samplesToStill <= 150);   // 3 s
  }

  // Bad samples are ignored
  {
    MotionClassifier b;
    CHECK(b.update(std::nanf("")) == MOTION_STATE_STATIONARY);
    CHECK(b.update(-1.0f) == MOTION_STATE_STATIONARY);
  }
}

// ---------------------------------------------------------------------------
// V5.5: the bench recording of 28 Nov 2026 (raw accelerometer, tests/data)
// ---------------------------------------------------------------------------
struct BenchBlock {
  int id;
  std::string kind;
  std::vector<float> x, y, z;   // g
};

// Rows "id,kind,x_mg,y_mg,z_mg"; lines starting with # and the header are skipped
static std::vector<BenchBlock> loadBench(const char* path) {
  std::vector<BenchBlock> out;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == '#' || !(line[0] >= '0' && line[0] <= '9')) continue;
    std::vector<std::string> f;
    size_t start = 0;
    while (true) {
      const size_t comma = line.find(',', start);
      f.push_back(line.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
      if (comma == std::string::npos) break;
      start = comma + 1;
    }
    if (f.size() < 5) continue;
    const int id = std::atoi(f[0].c_str());
    if (out.empty() || out.back().id != id) { BenchBlock b; b.id = id; b.kind = f[1]; out.push_back(b); }
    out.back().x.push_back(std::atoi(f[2].c_str()) / 1000.0f);
    out.back().y.push_back(std::atoi(f[3].c_str()) / 1000.0f);
    out.back().z.push_back(std::atoi(f[4].c_str()) / 1000.0f);
  }
  return out;
}

static void testForearmRule() {
  section("V5.5 forearm rule: still after the impact, the forearm must lie flat and have turned");
  // x runs along the forearm: hanging = (-1, 0, 0), flat = (0, 0, -1), slanted 0.35 = 20 degrees
  struct Case { const char* what; float bx, bz; float ax, az; bool fall; };
  const Case cases[] = {
    { "hanging, then flat (a fall)",                -1.0f, 0.0f,  0.0f, -1.0f, true },
    { "flat, then hanging (arm dropped standing)",   0.0f, -1.0f, -1.0f, 0.0f, false },
    { "nearly flat, then flat (arm onto a table)",  -0.5f, -0.87f, 0.0f, -1.0f, false },
    { "hanging, then slanted (sitting down hard)",  -1.0f, 0.0f, -0.35f, -0.94f, false },
    { "hanging, then 0.2 g slanted (a fall)",       -1.0f, 0.0f, -0.2f, -0.98f, true },
  };
  for (const Case& c : cases) {
    FallDetector d;   // defaultFallConfig: V5.5
    uint32_t t = 1000;
    bool confirmed = false;
    for (int i = 0; i < 75; i++, t += 20) confirmed = d.update(1.0f, t, c.bx, 0.0f, c.bz) || confirmed;
    confirmed = d.update(0.3f, t, -0.3f, 0.0f, 0.0f) || confirmed; t += 20;          // one sample of free-fall
    for (int i = 0; i < 2; i++, t += 20) confirmed = d.update(8.0f, t, 8.0f * c.ax, 0.0f, 8.0f * c.az) || confirmed;
    for (int i = 0; i < 150; i++, t += 20) confirmed = d.update(1.01f, t, 1.01f * c.ax, 0.0f, 1.01f * c.az) || confirmed;
    std::printf("  %-45s %s (forearm %.2f, turned %.0f deg)\n", c.what, confirmed ? "FALL" : "no alarm",
                d.lastCheck().forearmLevel, d.lastCheck().turnDeg);
    CHECK(confirmed == c.fall);
    CHECK(d.lastCheck().outcome == (c.fall ? FALL_CHECK_CONFIRMED : FALL_CHECK_FOREARM));
  }
  {  // without the axes the rule is skipped (the old update), so a fall is not lost
    FallDetector d;
    uint32_t t = 1000;
    bool confirmed = false;
    for (int i = 0; i < 75; i++, t += 20) confirmed = d.update(1.0f, t) || confirmed;
    confirmed = d.update(0.3f, t) || confirmed; t += 20;
    for (int i = 0; i < 2; i++, t += 20) confirmed = d.update(8.0f, t) || confirmed;
    for (int i = 0; i < 150; i++, t += 20) confirmed = d.update(1.01f, t) || confirmed;
    CHECK(confirmed);
    CHECK(d.lastCheck().forearmLevel < 0.0f);
  }
  {  // the thesis configuration does not apply the rule
    FallDetector d(thesisFallConfig());
    CHECK(!d.config().orientationRule);
    CHECK(defaultFallConfig().orientationRule);
    CHECK(nearly(defaultFallConfig().freefallG, 0.60f));
    CHECK(defaultFallConfig().freefallMinMs == 20);
  }
}

static void testBenchFalls() {
  section("V5.5 bench recording 28 Nov 2026: 5 falls from kneeling, 19 arm drops / hard sits");
  const std::vector<BenchBlock> blocks = loadBench("data/fall_bench_2026-11-28.csv");
  CHECK(blocks.size() == 24);
  int falls = 0, fallsFound = 0, others = 0, othersRaised = 0, fallsThesis = 0, othersThesis = 0;
  for (const BenchBlock& b : blocks) {
    FallDetector v55;
    FallDetector thesis(thesisFallConfig());
    bool a = false, th = false;
    uint32_t t = 5000;
    for (size_t i = 0; i < b.x.size(); i++, t += 20) {
      const float g = std::sqrt(b.x[i] * b.x[i] + b.y[i] * b.y[i] + b.z[i] * b.z[i]);
      a = v55.update(g, t, b.x[i], b.y[i], b.z[i]) || a;
      th = thesis.update(g, t) || th;
    }
    const FallCheck& c = v55.lastCheck();
    std::printf("  %2d %-18s V5.5 %-8s thesis %-8s | lowest %.2f g, impact %5.1f g, motion %.3f g, forearm %.2f, turned %3.0f deg\n",
                b.id, b.kind.c_str(), a ? "FALL" : "-", th ? "FALL" : "-", c.lowestG, c.impactG, c.motionG,
                c.forearmLevel, c.turnDeg);
    if (b.kind == "FALL") { falls++; if (a) fallsFound++; if (th) fallsThesis++; }
    else { others++; if (a) othersRaised++; if (th) othersThesis++; }
  }
  std::printf("  V5.5: %d of %d falls found, %d of %d others raised. Algorithm 3 as before: %d falls, %d others\n",
              fallsFound, falls, othersRaised, others, fallsThesis, othersThesis);
  CHECK(falls == 5);
  CHECK(others == 19);
  CHECK(fallsFound == falls);
  CHECK(othersRaised == 0);
  CHECK(fallsThesis == 0);      // the recording really shows the problem of the 150 ms free-fall
  CHECK(othersThesis == 1);     // and the false alarm of the hard sit
}

static void testBenchMotion() {
  section("V5.5 bench recording 28 Nov 2026: walking against seated movement");
  const std::vector<BenchBlock> blocks = loadBench("data/motion_bench_2026-11-28.csv");
  CHECK(blocks.size() == 9);
  for (const BenchBlock& b : blocks) {
    MotionClassifier m;
    int counted = 0, walking = 0, still = 0;
    for (size_t i = 0; i < b.x.size(); i++) {
      const float g = std::sqrt(b.x[i] * b.x[i] + b.y[i] * b.y[i] + b.z[i] * b.z[i]);
      const MotionState s = m.update(g, b.x[i]);
      if (i < 150) continue;   // the first 3 s: the window fills and the state settles
      counted++;
      if (s == MOTION_STATE_WALKING) walking++;
      if (s == MOTION_STATE_STATIONARY) still++;
    }
    const int walkPct = counted ? walking * 100 / counted : 0, stillPct = counted ? still * 100 / counted : 0;
    std::printf("  %d %-5s walking %3d %%, still %3d %%\n", b.id, b.kind.c_str(), walkPct, stillPct);
    if (b.kind == "WALK") CHECK(walkPct >= 85);
    if (b.kind == "STILL") CHECK(stillPct >= 95);
    if (b.kind == "MOVE") CHECK(walkPct <= 15);
  }
}

static void testLidarDescriptors() {
  section("LiDAR: answer descriptors, health and info");
  rplidar::Descriptor d;
  const uint8_t scan[7] = {0xA5, 0x5A, 0x05, 0x00, 0x00, 0x40, 0x81};
  CHECK(rplidar::parseDescriptor(scan, d));
  CHECK(d.length == 5);
  CHECK(d.mode == 1);
  CHECK(d.type == rplidar::TYPE_SCAN);
  const uint8_t info[7] = {0xA5, 0x5A, 0x14, 0x00, 0x00, 0x00, 0x04};
  CHECK(rplidar::parseDescriptor(info, d));
  CHECK(d.length == 20);
  CHECK(d.mode == 0);
  CHECK(d.type == rplidar::TYPE_INFO);
  const uint8_t wrong[7] = {0xA5, 0x00, 0x14, 0x00, 0x00, 0x00, 0x04};
  CHECK(!rplidar::parseDescriptor(wrong, d));

  const uint8_t healthBytes[3] = {0x02, 0x34, 0x12};
  rplidar::Health health;
  rplidar::parseHealth(healthBytes, health);
  CHECK(health.status == rplidar::HEALTH_ERROR);
  CHECK(health.errorCode == 0x1234);
  CHECK(std::strcmp(rplidar::healthName(rplidar::HEALTH_GOOD), "OK") == 0);
  CHECK(std::strcmp(rplidar::healthName(7), "UNKNOWN") == 0);

  uint8_t raw[20];
  for (int i = 0; i < 20; i++) raw[i] = (uint8_t)i;
  rplidar::Info lidar;
  rplidar::parseInfo(raw, lidar);
  CHECK(lidar.model == 0 && lidar.firmwareMinor == 1 && lidar.firmwareMajor == 2 && lidar.hardware == 3);
  CHECK(lidar.serial[0] == 4 && lidar.serial[15] == 19);
}

static void testLidarSamples() {
  section("LiDAR: scan samples");
  uint8_t b[5];
  rplidar::Sample s;
  // 90 degrees (angle_q6 5760), 1234.5 mm (distance_q2 4938), quality 47, start of a turn
  rplidar::encodeSample(true, 47, 5760, 4938, b);
  CHECK(rplidar::decodeSample(b, s));
  CHECK(s.start);
  CHECK(s.quality == 47);
  CHECK(nearly(s.angleDeg, 90.0f));
  CHECK(nearly(s.distanceMm, 1234.5f));
  // Largest angle below 360 degrees, 12 m
  rplidar::encodeSample(false, 0, 23039, 48000, b);
  CHECK(rplidar::decodeSample(b, s));
  CHECK(!s.start);
  CHECK(nearly(s.angleDeg, 359.984f, 0.001f));
  CHECK(nearly(s.distanceMm, 12000.0f));
  // Check bits: S equal to not-S, or a check bit of 0, means the stream is out of step
  rplidar::encodeSample(true, 10, 100, 100, b);
  uint8_t bad[5];
  std::memcpy(bad, b, 5);
  bad[0] = (uint8_t)(bad[0] | 0x03);
  CHECK(!rplidar::decodeSample(bad, s));
  std::memcpy(bad, b, 5);
  bad[0] = (uint8_t)(bad[0] & 0xFC);
  CHECK(!rplidar::decodeSample(bad, s));
  std::memcpy(bad, b, 5);
  bad[1] = (uint8_t)(bad[1] & 0xFE);
  CHECK(!rplidar::decodeSample(bad, s));
}

static void testLidarStream() {
  section("LiDAR: byte stream gets back in step");
  std::vector<uint8_t> bytes;
  bytes.push_back(0x00);  // two stray bytes, as after starting in the middle of a sample
  bytes.push_back(0x00);
  uint8_t b[5];
  for (int i = 0; i < 3; i++) {
    rplidar::encodeSample(i == 0, 20, (uint16_t)(i * 640), (uint16_t)(4000 + i), b);
    bytes.insert(bytes.end(), b, b + 5);
  }
  rplidar::SampleStream stream;
  rplidar::Sample s;
  int complete = 0;
  int starts = 0;
  float lastAngle = -1.0f;
  for (uint8_t v : bytes) {
    if (stream.push(v, s)) {
      complete++;
      if (s.start) starts++;
      lastAngle = s.angleDeg;
    }
  }
  CHECK(complete == 3);
  CHECK(starts == 1);
  CHECK(nearly(lastAngle, 20.0f));
  CHECK(stream.badBytes() == 2);
}

static void testLidarTurn() {
  section("LiDAR: a turn reduced to 720 directions");
  CHECK(scanframe::binOf(0.0f) == 0);
  CHECK(scanframe::binOf(0.49f) == 0);
  CHECK(scanframe::binOf(0.5f) == 1);
  CHECK(scanframe::binOf(359.9f) == 719);
  CHECK(scanframe::binOf(360.0f) == 0);
  CHECK(scanframe::binOf(-0.25f) == 719);
  CHECK(scanframe::binOf(720.25f) == 0);

  static scanframe::Turn turn;
  turn.clear();
  turn.add(10.1f, 3000.0f);
  turn.add(10.3f, 1500.4f);   // same direction, nearer: kept (a person in front of a wall)
  turn.add(10.4f, 2000.0f);   // same direction, farther: not kept
  turn.add(20.0f, 0.0f);      // no return: counted, no distance
  turn.add(30.0f, 70000.0f);  // out of range: counted, no distance
  CHECK(turn.samples == 5);
  CHECK(turn.valid == 3);
  CHECK(turn.bins[20] == 1500);
  CHECK(turn.bins[40] == 0);
  CHECK(turn.bins[60] == 0);
}

static void testLidarFrame() {
  section("LiDAR: scan message layout");
  static scanframe::Turn turn;
  turn.clear();
  turn.add(0.0f, 1000.0f);
  turn.add(359.75f, 4321.0f);
  static uint8_t out[scanframe::FRAME_SIZE];
  CHECK(scanframe::FRAME_SIZE == 1452);
  CHECK(scanframe::pack(turn, 0x1234, 101, 0, out, sizeof(out)) == scanframe::FRAME_SIZE);
  CHECK(out[0] == 'S' && out[1] == 'L' && out[2] == 1 && out[3] == 0);
  CHECK(out[4] == 0x34 && out[5] == 0x12);
  CHECK(out[6] == 101 && out[7] == 0);
  CHECK(out[8] == 2 && out[9] == 0 && out[10] == 2 && out[11] == 0);
  CHECK(out[12] == (1000 & 0xFF) && out[13] == (1000 >> 8));
  const size_t last = scanframe::HEADER_SIZE + 719 * 2;
  CHECK(out[last] == (4321 & 0xFF) && out[last + 1] == (4321 >> 8));
  CHECK(scanframe::pack(turn, 0, 0, 0, out, scanframe::FRAME_SIZE - 1) == 0);
}

// ---------------------------------------------------------------------------
// V5.6 battery level (battery_gauge.h)
// ---------------------------------------------------------------------------
// A battery read once a second: the voltage it would have without a charger (`rest`),
// plus what the charger or the settling adds, plus ADC noise of +/-0.02 V.
struct BatterySim {
  BatteryGauge g;
  uint32_t t = 1000;
  uint32_t seed = 12345u;
  int lowest = 1000, highest = -1, rises = 0, falls = 0;
  float noise() {
    seed = seed * 1664525u + 1013904223u;
    return ((float)(seed >> 8) / 16777216.0f - 0.5f) * 0.04f;
  }
  void resetRange() { lowest = 1000; highest = -1; rises = 0; falls = 0; }
  // `volts(s)` gives the battery voltage s seconds into this stretch
  template <class F>
  void run(int seconds, bool usb, F volts) {
    for (int s = 0; s < seconds; s++, t += 1000) {
      const int before = g.percent();
      g.update(volts((float)s) + noise(), usb, t);
      const int p = g.percent();
      if (p > before) rises++;
      if (p < before) falls++;
      if (p < lowest) lowest = p;
      if (p > highest) highest = p;
    }
  }
};

static void testBatteryCharging() {
  section("V5.6 battery: plug in at 7 %, charge 48 min, unplug (the case of 29 Nov 2026)");
  BatterySim b;
  const float start = 3.41f, perSecond = 0.245f / (48.0f * 60.0f), riseV = 0.09f;
  b.run(120, false, [&](float) { return start; });
  const int beforePlug = b.g.percent();
  CHECK(beforePlug >= 6 && beforePlug <= 8);
  CHECK(!b.g.isCharging());

  // Plugged in: the charger adds 0.09 V at once (the old level jumped 7 -> 13 %)
  b.resetRange();
  b.run(180, true, [&](float s) { return start + s * perSecond + riseV; });
  std::printf("  plugged in: %d %% before, at most %d %% in the first 3 min (old: %d %%), rise %.3f V measured %d\n",
              beforePlug, b.highest, batteryPercentFromVoltage(start + riseV), b.g.chargeRise(),
              b.g.chargeRiseMeasured() ? 1 : 0);
  CHECK(b.g.isCharging());
  CHECK(b.highest <= beforePlug + 2);
  CHECK(b.g.chargeRiseMeasured());
  CHECK(nearly(b.g.chargeRise(), riseV, 0.02f));

  b.resetRange();
  const float at3 = start + 180.0f * perSecond;
  b.run(45 * 60, true, [&](float s) { return at3 + s * perSecond + riseV; });
  const float restEnd = start + 48.0f * 60.0f * perSecond;   // 3.655 V: 31 %
  const int atUnplug = b.g.percent();
  std::printf("  after 48 min: %d %% shown, the battery %d %% (old: %d %%)\n", atUnplug,
              batteryPercentFromVoltage(restEnd), batteryPercentFromVoltage(restEnd + riseV));
  CHECK(b.falls == 0);
  // Never ahead of the battery by more than 3 %; behind by the charger's rate limit at most
  CHECK(atUnplug >= batteryPercentFromVoltage(restEnd) - 9 && atUnplug <= batteryPercentFromVoltage(restEnd) + 3);

  // Unplugged: the voltage drops at once and settles for minutes (old: 50 -> 36 -> 31 %)
  b.resetRange();
  b.run(5 * 60, false, [&](float s) {
    return restEnd - s * (0.001f / 60.0f) + 0.025f * std::exp(-s / 90.0f);
  });
  std::printf("  5 min after unplugging: %d %% to %d %% (lowest %d %%)\n", atUnplug, b.g.percent(), b.lowest);
  CHECK(!b.g.isCharging());
  CHECK(b.rises == 0);
  CHECK(atUnplug - b.lowest <= 2);

  // Held back by the charging limit: 30 min after charging (the cell settled) the level
  // catches up with the battery, once
  b.resetRange();
  const float at5 = restEnd - 5.0f * 0.001f;
  b.run(40 * 60, false, [&](float s) { return at5 - s * (0.001f / 60.0f); });
  const int realAfter = batteryPercentFromVoltage(at5 - 40.0f * 0.001f);
  std::printf("  45 min after unplugging: %d %% shown, the battery %d %% (%d rise)\n", b.g.percent(), realAfter, b.rises);
  CHECK(b.rises <= 1);
  CHECK(std::abs(b.g.percent() - realAfter) <= 2);
}

static void testBatteryChargingBuildUp() {
  section("V5.6 battery: the cell's own rise builds up while charging (the case of 29 Nov 2026, 01:54)");
  // 12 % at the plug-in, an hour on the cable, the battery really at about 36 % after it.
  // The charging voltage: the battery + the charger's step 0.09 V + the cell's own rise,
  // which builds up to 0.12 V (15 min) and goes away after the cable is pulled (10 min).
  // V5.6 as first flashed followed it to 57 % and then fell 1 % a minute.
  BatterySim b;
  const float start = 3.48f, end = 3.68f, minutes = 61.0f;
  const float perSecond = (end - start) / (minutes * 60.0f);
  b.run(120, false, [&](float) { return start; });
  const int beforePlug = b.g.percent();
  b.resetRange();
  b.run((int)(minutes * 60), true, [&](float s) {
    return start + s * perSecond + 0.09f + 0.12f * (1.0f - std::exp(-s / 900.0f));
  });
  const int atUnplug = b.g.percent();
  const int real = batteryPercentFromVoltage(end);
  std::printf("  charged an hour: %d %% -> %d %% shown, the battery %d %%, the voltage said %d %%\n",
              beforePlug, atUnplug, real, batteryPercentFromVoltage(end + 0.12f));
  CHECK(b.falls == 0);
  CHECK(atUnplug <= real + 3);
  CHECK(atUnplug >= real - 5);
  b.resetRange();
  b.run(20 * 60, false, [&](float s) { return end + 0.12f * std::exp(-s / 600.0f); });
  std::printf("  20 min after unplugging: %d %% to %d %%\n", atUnplug, b.g.percent());
  CHECK(b.rises == 0);
  CHECK(atUnplug - b.lowest <= 3);
}

static void testBatteryNoiseAndDrain() {
  section("V5.6 battery: noise, a normal drain, an empty battery");
  {  // Steady at 3.85 V with noise and a dip of 0.15 V every 7 s (radio bursts): the level stays
    BatterySim b;
    uint32_t n = 0;
    b.run(30, false, [&](float) { return 3.85f; });
    b.resetRange();
    b.run(30 * 60, false, [&](float) { return (n++ % 7 == 0) ? 3.70f : 3.85f; });
    std::printf("  steady 3.85 V for 30 min with dips: %d to %d %%\n", b.lowest, b.highest);
    CHECK(b.highest - b.lowest <= 1);
  }
  {  // 3.95 V to 3.55 V in two hours: follows, never up
    BatterySim b;
    b.run(30, false, [&](float) { return 3.95f; });
    b.resetRange();
    const float drop = 0.40f / 7200.0f;
    b.run(7200, false, [&](float s) { return 3.95f - s * drop; });
    std::printf("  3.95 -> 3.55 V in 2 h: %d %% at the end, the battery %d %%\n", b.g.percent(),
                batteryPercentFromVoltage(3.55f));
    CHECK(b.rises == 0);
    CHECK(std::abs(b.g.percent() - batteryPercentFromVoltage(3.55f)) <= 4);
  }
  {  // Nearly empty: 3.40 V to 3.30 V in 8 minutes; the level reaches 0 soon after
    BatterySim b;
    b.run(30, false, [&](float) { return 3.40f; });
    b.run(8 * 60, false, [&](float s) { return 3.40f - s * (0.10f / 480.0f); });
    b.run(2 * 60, false, [&](float) { return 3.29f; });
    std::printf("  empty battery: %d %% shown\n", b.g.percent());
    CHECK(b.g.percent() <= 1);
  }
}

static void testBatteryChargerAndStart() {
  section("V5.6 battery: a plain charger (no USB data), start on the cable, bad readings");
  {
    BatterySim b;
    b.run(120, false, [&](float) { return 3.70f; });
    const int before = b.g.percent();
    b.run(10, false, [&](float) { return 3.79f; });     // the charger's step
    CHECK(b.g.isCharging());
    b.run(30, false, [&](float) { return 3.79f; });
    CHECK(b.g.chargeRiseMeasured());
    CHECK(nearly(b.g.chargeRise(), 0.09f, 0.02f));
    CHECK(b.g.percent() <= before + 1);
    b.run(30, false, [&](float) { return 3.70f; });     // pulled
    CHECK(!b.g.isCharging());
  }
  {  // Started on the PC cable: the step was not seen, the default rise applies
    BatterySim b;
    b.run(60, true, [&](float) { return 3.50f; });
    CHECK(b.g.isCharging());
    CHECK(!b.g.chargeRiseMeasured());
    CHECK(nearly(b.g.chargeRise(), BatteryGauge::DEFAULT_CHARGE_RISE, 0.001f));
    CHECK(b.g.percent() == batteryPercentFromVoltage(3.50f - BatteryGauge::DEFAULT_CHARGE_RISE) ||
          std::abs(b.g.percent() - batteryPercentFromVoltage(3.50f - BatteryGauge::DEFAULT_CHARGE_RISE)) <= 1);
  }
  {  // V5.7: restarted 10 min after charging at 39 %; the voltage still says 48 % (29 Nov 2026)
    BatterySim b;
    b.g.restoreLevel(39, b.t);
    b.run(1, false, [&](float) { return 3.73f; });   // the first reading (from 0 to the level)
    b.resetRange();
    b.run(30 * 60, false, [&](float s) { return 3.66f + 0.07f * std::exp(-(s + 1.0f) / 600.0f); });
    std::printf("  restart after charging: kept 39 %%, the voltage said %d %%: %d to %d %% shown\n",
                batteryPercentFromVoltage(3.73f), b.lowest, b.highest);
    CHECK(b.highest <= 39);
    CHECK(b.rises == 0);
  }
  {  // A kept level above an emptier battery: the voltage's level
    BatterySim b;
    b.g.restoreLevel(80, b.t);
    b.run(30, false, [&](float) { return 3.60f; });
    CHECK(b.g.percent() <= batteryPercentFromVoltage(3.60f) + 1);
  }
  {  // Not battery readings are ignored
    BatterySim b;
    b.run(30, false, [&](float) { return 3.85f; });
    const int p = b.g.percent();
    b.g.update(NAN, false, b.t);
    b.g.update(0.0f, false, b.t + 1000);
    b.g.update(6.0f, false, b.t + 2000);
    CHECK(b.g.percent() == p);
  }
}

int main() {
  std::printf("SHIRO firmware logic tests\n");
  testSelfTest();
  testCanonicalFall();
  testFreefallDuration();
  testFreefallThreshold();
  testImpactThreshold();
  testImpactWindow();
  testStillness();
  testImpactSettling();
  testHoldAndCounter();
  testHoldEndsWithoutSamples();
  testClockWrap();
  testBadSamples();
  testEverydayActivities();
  testSoftImpact();
  testRecordedFallValues();
  testFallCheckReport();
  testPacketLayout();
  testPacketRoundTrip();
  testPacketFallFlag();
  testPacketLimits();
  testPacketRejection();
  testVitalsFilter();
  testPulseRange();
  testPulseWeakSignal();
  testPulseHalfAndDouble();
  testPulseNoReading();
  testPulseWithdrawal();
  testPulseRateChange();
  testPulseSpo2();
  testPulseRecordings();
  testPacketHeaderCopies();
  testMotionClassifier();
  testForearmRule();
  testBenchFalls();
  testBenchMotion();
  testBatteryCharging();
  testBatteryChargingBuildUp();
  testBatteryNoiseAndDrain();
  testBatteryChargerAndStart();
  testLidarDescriptors();
  testLidarSamples();
  testLidarStream();
  testLidarTurn();
  testLidarFrame();

  std::printf("\n%d checks, %d failed\n", g_checks, g_failures);
  std::printf(g_failures == 0 ? "RESULT: PASS\n" : "RESULT: FAIL\n");
  return g_failures == 0 ? 0 : 1;
}
