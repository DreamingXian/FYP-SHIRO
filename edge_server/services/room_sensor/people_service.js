// =============================================================================
// SHIRO Edge Server - Patient positions from the LiDARs (Phase 10, step 5b)
// For every turn of a LiDAR that is placed in a ward and has its empty room
// learned (room_sensor_manager.peopleSetup):
//   - finds and follows the people in the ward and links them to wristbands
//     (ward_people.js), using the wristbands' unsmoothed Bluetooth positions
//   - gives the IPS the position of each linked or held patient
//     (ips_service.applyLidarPosition / endLidarPosition)
//   - sends the people the LiDARs see to the dashboards (WebSocket
//     ROOM_PEOPLE, at most 10 a second per ward: every turn of the LiDAR), with the wristband each one
//     is linked to; the ones without show as grey dots on the Live Map
//   - reports a patient who left through the door, or stands at the door for
//     10 s (onGeofence; services/alerts/geofence_alerts.js raises the alert)
// A LiDAR whose empty room is being learned, or that has probably been moved,
// is not used until it is fine again.
// =============================================================================
const logger = require('../../utils/logger');
const { createWardPeople } = require('./ward_people');
const { buildZones } = require('../ips/zones');

const BROADCAST_INTERVAL_MS = 100;   // final fixes 2: every turn (was 200 ms), so the grey dots move in real time
const BEDS_REFRESH_MS = 15000;   // the patients' beds are read again this often

const round2 = (v) => Math.round(v * 100) / 100;

/**
 * @param {object} deps
 * @param {Function} deps.setupOf            (deviceId) => room_sensor_manager.peopleSetup result or null
 * @param {Function} deps.onFrame            (listener) => stop; listener({mac, deviceId, frame, at})
 * @param {Function} deps.getWardLayout      async (wardId) => { length_x, width_y, beds, door } or null
 * @param {Function} deps.getWardBluetooth   (wardId) => [{tagId, x, y, at}]
 * @param {Function} [deps.getAssignedBeds]  async () => [{device_id, ward_id, bed_id}]: the bed of each bound
 *                                           wristband's patient (the linker's bed rule), read every 15 s
 * @param {Function} deps.applyPosition      (tagId, {x, y, wardId, key, held, inBed}, now) => bool
 * @param {Function} deps.endPosition        (tagId, now) => void
 * @param {Function} [deps.broadcast]
 * @param {Function} [deps.onGeofence]       ({kind: 'LEFT_WARD'|'AT_DOOR', tagId, wardId, x, y, at, seconds, door}) => void|Promise
 * @param {object}   [deps.options]          overrides for ward_people
 */
function createPeopleService({
  setupOf, onFrame, getWardLayout, getWardBluetooth, applyPosition, endPosition,
  broadcast = () => {}, onGeofence = () => {}, getAssignedBeds = async () => [], options = {}
} = {}) {
  const wards = new Map();       // ward_id -> { people: ward_people, latest: {at, people}, lastBroadcast, lastCount }
  const deviceWard = new Map();  // device_id -> ward_id it was used in
  const learnedAt = new Map();   // device_id -> learned_at of the empty room in use
  const layouts = new Map();     // ward_id -> layout | null (not found) ; missing while loading
  const loading = new Set();
  let stopListening = null;
  // The bed of each bound wristband's patient: device_id (upper case) -> { ward_id, bed_id }
  let assignedBeds = new Map();
  let bedsReadAt = -Infinity;
  let bedsLoading = false;

  function refreshAssignedBeds(now) {
    if (bedsLoading || now - bedsReadAt < BEDS_REFRESH_MS) return;
    bedsLoading = true;
    bedsReadAt = now;
    Promise.resolve()
      .then(() => getAssignedBeds())
      .then(rows => {
        const next = new Map();
        for (const r of rows || []) {
          if (r && r.device_id && r.ward_id && r.bed_id !== null && r.bed_id !== undefined) {
            next.set(String(r.device_id).toUpperCase(), { ward_id: r.ward_id, bed_id: r.bed_id });
          }
        }
        assignedBeds = next;
      })
      .catch(err => logger.warn(`[ROOM PEOPLE] Beds of the patients not read: ${err.message}`))
      .finally(() => { bedsLoading = false; });
  }

  /** The wristbands of a ward, each with the bed of its patient when that bed is in this ward. */
  function withBeds(wardId, wristbands, beds) {
    return wristbands.map(w => {
      const a = assignedBeds.get(String(w.tagId).toUpperCase());
      if (!a || a.ward_id !== wardId) return w;
      const bed = (beds || []).find(b => String(b.bed_id) === String(a.bed_id));
      return bed ? { ...w, bed } : w;
    });
  }

  function wardState(wardId) {
    let w = wards.get(wardId);
    if (!w) {
      w = { people: createWardPeople(options), latest: { at: null, people: [] }, lastBroadcast: 0, lastCount: 0 };
      wards.set(wardId, w);
    }
    return w;
  }

  function loadLayout(wardId) {
    if (loading.has(wardId)) return;
    loading.add(wardId);
    Promise.resolve()
      .then(() => getWardLayout(wardId))
      .then(layout => {
        if (!layout) {
          layouts.set(wardId, null);
          return;
        }
        const room = { length_x: Number(layout.length_x), width_y: Number(layout.width_y), beds: layout.beds || [] };
        const doorZone = layout.door ? buildZones({ ...room, door: layout.door, beds: [] }).zones.find(z => z.type === 'DOOR') : null;
        layouts.set(wardId, { ...room, door: doorZone ? doorZone.rect : null });
      })
      .catch(err => logger.warn(`[ROOM PEOPLE] Layout of ${wardId} not loaded: ${err.message}`))
      .finally(() => loading.delete(wardId));
  }

  /** A LiDAR stops being used in its ward: what it saw is forgotten; patients only it saw go back to Bluetooth. */
  function dropDevice(deviceId, now) {
    const wardId = deviceWard.get(deviceId);
    deviceWard.delete(deviceId);
    learnedAt.delete(deviceId);
    if (!wardId || !wards.has(wardId)) return;
    const w = wards.get(wardId);
    w.people.dropLidar(deviceId);
    if (![...deviceWard.values()].includes(wardId)) {
      for (const tagId of w.people.clear()) endPosition(tagId, now);
      wards.delete(wardId);
      broadcast({ type: 'ROOM_PEOPLE', ward_id: wardId, at: now, people: [] });
    }
  }

  /** Hands a door event on; a failure is logged, never thrown into the LiDAR loop. */
  function report(event) {
    Promise.resolve()
      .then(() => onGeofence(event))
      .catch(err => logger.warn(`[ROOM PEOPLE] ${event.kind} of ${event.tagId} not handled: ${err.message}`));
  }

  function send(wardId, w, people, at, force) {
    if (!force && at - w.lastBroadcast < BROADCAST_INTERVAL_MS) return;
    w.lastBroadcast = at;
    w.lastCount = people.length;
    broadcast({
      type: 'ROOM_PEOPLE',
      ward_id: wardId,
      at,
      people: people.map(p => ({ key: p.key, x: round2(p.x), y: round2(p.y), tag_id: p.tag_id || null }))
    });
  }

  function handleFrame({ deviceId, frame, at }) {
    if (!deviceId || !frame || !frame.distancesMm) return;
    const setup = setupOf(deviceId);
    if (!setup) {
      if (deviceWard.has(deviceId)) dropDevice(deviceId, at);
      return;
    }
    const before = deviceWard.get(deviceId);
    if ((before && before !== setup.ward_id) || (learnedAt.has(deviceId) && learnedAt.get(deviceId) !== setup.learned_at)) {
      dropDevice(deviceId, at);   // moved to another ward, or a new empty room: start afresh
    }
    if (!layouts.has(setup.ward_id)) {
      loadLayout(setup.ward_id);
      return;
    }
    const layout = layouts.get(setup.ward_id);
    if (!layout) return;
    deviceWard.set(deviceId, setup.ward_id);
    learnedAt.set(deviceId, setup.learned_at);

    const w = wardState(setup.ward_id);
    refreshAssignedBeds(Date.now());
    const out = w.people.turn({
      deviceId, distancesMm: frame.distancesMm, model: setup.model, pose: setup.pose,
      room: layout, beds: layout.beds, door: layout.door, t: at,
      wristbands: withBeds(setup.ward_id, getWardBluetooth(setup.ward_id), layout.beds)
    });
    for (const p of out.positions) {
      applyPosition(p.tagId, { x: p.x, y: p.y, wardId: setup.ward_id, key: p.key, held: p.held, inBed: p.in_bed }, at);
    }
    for (const tagId of out.ended) endPosition(tagId, at);
    const wardId = setup.ward_id;
    for (const e of out.exits) {
      const seconds = Math.round((at - e.lastSeenAt) / 1000);
      logger.info(`[ROOM PEOPLE] The patient of ${e.tagId} left ${wardId} through the door (last seen at ${round2(e.x)}, ${round2(e.y)}, ${seconds} s ago).`);
      report({ kind: 'LEFT_WARD', tagId: e.tagId, wardId, x: round2(e.x), y: round2(e.y), at, seconds, door: layout.door });
    }
    for (const e of out.atDoor) {
      const seconds = Math.round((at - e.since) / 1000);
      logger.info(`[ROOM PEOPLE] The patient of ${e.tagId} has been at the door of ${wardId} for ${seconds} s.`);
      report({ kind: 'AT_DOOR', tagId: e.tagId, wardId, x: round2(e.x), y: round2(e.y), at, seconds, door: layout.door });
    }
    for (const tagId of out.returns) logger.info(`[ROOM PEOPLE] The patient of ${tagId} came back into ${wardId} through the door.`);
    w.latest = { at, people: out.people };
    send(setup.ward_id, w, out.people, at, out.people.length !== w.lastCount);
  }

  return {
    start() {
      if (!stopListening) stopListening = onFrame(handleFrame);
    },

    stop() {
      if (stopListening) stopListening();
      stopListening = null;
    },

    /** The wards were edited: read their layouts again (beds, size) on the next turn. */
    reload() {
      layouts.clear();
    },

    /** The people the LiDARs of a ward follow now, with the wristband each is linked to. */
    peopleOfWard(wardId) {
      const w = wards.get(wardId);
      if (!w || !w.latest.at) return { ward_id: wardId, at: null, people: [] };
      return {
        ward_id: wardId,
        at: w.latest.at,
        people: w.latest.people.map(p => ({ key: p.key, x: round2(p.x), y: round2(p.y), tag_id: p.tag_id || null }))
      };
    }
  };
}

// The server's own instance
let serverInstance = null;
function instance() {
  if (!serverInstance) {
    const manager = require('./room_sensor_manager').instance();
    const roomSensorService = require('./room_sensor_service');
    const wardService = require('../ward_service');
    const ipsService = require('../ips_service');
    const { broadcastToClients } = require('../websocket_service');
    serverInstance = createPeopleService({
      setupOf: (deviceId) => manager.peopleSetup(deviceId),
      onFrame: (listener) => roomSensorService.onFrame(listener),
      getWardLayout: (wardId) => wardService.getWardConfig(wardId),
      getWardBluetooth: (wardId) => ipsService.getWardBluetoothPositions(wardId),
      getAssignedBeds: () => require('../binding_service').getAssignedBedsOfWristbands(),
      applyPosition: (tagId, pos, now) => ipsService.applyLidarPosition(tagId, pos, now),
      endPosition: (tagId, now) => ipsService.endLidarPosition(tagId, now),
      broadcast: broadcastToClients,
      onGeofence: (event) => require('../alerts/geofence_alerts').instance().raise(event)
    });
  }
  return serverInstance;
}

module.exports = { createPeopleService, instance, BROADCAST_INTERVAL_MS };
