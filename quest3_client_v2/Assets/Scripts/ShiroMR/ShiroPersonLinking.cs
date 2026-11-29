// =============================================================================
// Project SHIRO - Meta Quest 3 Mixed Reality Client
// Linking a patient's wristband to a person seen by the depth sensor (8D-4).
//
// Plain C# with no Unity dependency (tested in quest3_client/Tests~). One
// PersonLinker per patient panel. Each update it gets the person candidates of
// the person detector, the wristband's Bluetooth position (world metres, often
// 1-3 m off), the wristband's motion state when known, and the patient's
// recorded height when known. It decides where the panel belongs:
//
//   Linked        the panel follows that detected person (position from depth)
//   LinkedManual  the same, chosen by the clinician; kept until the person is lost
//   BleOnly       no suitable person: the panel uses the Bluetooth position
//   Unclear       two or more people fit about equally: no guess, the clinician
//                 can choose
//   LeftAtDoor    the linked person was lost in the door zone: assumed out of the
//                 ward; the panel stays at the door, and only a person coming back
//                 in at the door (or one chosen by hand) is linked
//
// Only a person within 0.5 m of the Bluetooth position (a circle 1 m across)
// can start a link: in a small ward, a wider circle would link the first person
// seen to any wristband. Once linked, the link holds for as long as the person
// is tracked, however far the Bluetooth position wanders (it can be metres off,
// e.g. near the door) and whoever else comes near it; only when the person is
// lost from view is the link decided again. A wrong link is corrected by
// choosing the person by hand.
// Every candidate gets a score from four factors:
//   - distance to the Bluetooth position (wide: Bluetooth is inaccurate),
//   - height compared with the patient's height (neutral when not recorded,
//     or when the measured height may be cut off at the top of the view;
//     a taller person is ruled out, a shorter one only scores lower, as the
//     patient may be sitting or bending),
//   - movement compared with the wristband's motion sensor (neutral when
//     unknown),
//   - a bonus for the person linked a moment ago (hysteresis).
// A link starts only when the best candidate is clearly ahead of the second,
// and ends only when the person is lost by the detector.
// The bed rule (patient in their own bed) is applied before this, by the panel.
//
// PersonPicker (below) finds the person the clinician aims at, for choosing
// a person by hand.
// =============================================================================
using System;
using System.Collections.Generic;
using ShiroMR.Detection;

namespace ShiroMR.Linking
{
    public enum WristMotion { Unknown, Still, Moving }

    public enum LinkState { BleOnly, Linked, LinkedManual, Unclear, LeftAtDoor }

    public sealed class LinkerSettings
    {
        public float BleSigma = 1.5f;          // m, spread of the Bluetooth position error
        public float LinkDistance = 0.5f;      // m from the Bluetooth position to start a link (1 m circle)
        public float UnseenBleDistance = 1.5f; // m: a linked person out of view for a moment takes the
                                               // Bluetooth position only when it is this near where last seen
        public float MinScore = 0.15f;         // a weaker best candidate is not linked
        public float ClearlyAhead = 1.5f;      // best / second needed to decide
        public float CurrentBonus = 1.5f;      // score bonus for the linked person (shown in the candidates)
        public float HeightTolerance = 0.08f;  // m: within this the height matches fully
        public float HeightSigma = 0.10f;      // m: fall-off beyond the tolerance
        public float ShorterFloor = 0.5f;      // factor never below this for a shorter person (sitting, bending)
        public float MovingSpeed = 0.15f;      // m/s: a person faster than this is moving
        public float MotionMismatch = 0.5f;    // factor when wristband and person disagree
        public float DoorReturnMargin = 0.5f;  // m around the door zone: a person there may be the patient coming back
    }

    public sealed class LinkCandidate
    {
        public int TrackId;
        public float Score;
        public float Distance;
        public float Height;
        public float HeightFactor;
        public float MotionFactor;
    }

    public sealed class PersonLinker
    {
        public readonly LinkerSettings Settings;

        public LinkState State { get; private set; } = LinkState.BleOnly;
        /// <summary>The linked person (track id), or -1.</summary>
        public int LinkedTrackId { get; private set; } = -1;
        /// <summary>Where the panel belongs (world x, z): the linked person, or the Bluetooth position.</summary>
        public float X { get; private set; }
        public float Z { get; private set; }
        public bool HasPosition { get; private set; }
        /// <summary>Measured height of the linked person (m), or 0 when not linked.</summary>
        public float LinkedHeight { get; private set; }
        /// <summary>Short reason for the clinician, e.g. "linked: 1.62 m, 0.8 m from the wristband".</summary>
        public string Reason { get; private set; } = "waiting for the wristband position";
        public IReadOnlyList<LinkCandidate> Candidates => _candidates;

        private readonly List<LinkCandidate> _candidates = new List<LinkCandidate>();
        private float _lastSeenX, _lastSeenZ;

        /// <summary>
        /// Final fixes 3: is this world point (x, z) in the ward's door zone, grown by the
        /// margin (m)? Null when the door is not known (no "left at the door" rule).
        /// </summary>
        public Func<float, float, float, bool> InDoorZone;

        public PersonLinker(LinkerSettings settings = null)
        {
            Settings = settings ?? new LinkerSettings();
        }

        /// <summary>The clinician chose this person; kept until the person is lost.</summary>
        public void ChooseManually(int trackId)
        {
            LinkedTrackId = trackId;
            State = LinkState.LinkedManual;
        }

        /// <summary>Back to automatic linking.</summary>
        public void Release()
        {
            LinkedTrackId = -1;
            State = LinkState.BleOnly;
        }

        /// <param name="tracks">The person detector's tracks (all kinds; only candidates are used).</param>
        /// <param name="hasBle">False while no Bluetooth position is known.</param>
        /// <param name="patientHeightM">The recorded height in metres, or 0 when not recorded.</param>
        public void Update(IReadOnlyList<Track> tracks, bool hasBle, float bleX, float bleZ,
                           WristMotion motion, float patientHeightM, float now)
        {
            var s = Settings;
            _candidates.Clear();
            Track linked = null;
            foreach (var t in tracks) if (t.Id == LinkedTrackId) linked = t;
            if (linked != null) { _lastSeenX = linked.LiveX; _lastSeenZ = linked.LiveZ; }

            // The linked person is gone (lost by the detector): the link ends
            string lostNote = null;
            if (LinkedTrackId >= 0 && linked == null)
            {
                string was = State == LinkState.LinkedManual ? "the chosen person" : "the linked person";
                LinkedTrackId = -1;
                State = LinkState.BleOnly;
                lostNote = $"{was} is out of view: Bluetooth position";
                // Final fixes 3: lost at the door: they went out. Not linked again to whoever is
                // near the Bluetooth position in the ward (it is metres off there); the panel
                // stays at the door until they come back in through it, or are chosen by hand
                if (InDoorZone != null && InDoorZone(_lastSeenX, _lastSeenZ, 0f))
                    State = LinkState.LeftAtDoor;
            }
            bool doorRule = State == LinkState.LeftAtDoor;

            foreach (var t in tracks)
            {
                if (t.Kind != TrackKind.PersonCandidate) continue;
                // Final fixes 2: a person not seen just now cannot start a link (it is not shown)
                if (!t.Fresh && t.Id != LinkedTrackId) continue;
                float d = hasBle ? Dist(t.LiveX, t.LiveZ, bleX, bleZ) : 0f;
                if (doorRule)
                {
                    // Gone out at the door: only a person coming back in at the door (the
                    // Bluetooth position is no help there)
                    if (!InDoorZone(t.LiveX, t.LiveZ, s.DoorReturnMargin)) continue;
                }
                else if (hasBle && d > s.LinkDistance && t.Id != LinkedTrackId) continue;
                var c = new LinkCandidate
                {
                    TrackId = t.Id,
                    Distance = d,
                    Height = t.Height,
                    HeightFactor = HeightFactor(t, patientHeightM),
                    MotionFactor = MotionFactor(t, motion),
                };
                float distFactor = hasBle && !doorRule ? (float)Math.Exp(-d * d / (2 * s.BleSigma * s.BleSigma)) : 1f;
                c.Score = distFactor * c.HeightFactor * c.MotionFactor * (t.Id == LinkedTrackId ? s.CurrentBonus : 1f);
                _candidates.Add(c);
            }
            _candidates.Sort((a, b) => b.Score.CompareTo(a.Score));

            // Final fixes 2: the linked person not seen for a moment (walked fast, hidden): the link
            // stays, so it goes on at once when the detector finds them again, but the panel does
            // not wait at the spot where they were last seen: it takes the wristband's position,
            // when that is near where they were seen (Bluetooth can be metres off, e.g. at the
            // door); otherwise it stays where they were seen last
            if (linked != null && !linked.Fresh && (State == LinkState.Linked || State == LinkState.LinkedManual))
            {
                if (hasBle && Dist(linked.LiveX, linked.LiveZ, bleX, bleZ) <= s.UnseenBleDistance)
                {
                    SetPosition(bleX, bleZ);
                    Reason = "out of view for a moment: wristband position";
                }
                else
                {
                    SetPosition(linked.LiveX, linked.LiveZ);
                    Reason = "out of view for a moment: where last seen";
                }
                LinkedHeight = linked.Height;
                return;
            }

            // A manual choice stays while the person is tracked
            if (State == LinkState.LinkedManual && linked != null)
            {
                SetPosition(linked.LiveX, linked.LiveZ);
                LinkedHeight = linked.Height;
                Reason = $"chosen by you: {linked.Height:0.00} m";
                return;
            }

            LinkCandidate best = _candidates.Count > 0 ? _candidates[0] : null;
            LinkCandidate second = _candidates.Count > 1 ? _candidates[1] : null;

            // Final fixes 3: an automatic link is kept while the person is tracked, however far
            // the Bluetooth position wanders (near the door it can be metres off) and whoever
            // else comes near it. It is decided again only when the person is lost from view.
            // A wrong link is corrected by choosing the person by hand.
            if (State == LinkState.Linked && linked != null)
            {
                LinkCandidate current = _candidates.Find(c => c.TrackId == LinkedTrackId);
                SetPosition(linked.LiveX, linked.LiveZ);
                LinkedHeight = linked.Height;
                Reason = LinkedReason(linked, current);
                return;
            }

            // Not linked: link when one candidate is clearly the best
            if (best != null && best.Score >= s.MinScore && (second == null || best.Score >= s.ClearlyAhead * second.Score))
            {
                LinkTo(best.TrackId, tracks);
                return;
            }

            if (doorRule)
            {
                // Assumed out of the ward: the panel stays where they were seen last, at the door
                LinkedHeight = 0f;
                SetPosition(_lastSeenX, _lastSeenZ);
                Reason = "last seen at the door: assumed out of the ward (🎯 Re-Attach if not)";
                return;
            }

            if (best != null && second != null && best.Score >= s.MinScore)
            {
                State = LinkState.Unclear;
                Reason = $"{_candidates.Count} people fit about equally: 🎯 Re-Attach to choose";
            }
            else
            {
                State = LinkState.BleOnly;
                Reason = lostNote ?? (!hasBle ? "no wristband position yet"
                       : _candidates.Count == 0 ? $"nobody within {s.LinkDistance:0.0} m of the wristband: Bluetooth position"
                       : best != null && patientHeightM > 0f && best.HeightFactor < 0.5f
                           ? $"the person near the wristband is {best.Height:0.00} m, taller than the patient ({patientHeightM:0.00} m): Bluetooth position"
                       : "no person fits well enough: Bluetooth position");
            }
            LinkedHeight = 0f;
            if (hasBle) SetPosition(bleX, bleZ);
            else HasPosition = false;
        }

        private void LinkTo(int trackId, IReadOnlyList<Track> tracks)
        {
            LinkedTrackId = trackId;
            State = LinkState.Linked;
            foreach (var t in tracks)
            {
                if (t.Id != trackId) continue;
                _lastSeenX = t.LiveX; _lastSeenZ = t.LiveZ;
                SetPosition(t.LiveX, t.LiveZ);
                LinkedHeight = t.Height;
                Reason = LinkedReason(t, _candidates.Find(c => c.TrackId == trackId));
            }
        }

        private static string LinkedReason(Track t, LinkCandidate c)
        {
            string dist = c != null ? $", {c.Distance:0.0} m from the wristband" : "";
            return $"linked: person {t.Height:0.00} m{dist}";
        }

        private float HeightFactor(Track t, float patientHeightM)
        {
            var s = Settings;
            if (patientHeightM <= 0f) return 1f;                // not recorded: neutral
            if (t.HeightMaybeCut) return t.Height <= patientHeightM + s.HeightTolerance ? 1f : 0.3f;
            bool shorter = t.Height < patientHeightM;
            float diff = Math.Abs(t.Height - patientHeightM) - s.HeightTolerance;
            if (diff <= 0f) return 1f;
            float f = (float)Math.Exp(-diff * diff / (2 * s.HeightSigma * s.HeightSigma));
            // Nobody stands taller than their recorded height, but a patient sitting in a chair,
            // bending, or with the top of the head measured low looks shorter: shorter only
            // lowers the score (the matching height still wins), taller rules the person out.
            return Math.Max(shorter ? s.ShorterFloor : 0.1f, f);
        }

        private float MotionFactor(Track t, WristMotion motion)
        {
            var s = Settings;
            if (motion == WristMotion.Unknown) return 1f;
            bool personMoving = t.Speed > s.MovingSpeed;
            bool wristMoving = motion == WristMotion.Moving;
            return personMoving == wristMoving ? 1f : s.MotionMismatch;
        }

        private void SetPosition(float x, float z)
        {
            X = x;
            Z = z;
            HasPosition = true;
        }

        private static float Dist(float ax, float az, float bx, float bz)
        {
            float dx = ax - bx, dz = az - bz;
            return (float)Math.Sqrt(dx * dx + dz * dz);
        }
    }

    /// <summary>
    /// Final fixes 3: the ward's door zone, as the edge server draws it (services/ips/zones.js):
    /// the door's width plus 0.1 m each side, 1 m deep into the room. Ward coordinates: x
    /// from the west wall (0..lengthX), y from the south wall (0..widthY); door.x is the
    /// door's start along its wall.
    /// </summary>
    public static class DoorZone
    {
        public const float Depth = 1.0f;
        public const float SideMargin = 0.1f;

        public static bool Contains(float lengthX, float widthY, string wall, float doorStart, float doorWidth,
                                    float x, float y, float margin = 0f)
        {
            float span = (doorWidth > 0f ? doorWidth : 0.9f) + 2 * SideMargin;
            float start = doorStart - SideMargin;
            string side = string.IsNullOrEmpty(wall) ? "SOUTH" : wall.ToUpperInvariant();   // as the room setup
            float x0, y0, w, l;
            switch (side)
            {
                case "NORTH": x0 = start; y0 = widthY - Depth; w = span; l = Depth; break;
                case "EAST": x0 = lengthX - Depth; y0 = start; w = Depth; l = span; break;
                case "WEST": x0 = 0f; y0 = start; w = Depth; l = span; break;
                case "SOUTH": x0 = start; y0 = 0f; w = span; l = Depth; break;
                default: return false;
            }
            // Outside the wall counts too (a person in the doorway, or just through it)
            float outside = 1.0f;
            switch (side)
            {
                case "NORTH": l += outside; break;
                case "EAST": w += outside; break;
                case "WEST": x0 -= outside; w += outside; break;
                case "SOUTH": y0 -= outside; l += outside; break;
            }
            return x >= x0 - margin && x <= x0 + w + margin && y >= y0 - margin && y <= y0 + l + margin;
        }
    }

    /// <summary>
    /// The detected person a pointing ray aims at, for choosing a person by hand. Each
    /// person-sized object (a person candidate, or a still one: a patient who has not moved
    /// since the headset came on is still a person) is a vertical line from the floor to its
    /// height; the ray picks the one it passes closest to, within MaxMiss.
    /// </summary>
    public static class PersonPicker
    {
        public const float MaxMiss = 0.35f; // m: about a body's half-width plus the aim's wobble

        /// <returns>The track id, or -1 when the ray passes no person within MaxMiss.</returns>
        public static int Pick(IReadOnlyList<Track> tracks, float floorY,
                               float ox, float oy, float oz, float dx, float dy, float dz,
                               float maxMiss = MaxMiss)
        {
            float len = (float)Math.Sqrt(dx * dx + dy * dy + dz * dz);
            if (len < 1e-6f) return -1;
            dx /= len; dy /= len; dz /= len;
            float h2 = dx * dx + dz * dz;

            int best = -1;
            float bestMiss = maxMiss;
            foreach (var t in tracks)
            {
                if (t.Kind == TrackKind.NotPerson || !t.Fresh) continue;   // not seen just now: not shown either
                float miss;
                if (h2 < 1e-4f)
                {
                    // Pointing straight down (or up): the horizontal distance only
                    float ex = ox - t.LiveX, ez = oz - t.LiveZ;
                    miss = (float)Math.Sqrt(ex * ex + ez * ez);
                }
                else
                {
                    // Where the ray passes closest to the person's vertical line
                    float s = ((t.LiveX - ox) * dx + (t.LiveZ - oz) * dz) / h2;
                    if (s <= 0f) continue;                      // behind the wearer
                    float px = ox + dx * s - t.LiveX, pz = oz + dz * s - t.LiveZ;
                    float y = oy + dy * s;
                    float top = floorY + t.Height + 0.1f;      // a little above the head
                    float above = y > top ? y - top : y < floorY ? floorY - y : 0f;
                    miss = (float)Math.Sqrt(px * px + pz * pz + above * above);
                }
                if (miss < bestMiss)
                {
                    bestMiss = miss;
                    best = t.Id;
                }
            }
            return best;
        }
    }
}
