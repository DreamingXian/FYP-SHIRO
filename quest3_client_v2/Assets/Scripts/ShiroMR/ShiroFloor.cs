// =============================================================================
// Project SHIRO - Meta Quest 3 Mixed Reality Client
// The real floor height, measured by the depth sensor (final fixes, floor).
//
// The headset's own floor level (y = 0 in the tracking space) is set in its
// boundary setup and can be wrong: in one test room it was 0.24 m above the
// real floor. Everything that stands on the floor (the pointer's dot, the ward
// alignment, the ward's holograms) then floated. This class keeps the floor the
// depth sensor actually sees, from two sources:
//   - the depth test / person detection sweep (ShiroDepthProbe, many points,
//     the median of several measurements);
//   - while the room is being set up, the pointer's own depth hits on flat,
//     upward-facing surfaces (the lowest layer of them, so a bed top seen at the
//     same time is not taken for the floor).
// It is forgotten when the tracking space may have shifted (headset taken off
// and put on, tracking lost, recentred), and measured again.
// =============================================================================
using System.Collections.Generic;
using UnityEngine;

namespace ShiroMR
{
    public static class ShiroFloor
    {
        /// <summary>How far the measured floor may be from the headset's floor level (m).</summary>
        public const float MaxFromHeadsetFloor = 0.5f;

        private const int PointerSamples = 40;        // pointer hits kept
        private const float PointerSampleLife = 30f;  // s
        private const int PointerMinLayer = 6;        // hits needed in the floor layer
        private const float PointerLayer = 0.03f;     // m: half the thickness of a layer

        /// <summary>The real floor (world y) the depth sensor saw, or null while it has not been seen.</summary>
        public static float? Measured { get; private set; }
        /// <summary>Where the measurement came from ("depth sweep", "pointer"), for the status lines.</summary>
        public static string Source { get; private set; } = "";

        private static readonly List<Vector2> _pointerHits = new List<Vector2>(PointerSamples); // (y, time)
        private static readonly List<float> _ys = new List<float>(PointerSamples);
        private static float _lastPointerHit = -1f;

        /// <summary>
        /// Nothing is measured while the headset is off the head or has lost tracking: lying on a
        /// desk it sees the desk, and its tracking (and the anchors) may wander. Set by ShiroDepthProbe.
        /// </summary>
        public static bool Paused { get; set; }

        private const float RiseTolerance = 0.03f;   // m: a measurement this much higher still counts

        /// <summary>The depth sweep measured the floor (ShiroDepthProbe, FloorEstimator).</summary>
        public static void ReportSweep(float y)
        {
            if (Paused || !Plausible(y)) return;
            // The floor does not rise until it is measured afresh (Forget): a higher layer is a bed,
            // a table or a low shelf seen without the floor. Seen with Link on 28 Nov: the
            // detector's floor jumped between the real floor and a layer 0.26 m higher, which
            // moved the ward up and down.
            if (Source == "depth sweep" && Measured.HasValue && y > Measured.Value + RiseTolerance) return;
            Measured = y;
            Source = "depth sweep";
        }

        /// <summary>
        /// A depth hit of the pointer while the room is being set up. Only flat surfaces facing
        /// up count; the floor is the lowest layer that holds enough of them.
        /// </summary>
        public static void AddPointerHit(Vector3 point, Vector3 normal)
        {
            if (Paused || normal.y < 0.85f || !Plausible(point.y)) return;
            if (Source == "depth sweep") return;           // the sweep (many more points) is better
            float now = Time.realtimeSinceStartup;
            if (now - _lastPointerHit < 0.1f) return;       // ten a second: spread over the aiming
            _lastPointerHit = now;
            _pointerHits.Add(new Vector2(point.y, now));
            if (_pointerHits.Count > PointerSamples) _pointerHits.RemoveAt(0);
            _pointerHits.RemoveAll(h => now - h.y > PointerSampleLife); // older than 30 s

            _ys.Clear();
            foreach (var h in _pointerHits) _ys.Add(h.x);
            if (_ys.Count < PointerMinLayer) return;
            _ys.Sort();
            // The lowest y with at least PointerMinLayer hits within ±PointerLayer of it
            for (int i = 0; i + PointerMinLayer - 1 < _ys.Count; i++)
            {
                if (_ys[i + PointerMinLayer - 1] - _ys[i] > 2f * PointerLayer) continue;
                int n = 0;
                float sum = 0f;
                for (int j = i; j < _ys.Count && _ys[j] - _ys[i] <= 2f * PointerLayer; j++) { sum += _ys[j]; n++; }
                Measured = sum / n;
                Source = "pointer";
                return;
            }
        }

        /// <summary>The tracking space may have shifted: the floor is measured again.</summary>
        public static void Forget()
        {
            Measured = null;
            Source = "";
            _pointerHits.Clear();
        }

        private static bool Plausible(float y)
        {
            return Mathf.Abs(y - ShiroVRPointer.GetHeadsetFloorHeight()) <= MaxFromHeadsetFloor;
        }
    }
}
