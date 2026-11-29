// =============================================================================
// SHIRO Edge Server - Bluetooth calibration from LiDAR positions (final fixes, C2)
//
// KEY LOGIC: each anchor turns signal strength into distance with the path-loss model
//   RSSI = A - 10 * n * log10(d)
// A (the RSSI at 1 m) and n (how fast the signal fades) differ per board and per spot.
// While the LiDAR follows a wristband, its position is known to about 0.1 m, so the
// true distance d to every anchor is known too. Each (RSSI, d) pair is a point on the
// line y = A + slope * x with x = log10(d), y = RSSI, slope = -10 n. A least-squares
// line through an anchor's points gives its A and n. Guards: enough readings, distances
// spread enough to see the slope, and n kept in a physical range (1.5 to 5); when the
// slope cannot be trusted, n is fixed and only A is fitted.
//
// Plain functions: no database, no clock.
// =============================================================================

const DEFAULTS = {
  minCount: 40,        // readings per anchor
  minSpread: 0.12,     // spread (standard deviation) of log10(distance): about x1.3 in distance
  nMin: 1.5,
  nMax: 5.0,
  nFallback: 3.2,      // the server's default n
  aMin: -90,
  aMax: -30
};

const round = (v, d = 2) => Math.round(v * 10 ** d) / 10 ** d;

/**
 * @param {Array<{anchor_id: string, rssi: number, distance: number}>} pairs
 *   rssi: the filtered RSSI (dBm); distance: the true 3D distance (m)
 * @param {object} [options] overrides of DEFAULTS
 * @returns {Map<string, {A: number, n: number, count: number, rmsDb: number, nFitted: boolean}>}
 *   only anchors with enough good readings
 */
function fitPathLoss(pairs, options = {}) {
  const cfg = { ...DEFAULTS, ...options };
  const byAnchor = new Map();
  for (const p of pairs || []) {
    if (!p || !p.anchor_id || !Number.isFinite(p.rssi) || !Number.isFinite(p.distance) || p.distance < 0.2) continue;
    if (!byAnchor.has(p.anchor_id)) byAnchor.set(p.anchor_id, []);
    byAnchor.get(p.anchor_id).push({ x: Math.log10(p.distance), y: p.rssi });
  }
  const out = new Map();
  for (const [id, pts] of byAnchor) {
    if (pts.length < cfg.minCount) continue;
    const mx = pts.reduce((s, p) => s + p.x, 0) / pts.length;
    const my = pts.reduce((s, p) => s + p.y, 0) / pts.length;
    let sxx = 0, sxy = 0;
    for (const p of pts) { sxx += (p.x - mx) ** 2; sxy += (p.x - mx) * (p.y - my); }
    const spread = Math.sqrt(sxx / pts.length);
    let n = cfg.nFallback, nFitted = false;
    if (spread >= cfg.minSpread && sxx > 0) {
      const fitted = -(sxy / sxx) / 10;
      if (fitted >= cfg.nMin && fitted <= cfg.nMax) { n = fitted; nFitted = true; }
    }
    // With n chosen, A is the mean of RSSI + 10 n log10(d)
    const A = pts.reduce((s, p) => s + p.y + 10 * n * p.x, 0) / pts.length;
    if (A < cfg.aMin || A > cfg.aMax) continue;
    const rms = Math.sqrt(pts.reduce((s, p) => s + (p.y - (A - 10 * n * p.x)) ** 2, 0) / pts.length);
    out.set(id, { A: round(A, 1), n: round(n, 2), count: pts.length, rmsDb: round(rms, 1), nFitted });
  }
  return out;
}

module.exports = { fitPathLoss, DEFAULTS };
