// Unit tests: patient positions from the LiDAR (Phase 10, step 5b). Finding
// people in a turn, following them, linking them to wristbands by position,
// the live service and the replay tool. Simulated turns of WARD-005.
const { test, describe } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('fs');
const os = require('os');
const path = require('path');
const { learnBackground } = require('../../services/room_sensor/background');
const { findPeople } = require('../../services/room_sensor/people');
const { createPeopleTracker } = require('../../services/room_sensor/people_tracker');
const { createLidarLinker, nearBed } = require('../../services/room_sensor/lidar_linker');
const { createWardPeople, mergeAcrossLidars } = require('../../services/room_sensor/ward_people');
const { createPeopleService } = require('../../services/room_sensor/people_service');
const lidarPositions = require('../../services/ips/lidar_positions');
const lidarRecord = require('../../services/ips/lidar_record');
const { replaySession } = require('../../tools/replay_lidar_runs');
const { WARD_005, simulateTurns, simulateTurn, rng } = require('./lidar_scene');

const POSE = { x: 2.11, y: 2.08, heading_deg: 270, base_height: 0.92 };
const ROOM = { length_x: WARD_005.length_x, width_y: WARD_005.width_y };
const { model: MODEL } = learnBackground(simulateTurns(WARD_005, POSE, 60, { seed: 2 }));
const BED = WARD_005.beds[0];   // x 1.19 to 2.29, y 0 to 2 (rotated 180: not turned)

const near = (a, b, m) => Math.hypot(a.x - b.x, a.y - b.y) <= m;
const turnWith = (people, seed = 5) => simulateTurn(WARD_005, POSE, { random: rng(seed), people });

describe('people in one turn', () => {
  test('the empty room shows nobody', () => {
    for (const turn of simulateTurns(WARD_005, POSE, 10, { seed: 31 })) {
      assert.deepEqual(findPeople(turn, MODEL, POSE, ROOM).people, []);
    }
  });

  test('a standing person is found at the middle of the body, not its near side', () => {
    for (let seed = 1; seed <= 10; seed++) {
      const { people } = findPeople(turnWith([{ x: 0.9, y: 1.5, r: 0.17 }], seed), MODEL, POSE, ROOM);
      assert.equal(people.length, 1, `seed ${seed}`);
      assert.ok(near(people[0], { x: 0.9, y: 1.5 }, 0.08), JSON.stringify(people[0]));
      assert.ok(people[0].width_m > 0.2 && people[0].points >= 9);
    }
  });

  test('a thin thing (a pole, a chair back) is not a person', () => {
    const { people, others } = findPeople(turnWith([{ x: 1.0, y: 2.8, r: 0.03 }]), MODEL, POSE, ROOM);
    assert.deepEqual(people, []);
    assert.equal(others.length, 1);
  });

  test('two people apart are two; torso and arm close together are one', () => {
    const two = findPeople(turnWith([{ x: 0.8, y: 1.2, r: 0.16 }, { x: 1.0, y: 2.6, r: 0.16 }]), MODEL, POSE, ROOM).people;
    assert.equal(two.length, 2);
    const body = findPeople(turnWith([{ x: 1.0, y: 1.6, r: 0.15 }, { x: 1.05, y: 1.95, r: 0.05 }]), MODEL, POSE, ROOM).people;
    assert.equal(body.length, 1, 'the arm is joined to the body');
  });

  test('a person straight ahead of the ▲ (directions 719 and 0) is one person', () => {
    const { people } = findPeople(turnWith([{ x: 1.3, y: 2.08, r: 0.17 }]), MODEL, POSE, ROOM);
    assert.equal(people.length, 1);
    assert.ok(near(people[0], { x: 1.3, y: 2.08 }, 0.08), JSON.stringify(people[0]));
  });

  test('returns beyond the walls are not people', () => {
    const turn = simulateTurns(WARD_005, POSE, 1, { seed: 3 })[0].slice();
    // A burst of returns 5 m away towards the north: outside the 3.39 m room
    for (let i = 170; i < 190; i++) turn[i] = 5000;
    assert.deepEqual(findPeople(turn, MODEL, POSE, ROOM).people, []);
  });
});

describe('following people from turn to turn', () => {
  test('confirmed after 3 of 5 turns, smoothed, let go after 1.5 s unseen', () => {
    const tr = createPeopleTracker();
    assert.deepEqual(tr.update([{ x: 1, y: 1 }], 0), []);
    assert.deepEqual(tr.update([{ x: 1.02, y: 1 }], 100), []);
    const seen = tr.update([{ x: 1.04, y: 1 }], 200);
    assert.equal(seen.length, 1);
    assert.ok(seen[0].x > 1.0 && seen[0].x < 1.04, 'smoothed');
    assert.equal(tr.update([], 1600).length, 1, 'still followed 1.4 s after the last sighting');
    assert.equal(tr.update([], 1800).length, 0, 'let go');
  });

  test('remembers when and where a person was first seen', () => {
    const tr = createPeopleTracker();
    let out = [];
    for (let k = 0; k < 10; k++) out = tr.update([{ x: 1.0 + 0.1 * k, y: 1.2 }], 1000 + k * 100);
    assert.equal(out.length, 1);
    assert.deepEqual([out[0].first_at, out[0].first_x, out[0].first_y], [1000, 1.0, 1.2]);
    assert.ok(out[0].x > 1.7, 'the present position moves on');
  });

  test('a single stray group never shows; two people keep their identities', () => {
    const tr = createPeopleTracker();
    tr.update([{ x: 2, y: 3 }], 0);
    for (let k = 1; k < 10; k++) assert.equal(tr.update([], k * 100).length, 0);

    const two = createPeopleTracker();
    let ids = null;
    for (let k = 0; k < 20; k++) {
      const out = two.update([{ x: 0.5 + 0.05 * k, y: 1 }, { x: 1.8 - 0.05 * k, y: 2 }], k * 100);
      if (k >= 2) {
        const byY = Object.fromEntries(out.map(p => [Math.round(p.y), p.id]));
        if (!ids) ids = byY;
        assert.deepEqual(byY, ids, `turn ${k}`);
      }
    }
  });
});

describe('linking people to wristbands, by position only', () => {
  const ble = (tagId, x, y, at) => ({ tagId, x, y, at });
  // Runs the linker every 100 ms for ms milliseconds with the given people and wristbands (functions of t)
  function run(linker, from, ms, peopleAt, wristbandsAt, beds = []) {
    let out = null;
    for (let t = from; t < from + ms; t += 100) out = linker.update({ t, people: peopleAt(t), wristbands: wristbandsAt(t), beds });
    return out;
  }

  test('one person near the Bluetooth position is linked after a second, not before', () => {
    const l = createLidarLinker();
    const people = () => [{ key: 'A#1', x: 1.0, y: 1.0, first_at: 0 }];
    const bands = (t) => [ble('TAG-1', 2.2, 1.6, t)];   // 1.34 m off, as Bluetooth often is
    let out = run(l, 0, 1000, people, bands);
    assert.deepEqual(out.positions, []);
    out = run(l, 1000, 400, people, bands);
    assert.deepEqual(out.positions.map(p => [p.tagId, p.key, p.held]), [['TAG-1', 'A#1', false]]);
    assert.equal(l.linkOf('TAG-1'), 'A#1');
  });

  test('not linked when the person is beyond 2 m, or when two people are about as near', () => {
    const far = createLidarLinker();
    assert.deepEqual(run(far, 0, 3000, () => [{ key: 'A#1', x: 0.3, y: 3.0 }], (t) => [ble('TAG-1', 2.0, 1.6, t)]).positions, []);

    const two = createLidarLinker();
    const both = () => [{ key: 'A#1', x: 1.0, y: 1.0 }, { key: 'A#2', x: 1.6, y: 1.0 }];
    assert.deepEqual(run(two, 0, 3000, both, (t) => [ble('TAG-1', 1.3, 1.4, t)]).positions, [], 'ambiguous');

    const clear = createLidarLinker();
    const out = run(clear, 0, 3000, both, (t) => [ble('TAG-1', 0.9, 1.2, t)]);
    assert.deepEqual(out.positions.map(p => p.key), ['A#1'], 'clearly nearer');
  });

  test('two wristbands, two people: each the nearest, never the same person twice', () => {
    const l = createLidarLinker();
    const people = () => [{ key: 'A#1', x: 0.6, y: 0.8 }, { key: 'A#2', x: 1.8, y: 2.8 }];
    const out = run(l, 0, 3000, people, (t) => [ble('TAG-1', 0.9, 1.1, t), ble('TAG-2', 1.6, 2.4, t)]);
    assert.deepEqual(out.positions.map(p => `${p.tagId}=${p.key}`).sort(), ['TAG-1=A#1', 'TAG-2=A#2']);

    const one = createLidarLinker();
    const single = () => [{ key: 'A#1', x: 1.0, y: 1.0 }];
    const res = run(one, 0, 3000, single, (t) => [ble('TAG-1', 1.2, 1.1, t), ble('TAG-2', 1.4, 1.3, t)]);
    assert.deepEqual(res.positions.map(p => p.tagId), ['TAG-1'], 'the nearer wristband gets the person');
  });

  test('a link ends when Bluetooth stays more than 2.5 m away for 5 s with someone else where it is', () => {
    const l = createLidarLinker();
    const people = () => [{ key: 'A#1', x: 0.4, y: 0.4 }, { key: 'A#2', x: 2.0, y: 3.0 }];
    run(l, 0, 2000, people, (t) => [ble('TAG-1', 0.8, 0.8, t)]);
    assert.equal(l.linkOf('TAG-1'), 'A#1');
    // Bluetooth 3.4 m away from t = 2 s: its 5 s average passes 2.5 m after about 4 s, then 5 s more
    run(l, 2000, 8000, people, (t) => [ble('TAG-1', 2.2, 3.3, t)]);
    assert.equal(l.linkOf('TAG-1'), 'A#1', 'still linked at 10 s');
    run(l, 10000, 2000, people, (t) => [ble('TAG-1', 2.2, 3.3, t)]);
    assert.notEqual(l.linkOf('TAG-1'), 'A#1', 'ended by 12 s');
    // ... and linked to the person the wristband is on
    run(l, 12000, 2000, people, (t) => [ble('TAG-1', 2.2, 3.3, t)]);
    assert.equal(l.linkOf('TAG-1'), 'A#2');
  });

  test('final fixes 2: Bluetooth far but nobody there (the wristband on a table): the link stays', () => {
    const l = createLidarLinker();
    const people = () => [{ key: 'A#1', x: 0.4, y: 0.4 }];
    run(l, 0, 2000, people, (t) => [ble('TAG-1', 0.8, 0.8, t)]);
    const out = run(l, 2000, 60000, people, (t) => [ble('TAG-1', 2.2, 3.3, t)]);
    assert.equal(l.linkOf('TAG-1'), 'A#1');
    assert.deepEqual(out.positions.map(p => [p.key, p.held]), [['A#1', false]]);
  });

  test('lost at the bed: held as lying in bed for as long as Bluetooth stays; a person who appears there is them again', () => {
    const l = createLidarLinker();
    const sitting = { key: 'A#1', x: 1.1, y: 1.0, first_at: 0, last_at: 0 };
    const band = (t) => [ble('TAG-1', 1.5, 1.3, t)];
    run(l, 0, 2000, (t) => [{ ...sitting, last_at: t }], band, [BED]);
    // The patient lies down: the LiDAR no longer sees them; a nurse was already standing at the bed
    const nurse = { key: 'A#2', x: 0.8, y: 1.3, first_at: 500, last_at: 0 };
    let out = run(l, 2000, 60000, (t) => [{ ...nurse, last_at: t }], band, [BED]);
    const held = out.positions.find(p => p.tagId === 'TAG-1');
    assert.equal(held.held, true);
    assert.equal(held.in_bed, true);
    assert.deepEqual([held.x, held.y], [1.1, 1.0]);
    assert.equal(l.linkOf('TAG-1'), null, 'the nurse who was already there is not taken for the patient');

    // The patient sits up: a new person where they were
    out = run(l, 62000, 300, (t) => [{ ...nurse, last_at: t }, { key: 'A#3', x: 1.2, y: 1.1, first_at: 62000, last_at: t }], band, [BED]);
    assert.equal(l.linkOf('TAG-1'), 'A#3');
    assert.equal(out.positions.find(p => p.tagId === 'TAG-1').held, false);
  });

  // Session PT-20261121-100601 (21 Nov 2026): last seen at (1.79, 0.73) while lying down,
  // Bluetooth at about (1.24, 1.94). Getting out on the west side, the tester was first
  // seen about 0.9 m from the held position and stayed a person without a wristband.
  const HELD = { x: 1.79, y: 0.73 };
  const lieDown = (l, band, beds = [BED]) => {
    run(l, 0, 2000, (t) => [{ key: 'A#1', ...HELD, first_at: 0, first_x: 1.4, first_y: 1.6, last_at: t }], band, beds);
    const out = run(l, 2000, 10000, () => [], band, beds);
    assert.deepEqual(out.positions.map(p => [p.held, p.in_bed]), [[true, true]], 'held in bed');
  };
  // A person who appears at first, at time from, and walks to the given point within 2 s
  const walker = (key, from, first, to) => (t) => {
    const k = Math.min(1, Math.max(0, (t - from) / 2000));
    return t < from ? [] : [{ key, x: first.x + k * (to.x - first.x), y: first.y + k * (to.y - first.y), first_at: from, first_x: first.x, first_y: first.y, last_at: t }];
  };

  test('held in bed: the patient getting out on either side or at the foot end is the patient again', () => {
    const band = (t) => [ble('TAG-1', 1.24, 1.94, t)];
    for (const [side, first, to] of [
      ['west side', { x: 0.95, y: 1.2 }, { x: 0.9, y: 2.3 }],    // 0.89 m from the held position
      ['foot end', { x: 1.7, y: 2.4 }, { x: 0.9, y: 2.3 }],      // 1.67 m
      ['sitting up', { x: 1.6, y: 0.9 }, { x: 1.35, y: 1.0 }]    // 0.25 m
    ]) {
      const l = createLidarLinker();
      lieDown(l, band);
      const out = run(l, 12000, 2500, walker('A#2', 12000, first, to), band, [BED]);
      assert.equal(l.linkOf('TAG-1'), 'A#2', side);
      const pos = out.positions.find(p => p.tagId === 'TAG-1');
      assert.equal(pos.held, false, side);
      assert.ok(near(pos, to, 0.01), `${side}: follows the person`);
    }
  });

  test('held in bed: a visitor who walks in and stands at the bedside is not taken for the patient', () => {
    const l = createLidarLinker();
    const band = (t) => [ble('TAG-1', 1.24, 1.94, t)];
    lieDown(l, band);
    // From the door to 0.7 m from the held position (the old rule, 0.8 m, took her for the patient)
    let out = run(l, 12000, 20000, walker('A#2', 12000, { x: 1.9, y: 3.0 }, { x: 1.1, y: 0.9 }), band, [BED]);
    assert.equal(l.linkOf('TAG-1'), null);
    assert.deepEqual(out.positions.map(p => [p.tagId, p.held, p.in_bed, p.x, p.y]), [['TAG-1', true, true, HELD.x, HELD.y]]);
    // She leaves; the patient gets up
    out = run(l, 32000, 2500, walker('A#3', 32000, { x: 0.95, y: 1.2 }, { x: 0.9, y: 2.3 }), band, [BED]);
    assert.equal(l.linkOf('TAG-1'), 'A#3');
  });

  test('held in bed: someone getting up from another bed is not the patient', () => {
    const BED_2 = { bed_id: 'BED-X-02', x: 3.4, y: 0, width: 1.0, length: 2, rotation_deg: 0 };
    const l = createLidarLinker();
    const band = (t) => [ble('TAG-1', 1.6, 1.3, t)];
    lieDown(l, band, [BED, BED_2]);
    run(l, 12000, 5000, walker('A#2', 12000, { x: 3.2, y: 1.0 }, { x: 2.5, y: 1.0 }), band, [BED, BED_2]);
    assert.equal(l.linkOf('TAG-1'), null);
  });

  test('held away from a bed: a new person must be within 0.8 m of the held position', () => {
    const band = (t) => [ble('TAG-1', 0.7, 2.6, t)];
    const hold = (l) => {
      run(l, 0, 2000, (t) => [{ key: 'A#1', x: 0.5, y: 2.5, first_at: 0, last_at: t }], band, [BED]);
      run(l, 2000, 2000, () => [], band, [BED]);
    };
    const nearBy = createLidarLinker();
    hold(nearBy);
    run(nearBy, 4000, 500, (t) => [{ key: 'A#2', x: 0.9, y: 2.8, first_at: 4000, last_at: t }], band, [BED]);
    assert.equal(nearBy.linkOf('TAG-1'), 'A#2', '0.5 m away');

    const farOff = createLidarLinker();
    hold(farOff);
    run(farOff, 4000, 500, (t) => [{ key: 'A#2', x: 1.4, y: 2.9, first_at: 4000, last_at: t }], band, [BED]);
    assert.equal(farOff.linkOf('TAG-1'), null, '0.99 m away');
  });

  test('final fixes 2: lost away from a bed (sitting still): held with no time limit, whatever Bluetooth says', () => {
    const l = createLidarLinker();
    run(l, 0, 2000, (t) => [{ key: 'A#1', x: 0.5, y: 2.5, last_at: t }], (t) => [ble('TAG-1', 0.6, 2.9, t)], [BED]);
    let out = run(l, 2000, 60000, () => [], (t) => [ble('TAG-1', 0.6, 2.9, t)], [BED]);
    assert.deepEqual(out.positions.map(p => [p.held, p.in_bed, p.x, p.y]), [[true, false, 0.5, 2.5]]);
    out = run(l, 62000, 30000, () => [], (t) => [ble('TAG-1', 2.0, 0.4, t)], [BED]);   // Bluetooth 2.6 m away
    assert.deepEqual(out.positions.map(p => [p.held, p.in_bed]), [[true, false]], 'still held');
    // They move again: a new person at the held position is them
    run(l, 92000, 500, (t) => [{ key: 'A#2', x: 0.6, y: 2.6, first_at: 92000, last_at: t }], (t) => [ble('TAG-1', 2.0, 0.4, t)], [BED]);
    assert.equal(l.linkOf('TAG-1'), 'A#2');
  });

  test('final fixes 2: lying in bed is held whatever Bluetooth says (the body moves its estimate)', () => {
    const b = createLidarLinker();
    run(b, 0, 2000, (t) => [{ key: 'A#1', x: 1.1, y: 1.0, last_at: t }], (t) => [ble('TAG-1', 1.4, 1.2, t)], [BED]);
    let out = run(b, 2000, 3000, () => [], (t) => [ble('TAG-1', 1.4, 1.2, t)], [BED]);
    assert.equal(out.positions[0].in_bed, true);
    out = run(b, 5000, 120000, () => [], (t) => [ble('TAG-1', 0.4, 3.3, t)], [BED]);   // Bluetooth 2.4 m away
    assert.deepEqual(out.positions.map(p => [p.held, p.in_bed, p.x, p.y]), [[true, true, 1.1, 1.0]]);
    // A new person near the Bluetooth position is not taken for the patient in bed
    out = run(b, 125000, 5000, (t) => [{ key: 'A#2', x: 0.4, y: 3.2, first_at: 125000, first_x: 0.4, first_y: 3.2, last_at: t }],
      (t) => [ble('TAG-1', 0.4, 3.3, t)], [BED]);
    assert.equal(b.linkOf('TAG-1'), null);
    assert.equal(out.positions.find(p => p.tagId === 'TAG-1').in_bed, true);
  });

  test('final fixes 2: held away from a bed, Bluetooth moved on with a new person: linked to them', () => {
    const l = createLidarLinker();
    run(l, 0, 2000, (t) => [{ key: 'A#1', x: 0.5, y: 2.5, last_at: t }], (t) => [ble('TAG-1', 0.6, 2.9, t)], [BED]);
    run(l, 2000, 3000, () => [], (t) => [ble('TAG-1', 0.6, 2.9, t)], [BED]);
    // Unseen, the patient walked 2.8 m on, wearing the wristband
    const walkedOn = (t) => [{ key: 'A#3', x: 2.6, y: 1.0, first_at: 5000, first_x: 2.6, first_y: 1.0, last_at: t }];
    run(l, 5000, 8000, walkedOn, (t) => [ble('TAG-1', 2.5, 1.2, t)], [BED]);
    assert.equal(l.linkOf('TAG-1'), 'A#3');
  });

  test('final fixes 2: held away from a bed, the wristband on the table: a nurse walking up to it is not linked', () => {
    const l = createLidarLinker();
    const table = (t) => [ble('TAG-1', 0.6, 2.9, t)];
    run(l, 0, 2000, (t) => [{ key: 'A#1', x: 0.5, y: 2.5, last_at: t }], table, [BED]);
    run(l, 2000, 3000, () => [], table, [BED]);
    const nurse = (t) => [{ key: 'A#4', x: 1.0, y: 3.3, first_at: 5000, first_x: 1.9, first_y: 3.0, last_at: t }];
    const out = run(l, 5000, 20000, nurse, table, [BED]);
    assert.equal(l.linkOf('TAG-1'), null);
    assert.deepEqual(out.positions.map(p => [p.held, p.x, p.y]), [[true, 0.5, 2.5]]);
  });

  test('final fixes 2: a wristband not heard keeps its LiDAR position, up to 30 min', () => {
    const l = createLidarLinker();
    run(l, 0, 2000, () => [{ key: 'A#1', x: 1, y: 1 }], (t) => [ble('TAG-1', 1.2, 1.2, t)]);
    let out = run(l, 2000, 60000, () => [{ key: 'A#1', x: 1.5, y: 1 }], () => []);
    assert.deepEqual(out.ended, []);
    assert.deepEqual(out.positions.map(p => [p.key, p.x]), [['A#1', 1.5]], 'followed while not heard');
    out = l.update({ t: 2000 + 1800000, people: [{ key: 'A#1', x: 1, y: 1 }], wristbands: [] });
    assert.deepEqual(out.ended, ['TAG-1']);
    assert.deepEqual(out.positions, []);

    // Lying in bed on the wristband: a packet gets through now and then (one every 10 s,
    // anywhere in the room): held, with no time limit
    const b = createLidarLinker();
    run(b, 0, 2000, (t) => [{ key: 'A#1', x: 1.1, y: 1.0, last_at: t }], (t) => [ble('TAG-1', 1.4, 1.2, t)], [BED]);
    const blocked = (t) => (t % 10000 < 300 ? [ble('TAG-1', 0.3 + (t % 70000) / 30000, 3.2, t)] : []);
    out = run(b, 2000, 3600000, () => [], blocked, [BED]);
    assert.deepEqual(out.positions.map(p => [p.held, p.in_bed, p.x, p.y]), [[true, true, 1.1, 1.0]], 'an hour later');
    // Heard again: still held; getting up is them again
    run(b, 3602000, 2000, () => [], (t) => [ble('TAG-1', 1.4, 1.2, t)], [BED]);
    run(b, 3604000, 500, (t) => [{ key: 'A#2', x: 1.0, y: 1.1, first_at: 3604000, last_at: t }], (t) => [ble('TAG-1', 1.4, 1.2, t)], [BED]);
    assert.equal(b.linkOf('TAG-1'), 'A#2');
  });

  test('final fixes 2b: held in bed, the wristband switched off (silent for 60 s): the hold ends', () => {
    const b = createLidarLinker();
    run(b, 0, 2000, (t) => [{ key: 'A#1', x: 1.1, y: 1.0, last_at: t }], (t) => [ble('TAG-1', 1.4, 1.2, t)], [BED]);
    run(b, 2000, 3000, () => [], (t) => [ble('TAG-1', 1.4, 1.2, t)], [BED]);
    let out = run(b, 5000, 59000, () => [], () => [], [BED]);
    assert.deepEqual(out.positions.map(p => p.in_bed), [true], 'not before 60 s');
    out = b.update({ t: 5000 + 60000, people: [], wristbands: [], beds: [BED] });
    assert.deepEqual(out.ended, ['TAG-1']);
    assert.deepEqual(out.positions, []);
  });

  test('bed footprint with its margin', () => {
    assert.equal(nearBed([BED], 1.0, 1.0, 0.5), true);
    assert.equal(nearBed([BED], 0.5, 1.0, 0.5), false);
    assert.equal(nearBed([BED], 1.5, 2.4, 0.5), true);
  });
});

describe('the people of a ward', () => {
  test('a walking person is followed and linked to the wristband whose Bluetooth estimate is about 1 m off', () => {
    const wp = createWardPeople();
    const random = rng(12);
    let last = null;
    for (let k = 0; k < 40; k++) {
      const x = 0.7 + 0.02 * k;
      const turn = simulateTurn(WARD_005, POSE, { random, people: [{ x, y: 2.4, r: 0.17 }] });
      last = wp.turn({
        deviceId: 'lidar-001', distancesMm: turn, model: MODEL, pose: POSE, room: ROOM, beds: WARD_005.beds,
        t: k * 100, wristbands: [{ tagId: 'TAG-1', x: x + 0.8 + 0.3 * (random() - 0.5), y: 1.8, at: k * 100 }]
      });
    }
    assert.equal(last.people.length, 1);
    assert.equal(last.people[0].tag_id, 'TAG-1');
    assert.equal(last.positions.length, 1);
    assert.ok(near(last.positions[0], { x: 0.7 + 0.02 * 39, y: 2.4 }, 0.1), JSON.stringify(last.positions[0]));
  });

  test('two LiDARs that see the same person give one entry', () => {
    const merged = mergeAcrossLidars([
      { key: 'a#1', device_id: 'a', x: 1, y: 1, last_at: 100 },
      { key: 'b#4', device_id: 'b', x: 1.2, y: 1.1, last_at: 200 },
      { key: 'b#5', device_id: 'b', x: 2, y: 3, last_at: 200 }
    ]);
    assert.deepEqual(merged.map(p => p.key).sort(), ['b#4', 'b#5']);
  });
});

describe('the live service', () => {
  function setup({ ready = true } = {}) {
    let listener = null;
    const applied = [];
    const ended = [];
    const messages = [];
    let setup_ = ready ? { ward_id: 'WARD-005', pose: { x: 2.11, y: 2.08, heading_deg: 270 }, model: MODEL, learned_at: 1 } : null;
    const service = createPeopleService({
      setupOf: () => setup_,
      onFrame: (fn) => { listener = fn; return () => { listener = null; }; },
      getWardLayout: async () => ({ ...WARD_005 }),
      getWardBluetooth: () => [{ tagId: 'TAG-1', x: 1.4, y: 2.2, at: clock }],
      applyPosition: (tagId, pos) => applied.push({ tagId, ...pos }),
      endPosition: (tagId) => ended.push(tagId),
      broadcast: (m) => messages.push(m)
    });
    service.start();
    let clock = 1000;
    const random = rng(21);
    return {
      service, applied, ended, messages,
      setReady: (v) => { setup_ = v ? { ward_id: 'WARD-005', pose: { x: 2.11, y: 2.08, heading_deg: 270 }, model: MODEL, learned_at: 1 } : null; },
      async turns(n, people = [{ x: 0.8, y: 2.3, r: 0.17 }]) {
        for (let k = 0; k < n; k++) {
          clock += 100;
          const distancesMm = simulateTurn(WARD_005, POSE, { random, people });
          if (listener) listener({ deviceId: 'lidar-001', frame: { distancesMm }, at: clock });
          await new Promise(r => setImmediate(r));
        }
      }
    };
  }

  test('links the person, gives the IPS their position, and sends the people at most 10 times a second', async () => {
    const t = setup();
    await t.turns(25);
    assert.ok(t.applied.length > 0, 'a LiDAR position was given');
    const last = t.applied[t.applied.length - 1];
    assert.equal(last.tagId, 'TAG-1');
    assert.equal(last.wardId, 'WARD-005');
    assert.equal(last.held, false);
    assert.ok(near(last, { x: 0.8, y: 2.3 }, 0.1), JSON.stringify(last));
    const people = t.messages.filter(m => m.type === 'ROOM_PEOPLE');
    assert.ok(people.length >= 20 && people.length <= 26, `${people.length} messages in 2.5 s: at most 10 a second`);
    for (let i = 1; i < people.length; i++) {
      if (people[i].people.length === people[i - 1].people.length) assert.ok(people[i].at - people[i - 1].at >= 100);
    }
    assert.equal(people[people.length - 1].people[0].tag_id, 'TAG-1');
    assert.deepEqual(t.service.peopleOfWard('WARD-005').people.map(p => p.tag_id), ['TAG-1']);
    assert.deepEqual(t.service.peopleOfWard('WARD-999'), { ward_id: 'WARD-999', at: null, people: [] });
  });

  test('a LiDAR that can no longer be used (moved, learning): its patients go back to Bluetooth', async () => {
    const t = setup();
    await t.turns(25);
    t.setReady(false);
    await t.turns(1);
    assert.deepEqual(t.ended, ['TAG-1']);
    const lastMessage = t.messages[t.messages.length - 1];
    assert.deepEqual([lastMessage.type, lastMessage.people], ['ROOM_PEOPLE', []]);
  });

  test('without an empty room nothing happens', async () => {
    const t = setup({ ready: false });
    await t.turns(20);
    assert.deepEqual([t.applied, t.ended, t.messages], [[], [], []]);
  });
});

describe('LiDAR positions in the IPS', () => {
  test('fresh for a second after each renewal; a change of kind is reported as new', () => {
    lidarPositions.clearAll();
    assert.equal(lidarPositions.set('TAG-1', { x: 1, y: 1, wardId: 'W', key: 'a#1' }, 0), true);
    assert.equal(lidarPositions.set('TAG-1', { x: 1.1, y: 1, wardId: 'W', key: 'a#1' }, 100), false);
    assert.equal(lidarPositions.set('TAG-1', { x: 1.1, y: 1, wardId: 'W', key: 'a#1', held: true, inBed: true }, 200), true);
    assert.equal(lidarPositions.fresh('TAG-1', 1200).inBed, true);
    assert.equal(lidarPositions.fresh('TAG-1', 1201), null);
    assert.deepEqual(lidarPositions.takeStale(1300), ['TAG-1']);
    assert.equal(lidarPositions.end('TAG-1'), false);
  });
});

describe('replay of recorded runs', () => {
  test('a recorded run gives the LiDAR position at the readings, scored against the spot', () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'shiro-replay-'));
    try {
      const startsAt = 1_800_000_000_000;
      const spot = { x: 0.8, y: 2.3 };
      const random = rng(8);
      const frames = [];
      for (let t = -3000; t <= 5000; t += 100) {
        const d = simulateTurn(WARD_005, POSE, { random, people: [{ ...spot, r: 0.17 }] });
        frames.push(lidarRecord.frameEntry(t, 'lidar-001', { sequence: 0, turnMs: 100, samples: 500, valid: 480, distancesMm: Uint16Array.from(d) }));
      }
      const track = [];
      for (let t = -3000; t <= 5000; t += 250) track.push({ t_ms: t, status: 'ONLINE', source: 'BLE', x: 1.9, y: 1.5, raw_x: 1.7, raw_y: 1.6 });
      const sensor = { ...WARD_005.room_sensors[0], background: { learned_at: 1, turns: 60, coverage_pct: 99, unsteady_pct: 0, model: MODEL } };
      fs.writeFileSync(path.join(dir, 'PT-1-run1.lidar.json.gz'), lidarRecord.pack({
        session_id: 'PT-1', run: 1, ward_id: 'WARD-005', tag_id: 'TAG-1', created_at: startsAt - 3000, starts_at: startsAt, ends_at: startsAt + 5000,
        truth: { ...spot }, sensors: [lidarRecord.sensorEntry(sensor)], frames, track
      }));
      const samples = [];
      for (let t = 250; t <= 5000; t += 250) {
        samples.push({ t_ms: t, available: true, source: 'BLE', x: 1.9, y: 1.5, error_m: 1.39, zone_ok: false });
      }
      fs.writeFileSync(path.join(dir, 'PT-1.json'), JSON.stringify({
        id: 'PT-1', name: 'replay test', ward_snapshot: { ...WARD_005 },
        runs: [{ number: 1, spot: 'P1', tag_id: 'TAG-1', true_x: spot.x, true_y: spot.y, true_zone: 'ROOM', facing: 'N', posture: 'STANDING', duration_s: 5, samples }]
      }));
      const result = replaySession('PT-1', dir);
      const all = result.summary.all;
      assert.equal(all.readings, 20);
      assert.deepEqual(all.sources, { LIDAR: 100 });
      assert.ok(all.replay.mean < 0.08, JSON.stringify(all.replay));
      assert.equal(all.shown.mean, 1.39);
      assert.ok(result.runs[0].first_link_ms < 0, 'linked during the countdown');
    } finally {
      fs.rmSync(dir, { recursive: true, force: true });
    }
  });
});
