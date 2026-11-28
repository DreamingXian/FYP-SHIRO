#!/usr/bin/env node
// =============================================================================
// SHIRO - Replay of recorded position-test runs through the Bluetooth positioning
// (final fixes: F-4 Kalman settings, the STATIONARY lock, calibration from LiDAR)
//
// Every reading of a position-test run (4 per second) records each anchor's latest
// raw RSSI, the marked spot (true_x, true_y), and the LiDAR position when the LiDAR
// followed the wristband. This replays the raw RSSI through the same steps as
// services/ips_service.js (median of 5 -> 1D Kalman -> path-loss distance, capped and
// velocity-gated -> floor projection -> weighted least squares + refinement in the
// room -> smoothing by motion state) with settings to compare, and scores the
// result against the marked spots. No database, no network.
//
// Calibration "fit": each anchor's A and n are fitted from readings taken while the
// LiDAR followed the wristband (the LiDAR position gives the true distance), on the
// FIT sessions only, and scored on the other sessions (cross-validation).
//
// Usage (from edge_server):
//   node tools/replay_ble_runs.js [--dir data/position_tests] [--sessions id,id] [--fit id,id]
// =============================================================================
const fs = require('fs');
const path = require('path');
const { KalmanFilter1D } = require('../services/kalman_filter');
const geometry = require('../services/ips/geometry');
const { fitPathLoss } = require('../services/ips/ble_calibration');

const STALE_MS = 3500;             // as ips_service STALE_TIMEOUT_MS
const WRIST_Z = 0.85;              // as ips_service NOMINAL_WRISTBAND_Z
const SKIP_FIRST_MS = 3000;        // the first 3 s of a run: the tester just arrived on the spot

const args = process.argv.slice(2);
function opt(name, fallback = null) {
  const i = args.indexOf(`--${name}`);
  return i >= 0 && args[i + 1] ? args[i + 1] : fallback;
}
const dir = path.resolve(opt('dir', path.join(__dirname, '..', 'data', 'position_tests')));

function loadSessions() {
  const wanted = opt('sessions') ? opt('sessions').split(',') : null;
  return fs.readdirSync(dir)
    .filter(f => /^PT-\d{8}-\d{6}\.json$/.test(f))
    .map(f => JSON.parse(fs.readFileSync(path.join(dir, f), 'utf8')))
    .filter(s => !wanted || wanted.includes(s.id))
    .sort((a, b) => a.id.localeCompare(b.id));
}

const round = (v, d = 3) => (Number.isFinite(v) ? Math.round(v * 10 ** d) / 10 ** d : null);
function stats(errors) {
  const s = [...errors].sort((a, b) => a - b);
  const n = s.length;
  const pct = (p) => (n ? s[Math.min(n - 1, Math.max(0, Math.ceil(p * n) - 1))] : null);
  return {
    n,
    mean: n ? round(s.reduce((a, b) => a + b, 0) / n, 2) : null,
    median: round(pct(0.5), 2),
    p68: round(pct(0.68), 2),   // the radius of the uncertainty circle (final fixes B6)
    p95: round(pct(0.95), 2),
    within_1m: n ? round(100 * s.filter(e => e <= 1.0).length / n, 1) : null
  };
}

/**
 * One configuration of the pipeline, replayed over a session's runs in order (filters
 * carry over from run to run, as on the server).
 * cfg: { R, Q, median, lock: 'current' | 'off', window, calibration: Map anchor_id -> {A, n} }
 */
function replaySession(session, cfg) {
  const anchors = new Map(session.ward_snapshot.anchors.map(a => [a.anchor_id, a]));
  const room = { length_x: session.ward_snapshot.length_x, width_y: session.ward_snapshot.width_y };
  const corners = [[0, 0], [room.length_x, 0], [room.length_x, room.width_y], [0, room.width_y]];
  const reach = new Map([...anchors.values()].map(a => [a.anchor_id,
    Math.max(...corners.map(([x, y]) => Math.hypot(x - a.x, y - a.y))) + 0.15]));
  const medians = new Map(), kalmans = new Map(), prevDist = new Map(), lastAge = new Map();
  const errors = [], recorded = [];
  let locked = null, settling = [], prev = null, recent = [];

  for (const run of session.runs || []) {
    if (!Array.isArray(run.samples)) continue;
    const start = Date.parse(run.starts_at) || 0;
    for (const smp of run.samples) {
      const now = start + smp.t_ms;
      const fresh = [];
      for (const r of smp.anchors || []) {
        const a = anchors.get(r.anchor_id);
        if (!a || !Number.isFinite(r.raw_rssi) || r.age_ms > STALE_MS) continue;
        // A new packet only when this reading is newer than the one seen at the last sample
        const isNew = !lastAge.has(r.anchor_id) || r.age_ms < lastAge.get(r.anchor_id) + 200;
        lastAge.set(r.anchor_id, r.age_ms);
        let rssi;
        if (isNew || !kalmans.has(r.anchor_id)) {
          const w = medians.get(r.anchor_id) || [];
          w.push(r.raw_rssi);
          if (w.length > cfg.median) w.shift();
          medians.set(r.anchor_id, w);
          const med = geometry.getMedian(w);
          if (!kalmans.has(r.anchor_id)) kalmans.set(r.anchor_id, new KalmanFilter1D(cfg.R, cfg.Q, med));
          rssi = kalmans.get(r.anchor_id).update(med);
        } else {
          rssi = kalmans.get(r.anchor_id).x;
        }
        const cal = (cfg.calibration && cfg.calibration.get(r.anchor_id)) || { A: a.calibrated_a, n: a.calibrated_n };
        let d = Math.min(10 ** ((cal.A - rssi) / (10 * cal.n)), Math.max(1, reach.get(r.anchor_id)));
        const p = prevDist.get(r.anchor_id);
        if (p) {
          const dt = Math.max(0.08, (now - p.t) / 1000);
          const maxDelta = 1.3 * dt + 0.35;
          if (Math.abs(d - p.d) > maxDelta) d = p.d + Math.sign(d - p.d) * maxDelta;
        }
        prevDist.set(r.anchor_id, { d, t: now });
        const dz = Math.max(0, (a.z || 2.4) - WRIST_Z);
        const d2 = d > dz ? Math.sqrt(d * d - dz * dz)
          : Math.max(0.2, d * Math.max(0.1, d / Math.max(0.5, dz)) * 0.55);
        fresh.push({ x: a.x, y: a.y, d: d2 });
      }
      if (fresh.length === 0) continue;
      let solved;
      if (fresh.length >= 3) {
        const w = geometry.solveWeightedTrilateration(fresh);
        solved = w ? geometry.refinePositionWithinRoom(w, fresh, room) : null;
      } else if (fresh.length === 2) solved = geometry.computeWeightedCentroid(fresh);
      else solved = { x: fresh[0].x, y: fresh[0].y };
      if (!solved || !Number.isFinite(solved.x)) continue;

      // Smoothing by motion state
      let pos;
      const state = smp.motion_state || 'STATIONARY';
      // Release (final fixes, B2): the lock moves to where the last 2 s of positions are once
      // their median is more than releaseM away, whatever the motion state says
      recent.push({ ...solved, t: now });
      recent = recent.filter(q => now - q.t <= cfg.window * 1000);
      if (cfg.lock === 'release' && locked) {
        const m = { x: geometry.getMedian(recent.map(q => q.x)), y: geometry.getMedian(recent.map(q => q.y)) };
        if (Math.hypot(m.x - locked.x, m.y - locked.y) > cfg.releaseM) locked = m;
      }
      if (cfg.lock === 'current' || cfg.lock === 'release') {
        // As ips_service today: STATIONARY freezes, HAND_MOVEMENT stays within 0.22 m,
        // SETTLING takes the median of 30, WALKING follows at 1.3 m/s
        if (state === 'STATIONARY') {
          if (!locked) locked = { ...solved };
          const drift = Math.hypot(solved.x - locked.x, solved.y - locked.y);
          if (drift > 1.2) { locked.x += (solved.x - locked.x) * 0.05; locked.y += (solved.y - locked.y) * 0.05; }
          pos = { ...locked };
        } else if (state === 'HAND_MOVEMENT' && locked) {
          const dx = solved.x - locked.x, dy = solved.y - locked.y, dl = Math.hypot(dx, dy);
          pos = dl > 0.22 ? { x: locked.x + dx / dl * 0.22, y: locked.y + dy / dl * 0.22 } : { ...solved };
        } else if (state === 'SETTLING') {
          settling.push(solved); if (settling.length > 30) settling.shift();
          pos = { x: geometry.getMedian(settling.map(q => q.x)), y: geometry.getMedian(settling.map(q => q.y)) };
          locked = { ...pos };
        } else {
          pos = { ...solved };
          if (prev) {
            const dt = Math.max(0.08, (now - prev.t) / 1000), max = 1.3 * dt;
            const dx = solved.x - prev.x, dy = solved.y - prev.y, dl = Math.hypot(dx, dy);
            pos = dl > max ? { x: prev.x + dx / dl * max, y: prev.y + dy / dl * max }
              : { x: 0.45 * solved.x + 0.55 * prev.x, y: 0.45 * solved.y + 0.55 * prev.y };
          }
          locked = { ...pos };
        }
      } else {
        // No lock: the median of the last `window` positions, whatever the motion state
        pos = { x: geometry.getMedian(recent.map(q => q.x)), y: geometry.getMedian(recent.map(q => q.y)) };
      }
      prev = { ...pos, t: now };

      if (smp.t_ms < SKIP_FIRST_MS || !Number.isFinite(run.true_x)) continue;
      errors.push(Math.hypot(pos.x - run.true_x, pos.y - run.true_y));
      if (Number.isFinite(smp.ble_error_m)) recorded.push(smp.ble_error_m);
    }
  }
  return { errors, recorded };
}

/** Readings taken while the LiDAR followed the wristband: (anchor, raw RSSI, LiDAR distance). */
function lidarPairs(sessions) {
  const pairs = [];
  for (const s of sessions) {
    const anchors = new Map(s.ward_snapshot.anchors.map(a => [a.anchor_id, a]));
    for (const run of s.runs || []) {
      for (const smp of run.samples || []) {
        if (smp.source !== 'LIDAR' || smp.lidar_held || !Number.isFinite(smp.x)) continue;
        for (const r of smp.anchors || []) {
          const a = anchors.get(r.anchor_id);
          if (!a || !Number.isFinite(r.rssi) || r.age_ms > 1000) continue;
          const d3 = Math.hypot(smp.x - a.x, smp.y - a.y, (a.z || 2.4) - WRIST_Z);
          pairs.push({ anchor_id: r.anchor_id, rssi: r.rssi, distance: d3 });
        }
      }
    }
  }
  return pairs;
}

function main() {
  const sessions = loadSessions();
  if (sessions.length === 0) { console.log(`No sessions in ${dir}`); return; }
  const fitIds = opt('fit') ? opt('fit').split(',') : sessions.filter((_, i) => i % 2 === 1).map(s => s.id);
  const testSessions = sessions.filter(s => !fitIds.includes(s.id));
  const calibration = fitPathLoss(lidarPairs(sessions.filter(s => fitIds.includes(s.id))));

  const base = { R: 2.5, Q: 0.04, median: 5, lock: 'current', window: 2, releaseM: 0.8 };
  const configs = [
    ['today (R 2.5, Q 0.04, lock)', base],
    ['lock with release 0.8 m / 2 s', { ...base, lock: 'release' }],
    ['lock with release 0.6 m / 2 s', { ...base, lock: 'release', releaseM: 0.6 }],
    ['no lock, median 2 s', { ...base, lock: 'off', window: 2 }],
    ['no lock, median 4 s', { ...base, lock: 'off', window: 4 }],
    ['Kalman R 8, Q 0.04, no lock 2 s', { ...base, R: 8, lock: 'off' }],
    ['Kalman R 15, Q 0.02, no lock 2 s', { ...base, R: 15, Q: 0.02, lock: 'off' }],
    ['Kalman R 8, no lock 4 s', { ...base, R: 8, lock: 'off', window: 4 }],
  ];

  console.log(`Sessions: ${sessions.map(s => s.id).join(', ')}`);
  console.log(`Calibration fitted on: ${fitIds.join(', ') || '(none)'}; scored on: ${testSessions.map(s => s.id).join(', ')}`);
  for (const [id, c] of calibration) console.log(`  ${id}: A ${c.A} dBm, n ${c.n} (${c.count} readings, fit error ${c.rmsDb} dB)`);
  console.log('');
  const rows = [];
  for (const [label, cfg] of configs) {
    for (const cal of [null, calibration]) {
      if (cal && cal.size === 0) continue;
      const all = [], rec = [];
      for (const s of testSessions) {
        const r = replaySession(s, { ...cfg, calibration: cal });
        all.push(...r.errors); rec.push(...r.recorded);
      }
      rows.push({ setting: label + (cal ? ' + LiDAR calibration' : ''), ...stats(all), recorded_mean: stats(rec).mean });
    }
  }
  console.table(rows);
}

if (require.main === module) main();
module.exports = { replaySession, lidarPairs };
