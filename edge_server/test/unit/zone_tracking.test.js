// Unit tests: the zone a patient is shown in, with hysteresis (final fixes B6, services/ips/zones.js)
const { test, describe } = require('node:test');
const assert = require('node:assert/strict');
const { buildZones, zoneAt, trackZone, ZONE_HOLD_MS, UNCERTAINTY_M } = require('../../services/ips/zones');

// WARD-005 as configured on 20 Nov 2026: 2.29 x 3.39 m, door on the east wall, one bed
const WARD_005 = {
  length_x: 2.29, width_y: 3.39,
  door: { wall: 'EAST', x: 2.57, y: 0, width: 0.79 },
  beds: [{ bed_id: 'B1', bed_code: 'Bed 1', x: 1.19, y: 0.0, width: 1.1, length: 2.0, rotation_deg: 180 }]
};

/** Feeds positions 0.15 s apart (the broadcast rate); returns the zone shown after each. */
function run(map, points, holdMs, start = 0) {
  let state = null;
  return points.map((p, i) => {
    state = trackZone(state, zoneAt(map, p[0], p[1]), start + i * 150, holdMs);
    return state.zone.id;
  });
}

describe('zone with hysteresis (B6)', () => {
  const map = buildZones(WARD_005);

  test('the first position gives the zone at once', () => {
    assert.deepEqual(run(map, [[1.7, 1.0]], ZONE_HOLD_MS.BLE), ['BED:Bed 1']);
  });

  test('a Bluetooth position wandering across the bed edge does not flip the zone', () => {
    // in the bed zone, then 2 s alternating 0.2 m either side of its edge (y = 2.3)
    const points = [[1.7, 1.5], [1.7, 1.5]];
    for (let i = 0; i < 14; i++) points.push(i % 3 === 2 ? [1.7, 2.1] : [1.7, 2.5]);
    const shown = run(map, points, ZONE_HOLD_MS.BLE);
    assert.ok(shown.every(z => z === 'BED:Bed 1'), shown.join(','));
  });

  test('a real move to another zone shows after the hold time (3 s Bluetooth)', () => {
    const points = [[1.7, 1.0]];
    for (let i = 0; i < 30; i++) points.push([0.6, 3.0]);   // 4.5 s in the rest of the room
    const shown = run(map, points, ZONE_HOLD_MS.BLE);
    const firstRoom = shown.indexOf('ROOM');
    assert.ok(firstRoom > 0);
    assert.ok((firstRoom - 1) * 150 >= 3000 && (firstRoom - 1) * 150 < 3300, `after ${(firstRoom - 1) * 150} ms`);
    assert.equal(shown[shown.length - 1], 'ROOM');
  });

  test('LiDAR or headset positions change the zone after 1 s', () => {
    const points = [[1.7, 1.0]];
    for (let i = 0; i < 10; i++) points.push([0.6, 3.0]);
    const shown = run(map, points, ZONE_HOLD_MS.LIDAR);
    const firstRoom = shown.indexOf('ROOM');
    assert.ok((firstRoom - 1) * 150 >= 1000 && (firstRoom - 1) * 150 < 1200);
  });

  test('a different candidate restarts the hold time', () => {
    let s = trackZone(null, { id: 'ROOM' }, 0, 3000);
    s = trackZone(s, { id: 'DOOR' }, 100, 3000);
    s = trackZone(s, { id: 'BED:Bed 1' }, 2000, 3000);
    s = trackZone(s, { id: 'BED:Bed 1' }, 4000, 3000);
    assert.equal(s.zone.id, 'ROOM');
    s = trackZone(s, { id: 'BED:Bed 1' }, 5000, 3000);
    assert.equal(s.zone.id, 'BED:Bed 1');
  });

  test('the uncertainty radius follows the source', () => {
    assert.equal(UNCERTAINTY_M.BLE, 1.0);
    assert.ok(UNCERTAINTY_M.LIDAR < 0.5 && UNCERTAINTY_M.HEADSET < 0.5);
  });
});
