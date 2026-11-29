// =============================================================================
// SHIRO Edge Server - Which person the LiDAR sees wears which wristband
// (Phase 10, step 5b)
//
// The LiDAR knows where people are, to a few centimetres, but not who they are.
// Bluetooth knows whose wristband it is, but only roughly where (about 1 m off
// on average in WARD-005). One linker per ward joins the two, by position only:
// the wristband's motion state is not used (not reliable enough, user decision
// of 21 Nov 2026).
//
//   Link     A wristband whose Bluetooth position (the unsmoothed estimate,
//            averaged over the last 5 s) has one person within 2 m, or one
//            clearly nearer than any other (at most 0.6 of the next distance),
//            for 1 s, is linked to that person. A person carries one wristband.
//   Keep     The link holds while the LiDAR follows the person. The LiDAR comes
//            first (final fixes 2, 29 Nov 2026): Bluetooth ends a link only when
//            it stays more than 2.5 m away for 5 s AND someone else (not linked)
//            is within 2 m of it, whom the wristband may be on. With nobody
//            there, the wristband lies somewhere (a table) and the link stays.
//   Hold     When the LiDAR loses the linked person, the last position is kept.
//            The LiDAR sees everyone in the ward who is not lying down, so a
//            patient it lost is still in the ward, unless lost at the door:
//            - near a bed (0.6 m around it): held as lying in bed, whatever
//              Bluetooth says (a body on the wristband moves its estimate)
//            - elsewhere: held as well, with no time limit (sitting still where
//              the LiDAR missed them, someone in front of them, or they fell)
//            Only someone who appears after the patient was last seen can be the
//            patient again; someone already in the room, such as a nurse at the
//            bedside, is not.
//            - Held in bed: a person first seen at that bed (0.8 m around it), or
//              within 0.8 m of the held position, is the patient getting up,
//              wherever on the bed they lay and on whichever side they get out.
//              A visitor who walks up to the bed was first seen where they came
//              into view, not at the bed. Bluetooth plays no part.
//            - Held elsewhere: a person within 0.8 m of the held position; or,
//              when Bluetooth is more than 2 m from the held position, a new
//              person clearly nearest to it (the patient walked on, unseen); or
//              a new person alone at the bed of the patient for 3 s.
//            A wristband not heard (out of range, blocked) keeps its link or
//            hold for up to 30 min: the LiDAR position is still the best there is.
//            Held in bed (user decision, 29 Nov 2026): no time limit and no
//            Bluetooth position; it ends only when someone gets up from that bed
//            (above), or when the wristband is silent for 60 s (switched off).
//            A wristband under the body still gets a packet through now and
//            then, and each one starts the 60 s again.
//   Left     Lost in the door zone (zones.js) and not seen again for 10 s, or
//            Bluetooth more than 2 m from there for 5 s, or the wristband no
//            longer heard: the patient left the ward (an exit; the
//            "left the ward" alert). The door zone comes before a bed. After
//            that the wristband is linked only to a person who comes in
//            through the door (first seen within 1 m of the door zone, after
//            the patient was last seen), not to someone who was already in the room.
//            Such a link is a guess ("uncertain"): the patient may have left
//            without the wristband and this is a nurse or a visitor.
//   Bed      (final fixes, 29 Nov 2026) The patient is mostly at their own bed.
//            - Claim: a wristband with neither link nor hold for 10 s, and one
//              person only, not linked to another wristband, within 0.5 m of
//              the bed of its patient for 3 s: that person is the patient,
//              wherever the Bluetooth position is (the wristband may lie on a
//              table) and also after an exit. Someone else at the bed with the
//              patient may be taken instead: acceptable, the patient is not
//              alone then, and the headset can pick the right person.
//            - Takeover: an uncertain link moves to another person who stays at
//              the patient's bed for 10 s while the linked person is not there
//              (the nurse who came in is let go when the patient sits down on
//              their bed). A link made in any other way is never taken over.
//            The LiDAR does not see a person lying flat (below its scan), only
//            one sitting or standing at the bed.
//   Nothing  Otherwise the wristband keeps its Bluetooth position, and the
//            people the LiDAR sees are shown without a name.
//
// Plain functions: no database, no clock (times passed in, milliseconds).
// =============================================================================
const { bedFootprint } = require('../ips/zones');

const DEFAULTS = Object.freeze({
  bleWindowMs: 5000,       // Bluetooth positions averaged over this time
  bleFreshMs: 3500,        // a wristband not heard for longer takes no part
  minBleSamples: 3,        // fewer positions in the window: too noisy to link
  linkGateM: 2.0,          // a person farther than this from the Bluetooth position is not considered
  ambiguityRatio: 0.6,     // with several people, the nearest must be at most this share of the next distance
  linkSettleMs: 1000,      // the same choice for this long before a link is made
  unlinkM: 2.5,            // Bluetooth this far from the linked person ...
  unlinkMs: 5000,          // ... for this long ends the link
  bedMarginM: 0.6,         // lost this close to a bed: held as lying in bed
  bedsideM: 0.8,           // held in bed: a new person first seen this close to that bed got up from it
  lostHoldMs: 10000,       // lost in the door zone: held this long, then the patient left
  reacquireM: 0.8,         // held: a new person (first seen) this close to the held position is the same person
  leaveM: 2.0,             // Bluetooth this far from a held position: at the door, for leaveMs, the patient
  leaveMs: 5000,           // left; elsewhere, a new person near Bluetooth may be them
  unheardKeepMs: 1800000,  // a wristband not heard keeps its link or hold this long (30 min) ...
  bedOffMs: 60000,         // ... held in bed: silent this long, the wristband was switched off
  doorReturnM: 1.0,        // after an exit: a new person first seen this close to the door zone came back in
  bedClaimAfterMs: 10000,  // a wristband without link or hold this long ...
  bedClaimMs: 3000,        // ... and one person at its patient's bed this long: linked
  bedClaimM: 0.5,          // at the bed: within this of its footprint
  bedTakeoverMs: 10000     // an uncertain link: another person at the bed this long takes it over
});

const dist = (a, b) => Math.hypot(a.x - b.x, a.y - b.y);

const inFootprint = (f, x, y, margin) =>
  x >= f.x - margin && x <= f.x + f.w + margin && y >= f.y - margin && y <= f.y + f.l + margin;

/** The footprint of the bed at (x, y), within margin of it, or null. */
function bedAt(beds, x, y, margin) {
  for (const bed of beds) {
    const f = bedFootprint(bed);
    if (inFootprint(f, x, y, margin)) return f;
  }
  return null;
}

function nearBed(beds, x, y, margin) {
  return bedAt(beds, x, y, margin) !== null;
}

/** Inside the door zone {x, y, w, l} (zones.js), widened by margin; false without a door. */
function inDoorZone(door, x, y, margin = 0) {
  return !!door && inFootprint(door, x, y, margin);
}

/**
 * @param {object} [options] overrides of DEFAULTS
 */
function createLidarLinker(options = {}) {
  const o = { ...DEFAULTS, ...options };
  const ble = new Map();      // tagId -> [{ at, x, y }]
  const links = new Map();    // tagId -> { key, x, y, since, farSince }
  const holds = new Map();    // tagId -> { x, y, since, inBed, bed, farSince, key, lastSeenAt }
  const pending = new Map();  // tagId -> { key, since }
  const exited = new Map();   // tagId -> { at, x, y, lastSeenAt }: left through the door, not back yet
  const unlinkedSince = new Map();   // tagId -> since when it has neither link nor hold
  const bedPending = new Map();      // tagId -> { key, since }: the one person at its bed, since
  const takeoverPending = new Map(); // tagId -> { key, since }: another person at its bed, uncertain link
  const unheard = new Map();         // tagId -> since when it has not been heard (link or hold kept)

  function bleAverage(tagId) {
    const list = ble.get(tagId);
    if (!list || list.length < o.minBleSamples) return null;
    return {
      x: list.reduce((s, p) => s + p.x, 0) / list.length,
      y: list.reduce((s, p) => s + p.y, 0) / list.length,
      samples: list.length
    };
  }

  function forget(tagId) {
    links.delete(tagId);
    holds.delete(tagId);
    pending.delete(tagId);
    ble.delete(tagId);
    unlinkedSince.delete(tagId);
    bedPending.delete(tagId);
    takeoverPending.delete(tagId);
    unheard.delete(tagId);
  }

  /** At the bed: within bedClaimM of its footprint. */
  const atBed = (bed, p) => !!bed && inFootprint(bedFootprint(bed), p.x, p.y, o.bedClaimM);

  /** Same person as before for long enough (pend: Map tagId -> {key, since}). */
  function steady(pend, tagId, key, t, ms) {
    const was = pend.get(tagId);
    if (!was || was.key !== key) {
      pend.set(tagId, { key, since: t });
      return ms <= 0;
    }
    return t - was.since >= ms;
  }

  return {
    /**
     * One step, after a LiDAR turn.
     * @param {object} input
     * @param {number} input.t
     * @param {Array<{key: string, x: number, y: number, first_at?: number, first_x?: number, first_y?: number, last_at?: number}>} input.people
     *        confirmed people of the ward's LiDARs; first_at / first_x / first_y: when and where first seen
     *        (without first_x / first_y, the present position counts as where they were first seen); last_at: last seen
     * @param {Array<{tagId: string, x: number, y: number, at: number, bed?: object}>} input.wristbands
     *        each wristband in the ward with its newest unsmoothed Bluetooth position and when it was worked out;
     *        bed: the bed of its patient (x, y, width, length, rotation_deg), when the patient has one in this ward
     * @param {Array<object>} [input.beds]  the ward's beds (x, y, width, length, rotation_deg)
     * @param {{x, y, w, l}|null} [input.door]  the ward's door zone (zones.js); without it nobody leaves
     * @returns {{positions: Array<{tagId, x, y, key, held, in_bed, reason}>, ended: string[],
     *            exits: Array<{tagId, x, y, lastSeenAt}>, returns: string[]}}
     *          positions: the wristbands that have a LiDAR position now; ended: those that lost it in this step;
     *          exits: patients who left through the door in this step (x, y: where last seen);
     *          returns: patients who came back in through the door in this step
     */
    update({ t, people, wristbands, beds = [], door = null }) {
      const ended = [];
      const exits = [];
      const returns = [];
      const present = new Set();
      const byKey = new Map(people.map(p => [p.key, p]));
      const bedOf = new Map(wristbands.filter(w => w.bed).map(w => [w.tagId, w.bed]));

      // A held position that ends in the door zone: the patient left the ward
      const endHold = (tagId, hold) => {
        if (!inDoorZone(door, hold.x, hold.y)) return;
        exited.set(tagId, { at: t, x: hold.x, y: hold.y, lastSeenAt: hold.lastSeenAt });
        exits.push({ tagId, x: hold.x, y: hold.y, lastSeenAt: hold.lastSeenAt });
      };

      // Bluetooth positions of the wristbands in the ward
      for (const w of wristbands) {
        if (!Number.isFinite(w.x) || !Number.isFinite(w.y) || t - w.at > o.bleFreshMs) continue;
        present.add(w.tagId);
        let list = ble.get(w.tagId);
        if (!list) ble.set(w.tagId, (list = []));
        if (!list.length || w.at > list[list.length - 1].at) list.push({ at: w.at, x: w.x, y: w.y });
        while (list.length && t - list[0].at > o.bleWindowMs) list.shift();
      }
      // Wristbands not heard (blocked by the body, out of range, switched off): the LiDAR
      // position is still the best there is, so a link or hold is kept, up to unheardKeepMs;
      // held in bed, up to bedOffMs of silence (switched off). A hold in the door zone ends
      // at once: the wristband left the ward.
      for (const tagId of new Set([...links.keys(), ...holds.keys(), ...pending.keys(), ...ble.keys()])) {
        if (present.has(tagId)) {
          unheard.delete(tagId);
          continue;
        }
        ble.delete(tagId);
        pending.delete(tagId);
        const hold = holds.get(tagId);
        if (!links.has(tagId) && !hold) {
          forget(tagId);
          continue;
        }
        if (!unheard.has(tagId)) unheard.set(tagId, t);
        const keepMs = hold && hold.inBed ? o.bedOffMs : o.unheardKeepMs;
        if ((hold && inDoorZone(door, hold.x, hold.y)) || t - unheard.get(tagId) >= keepMs) {
          ended.push(tagId);
          if (hold) endHold(tagId, hold);
          forget(tagId);
        }
      }

      // Links: follow the person, or hold when the LiDAR lost them
      const linkedKeys = new Set([...links.values()].map(l => l.key));
      // Someone not linked within reach of the Bluetooth position: the wristband may be on them
      const someoneAt = (avg) => people.some(q => !linkedKeys.has(q.key) && dist(q, avg) <= o.linkGateM);
      for (const [tagId, link] of [...links]) {
        const avg = bleAverage(tagId);
        const p = byKey.get(link.key);
        if (p) {
          link.x = p.x;
          link.y = p.y;
          link.lastSeenAt = Number.isFinite(p.last_at) ? p.last_at : t;
          if (avg && dist(avg, p) > o.unlinkM && someoneAt(avg)) {
            if (link.farSince === null) link.farSince = t;
            if (t - link.farSince >= o.unlinkMs) {
              links.delete(tagId);
              ended.push(tagId);
            }
          } else {
            link.farSince = null;
          }
        } else {
          links.delete(tagId);
          // Lost in the door zone: leaving, not lying down, even next to a bed
          const bed = inDoorZone(door, link.x, link.y) ? null : bedAt(beds, link.x, link.y, o.bedMarginM);
          holds.set(tagId, {
            x: link.x, y: link.y, since: t, farSince: null, key: link.key,
            lastSeenAt: link.lastSeenAt, inBed: bed !== null, bed, uncertain: !!link.uncertain
          });
        }
      }

      const taken = new Set([...links.values()].map(l => l.key));

      // Bed takeover: an uncertain link moves to the one other person at the patient's bed
      for (const [tagId, link] of links) {
        const bed = bedOf.get(tagId);
        const linked = byKey.get(link.key);
        if (!link.uncertain || !bed || !linked || atBed(bed, linked)) {
          takeoverPending.delete(tagId);
          continue;
        }
        const there = people.filter(p => !taken.has(p.key) && atBed(bed, p));
        if (there.length !== 1) {
          takeoverPending.delete(tagId);
          continue;
        }
        if (!steady(takeoverPending, tagId, there[0].key, t, o.bedTakeoverMs)) continue;
        takeoverPending.delete(tagId);
        taken.delete(link.key);
        links.set(tagId, { key: there[0].key, x: there[0].x, y: there[0].y, since: t, farSince: null, lastSeenAt: t, uncertain: false });
        taken.add(there[0].key);
      }

      // Held positions: the same person again, Bluetooth left, or time is up
      for (const [tagId, hold] of [...holds]) {
        let again = null;
        for (const p of people) {
          if (taken.has(p.key)) continue;
          // Only someone who appeared after the patient was last seen
          if (Number.isFinite(p.first_at) && p.first_at < hold.lastSeenAt) continue;
          const d = dist(p, hold);
          if (hold.bed) {
            // Held in bed: someone first seen at that bed got up from it
            const fx = Number.isFinite(p.first_x) ? p.first_x : p.x;
            const fy = Number.isFinite(p.first_y) ? p.first_y : p.y;
            if (!inFootprint(hold.bed, fx, fy, o.bedsideM) && Math.hypot(fx - hold.x, fy - hold.y) > o.reacquireM) continue;
          } else if (d > o.reacquireM) {
            continue;
          }
          if (!again || d < again.d) again = { p, d };
        }
        if (again) {
          holds.delete(tagId);
          links.set(tagId, { key: again.p.key, x: again.p.x, y: again.p.y, since: t, farSince: null, lastSeenAt: t, uncertain: hold.uncertain });
          taken.add(again.p.key);
          continue;
        }
        // In bed or elsewhere in the room: held until seen again (or relinked below)
        if (!inDoorZone(door, hold.x, hold.y)) continue;
        const avg = bleAverage(tagId);
        if (avg && dist(avg, hold) > o.leaveM) {
          if (hold.farSince === null) hold.farSince = t;
        } else {
          hold.farSince = null;
        }
        const left = hold.farSince !== null && t - hold.farSince >= o.leaveMs;
        const expired = t - hold.since >= o.lostHoldMs;
        if (left || expired) {
          holds.delete(tagId);
          ended.push(tagId);
          endHold(tagId, hold);
        }
      }

      // New links: wristbands without a link, nearest choice first. A wristband held away
      // from a bed takes part when Bluetooth has moved away from the held position (the
      // patient walked on, unseen), and only for a person who appeared since. Held in bed:
      // never by Bluetooth.
      const choices = [];
      for (const tagId of present) {
        if (links.has(tagId)) continue;
        const hold = holds.get(tagId);
        if (hold && hold.inBed) continue;
        const avg = bleAverage(tagId);
        if (!avg) continue;
        if (hold && dist(avg, hold) <= o.leaveM) continue;
        // Left through the door: only someone who came in through it since
        const out = exited.get(tagId);
        const cameIn = (p) => {
          if (hold) return Number.isFinite(p.first_at) && p.first_at >= hold.lastSeenAt;
          if (!out) return true;
          const since = Number.isFinite(out.lastSeenAt) ? out.lastSeenAt : out.at;
          if (!Number.isFinite(p.first_at) || p.first_at < since) return false;
          const fx = Number.isFinite(p.first_x) ? p.first_x : p.x;
          const fy = Number.isFinite(p.first_y) ? p.first_y : p.y;
          return inDoorZone(door, fx, fy, o.doorReturnM);
        };
        const near = people
          .filter(p => !taken.has(p.key) && cameIn(p))
          .map(p => ({ p, d: dist(p, avg) }))
          .filter(c => c.d <= o.linkGateM)
          .sort((a, b) => a.d - b.d);
        if (!near.length) {
          pending.delete(tagId);
          continue;
        }
        const clear = near.length === 1 || near[0].d <= o.ambiguityRatio * near[1].d;
        choices.push({ tagId, best: clear ? near[0] : null, uncertain: !!out });
      }
      choices.sort((a, b) => (a.best ? a.best.d : Infinity) - (b.best ? b.best.d : Infinity));
      for (const { tagId, best, uncertain } of choices) {
        if (!best || taken.has(best.p.key)) {
          pending.delete(tagId);
          continue;
        }
        const pend = pending.get(tagId);
        if (!pend || pend.key !== best.p.key) {
          pending.set(tagId, { key: best.p.key, since: t });
          if (o.linkSettleMs > 0) continue;
        } else if (t - pend.since < o.linkSettleMs) {
          continue;
        }
        pending.delete(tagId);
        holds.delete(tagId);
        links.set(tagId, { key: best.p.key, x: best.p.x, y: best.p.y, since: t, farSince: null, lastSeenAt: t, uncertain });
        taken.add(best.p.key);
        if (exited.delete(tagId)) returns.push(tagId);
      }

      // Bed claim: a wristband without link or hold for a while, one person at its patient's bed;
      // or held away from a bed, and one person who appeared since at its patient's bed
      for (const tagId of present) {
        const hold = holds.get(tagId);
        if (links.has(tagId) || (hold && hold.inBed)) {
          unlinkedSince.delete(tagId);
          bedPending.delete(tagId);
          continue;
        }
        if (hold) unlinkedSince.delete(tagId);
        else if (!unlinkedSince.has(tagId)) unlinkedSince.set(tagId, t);
        const bed = bedOf.get(tagId);
        const there = bed
          ? people.filter(p => !taken.has(p.key) && atBed(bed, p) &&
              (!hold || (Number.isFinite(p.first_at) && p.first_at >= hold.lastSeenAt)))
          : [];
        if (there.length !== 1) {
          bedPending.delete(tagId);
          continue;
        }
        if (!steady(bedPending, tagId, there[0].key, t, o.bedClaimMs)) continue;
        if (!hold && t - unlinkedSince.get(tagId) < o.bedClaimAfterMs) continue;
        bedPending.delete(tagId);
        unlinkedSince.delete(tagId);
        holds.delete(tagId);
        links.set(tagId, { key: there[0].key, x: there[0].x, y: there[0].y, since: t, farSince: null, lastSeenAt: t, uncertain: false });
        taken.add(there[0].key);
        exited.delete(tagId);   // back in the ward, at their bed
      }

      const positions = [];
      for (const [tagId, l] of links) positions.push({ tagId, x: l.x, y: l.y, key: l.key, held: false, in_bed: false, reason: 'seen' });
      for (const [tagId, h] of holds) {
        positions.push({ tagId, x: h.x, y: h.y, key: h.key, held: true, in_bed: h.inBed, reason: h.inBed ? 'in bed' : 'lost' });
      }
      return { positions, ended, exits, returns };
    },

    /** When this wristband's patient left through the door and has not come back in (ms), or null. */
    leftAt(tagId) {
      const e = exited.get(tagId);
      return e ? e.at : null;
    },

    /** Whether the wristband's link is a guess (made after an exit, by the door). */
    isUncertain(tagId) {
      const l = links.get(tagId);
      return !!(l && l.uncertain);
    },

    /** The person a wristband is linked to (key), or null. */
    linkOf(tagId) {
      const l = links.get(tagId);
      return l ? l.key : null;
    },

    /** Forgets everything (LiDAR moved or relearned, ward changed). Returns the wristbands that had a position. */
    clear() {
      const had = [...new Set([...links.keys(), ...holds.keys()])];
      links.clear();
      holds.clear();
      pending.clear();
      ble.clear();
      exited.clear();
      unlinkedSince.clear();
      bedPending.clear();
      takeoverPending.clear();
      unheard.clear();
      return had;
    }
  };
}

module.exports = { DEFAULTS, createLidarLinker, nearBed, bedAt, inDoorZone };
