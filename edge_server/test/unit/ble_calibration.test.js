// Tests of the Bluetooth calibration from LiDAR positions (services/ips/ble_calibration.js)
const test = require('node:test');
const assert = require('node:assert');
const { fitPathLoss } = require('../../services/ips/ble_calibration');

/** Readings of one anchor at distances from..to, from the model A, n, with noise (deterministic). */
function readings(anchorId, A, n, from, to, count, noiseDb = 0) {
  const out = [];
  for (let i = 0; i < count; i++) {
    const d = from + (to - from) * (i / (count - 1));
    const noise = noiseDb * Math.sin(i * 12.9898);   // repeatable, mean about 0
    out.push({ anchor_id: anchorId, rssi: A - 10 * n * Math.log10(d) + noise, distance: d });
  }
  return out;
}

test('A and n are recovered when the distances vary enough (1 to 6 m)', () => {
  const fit = fitPathLoss(readings('Anchor A', -60, 2.6, 1, 6, 200, 2));
  const a = fit.get('Anchor A');
  assert.ok(a, 'fitted');
  assert.ok(Math.abs(a.A - -60) < 1, `A ${a.A}`);
  assert.ok(Math.abs(a.n - 2.6) < 0.2, `n ${a.n}`);
  assert.strictEqual(a.nFitted, true);
});

test('in a small room (1.6 to 2.4 m) n cannot be seen: n stays 3.2 and only A is fitted', () => {
  const fit = fitPathLoss(readings('Anchor B', -58, 2.0, 1.6, 2.4, 200, 4));
  const b = fit.get('Anchor B');
  assert.strictEqual(b.n, 3.2);
  assert.strictEqual(b.nFitted, false);
  // With n = 3.2 the A that fits these readings best (their mean distance is about 2 m)
  assert.ok(b.A > -60 && b.A < -50, `A ${b.A}`);
});

test('an n outside 1.5 to 5 is not believed', () => {
  const fit = fitPathLoss(readings('Anchor C', -60, 8, 1, 6, 100));
  assert.strictEqual(fit.get('Anchor C').n, 3.2);
});

test('too few readings, or unusable values: no proposal', () => {
  assert.strictEqual(fitPathLoss(readings('Anchor D', -60, 3, 1, 5, 20)).size, 0);
  assert.strictEqual(fitPathLoss([{ anchor_id: 'X', rssi: NaN, distance: 2 }, null, { anchor_id: 'X', rssi: -60, distance: 0.1 }]).size, 0);
  assert.strictEqual(fitPathLoss(undefined).size, 0);
});

test('each anchor is fitted on its own readings', () => {
  const fit = fitPathLoss([...readings('A1', -55, 3, 1, 6, 80), ...readings('A2', -65, 3, 1, 6, 80)]);
  assert.ok(Math.abs(fit.get('A1').A - -55) < 0.5);
  assert.ok(Math.abs(fit.get('A2').A - -65) < 0.5);
});
