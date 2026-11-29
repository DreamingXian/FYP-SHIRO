// Automated tests of the wristband-to-person linking (ShiroPersonLinking.cs).
// Tracks are made directly (as the person detector would report them).
using System;
using System.Collections.Generic;
using ShiroMR.Detection;
using ShiroMR.Linking;

internal static class LinkingTests
{
    public static void RunAll(Action<string, Action> run)
    {
        run("linking: one person near the wristband is linked; the panel uses the person's position", OnePerson);
        run("linking: only a person within 0.5 m of the wristband is linked (not 0.6 m, not 1.5 m)", HalfMetreCircle);
        run("linking: a wandering Bluetooth position (up to 1.2 m off) keeps the link for 60 s", WanderingBle);
        run("linking (final fixes 3): the Bluetooth position 4.5 m away for 60 s keeps the link; only losing the person ends it", FarBleKeeps);
        run("linking (final fixes 3): patient at the door, Bluetooth next to another person: the patient keeps the link until lost", DoorBleNearOther);
        run("door zone (final fixes 3): the server's box (door + 0.1 m each side, 1 m deep), each wall", DoorZoneBox);
        run("linking (final fixes 3): lost at the door: assumed out, not linked to a person at the wristband in the ward; linked when back in at the door", LostAtDoorLeft);
        run("linking (final fixes 3): lost in the room (not at the door): decided again from the wristband as before", LostInRoomRelinks);
        run("linking (final fixes 3): left at the door: choosing by hand and Automatic still work", LeftAtDoorChooseAndRelease);
        run("linking: a still object (never moved) is not linked", StillObjectNotLinked);
        run("linking: two similar people at the same distance: unclear, no guess", TwoSimilarUnclear);
        run("linking: the recorded height picks the right one of two people", HeightDecides);
        run("linking: the wristband's motion picks the moving one of two people", MotionDecides);
        run("linking (final fixes 3): a better-fitting person does not take over while the linked one is in view", Hysteresis);
        run("linking: a person chosen by hand is kept even far from the wristband, until lost", ManualChoice);
        run("linking: the linked person lost: back to the Bluetooth position", LinkedLost);
        run("linking (final fixes 2): the linked person unseen for a moment: the link stays, the panel takes the wristband position, then the person's again", LinkedUnseenForAMoment);
        run("linking (final fixes 2): a person not seen just now does not start a link", UnseenDoesNotLink);
        run("linking: a height cut off at the top of the view is not held against the person", CutHeightNeutral);
        run("linking: a shorter person alone at the wristband (1.25 m, patient 1.65 m: sitting) is linked", ShorterAloneLinks);
        run("linking: a shorter person still loses to one of the recorded height", MatchingBeatsShorter);
        run("linking: a taller person (1.95 m, patient 1.65 m) is not linked, and the reason says so", TallerNotLinked);
        run("choosing by hand: the ray picks the person it points at; nobody when it misses or points away", PickerAims);
        run("choosing by hand: a person 4 m away is picked, and kept as chosen whatever the wristband says", PickerThenManual);
    }

    private static Track Person(int id, float x, float z, float h = 1.65f, float speed = 0f, TrackKind kind = TrackKind.PersonCandidate) =>
        new Track { Id = id, X = x, Z = z, LiveX = x, LiveZ = z, Height = h, Speed = speed, Kind = kind };

    private static List<Track> L(params Track[] t) => new List<Track>(t);

    private static void LinkedUnseenForAMoment()
    {
        var l = new PersonLinker();
        var p = Person(1, 0.5f, 3f);
        l.Update(L(p), true, 0.7f, 3.2f, WristMotion.Unknown, 0f, 0f);
        Equal(LinkState.Linked, l.State, "linked");
        p.Fresh = false;                       // not seen for more than 0.5 s
        l.Update(L(p), true, 1.4f, 3.1f, WristMotion.Unknown, 0f, 0.6f);
        Equal(LinkState.Linked, l.State, "still linked while unseen");
        Equal(1, l.LinkedTrackId, "the same person");
        Near(1.4f, l.X, 0.001f, "panel at the wristband position meanwhile");
        p.Fresh = true; p.LiveX = 1.6f; p.LiveZ = 3.0f;   // found again farther on
        l.Update(L(p), true, 1.4f, 3.1f, WristMotion.Unknown, 0f, 0.8f);
        Equal(LinkState.Linked, l.State, "linked again at once");
        Near(1.6f, l.X, 0.001f, "panel at the person again");
    }

    private static void UnseenDoesNotLink()
    {
        var l = new PersonLinker();
        var p = Person(1, 0.5f, 3f);
        p.Fresh = false;
        l.Update(L(p), true, 0.6f, 3.1f, WristMotion.Unknown, 0f, 0f);
        Equal(LinkState.BleOnly, l.State, "not linked while unseen");
        p.Fresh = true;
        l.Update(L(p), true, 0.6f, 3.1f, WristMotion.Unknown, 0f, 0.2f);
        Equal(LinkState.Linked, l.State, "linked once seen");
    }

    private static void OnePerson()
    {
        var l = new PersonLinker();
        var p = Person(1, 0.5f, 3f);
        l.Update(L(p), true, 0.8f, 3.3f, WristMotion.Unknown, 0f, 0f);
        Equal(LinkState.Linked, l.State, "state");
        Equal(1, l.LinkedTrackId, "person");
        Near(0.5f, l.X, 0.001f, "x");
        Near(3f, l.Z, 0.001f, "z");
    }

    private static void HalfMetreCircle()
    {
        var p = Person(1, 0f, 3f);
        var l = new PersonLinker();
        l.Update(L(p), true, 1.5f, 3f, WristMotion.Unknown, 0f, 0f);
        Equal(LinkState.BleOnly, l.State, "1.5 m away");
        Near(1.5f, l.X, 0.001f, "panel at the Bluetooth position");
        True(l.Reason.Contains("within 0.5 m"), "reason says why");
        l.Update(L(p), true, 0.6f, 3f, WristMotion.Unknown, 0f, 0.2f);
        Equal(LinkState.BleOnly, l.State, "0.6 m away");
        l.Update(L(p), true, 0.45f, 3f, WristMotion.Unknown, 0f, 0.4f);
        Equal(LinkState.Linked, l.State, "0.45 m away");
        Near(0f, l.X, 0.001f, "panel at the person");
    }

    private static void WanderingBle()
    {
        var l = new PersonLinker();
        var rnd = new Random(1);
        var p = Person(1, 0f, 3f);
        float bx = 0f, bz = 3f, tx = 0f, tz = 3f;
        for (int i = 0; i < 300; i++)
        {
            // smooth random walk within 1.2 m of the person (a still patient's Bluetooth position)
            if (Math.Abs(bx - tx) + Math.Abs(bz - tz) < 0.05f)
            {
                double a = rnd.NextDouble() * Math.PI * 2, r = rnd.NextDouble() * 1.2;
                tx = (float)(r * Math.Cos(a));
                tz = 3f + (float)(r * Math.Sin(a));
            }
            float dx = tx - bx, dz = tz - bz, len = (float)Math.Sqrt(dx * dx + dz * dz);
            float step = Math.Min(len, 0.06f); // 0.3 m/s at 5 Hz
            if (len > 0) { bx += dx / len * step; bz += dz / len * step; }
            l.Update(L(p), true, bx, bz, WristMotion.Unknown, 0f, i * 0.2f);
            Equal(LinkState.Linked, l.State, $"state at {i * 0.2f:0.0} s");
            Near(0f, l.X, 0.001f, "panel stays at the person");
        }
    }

    private static void FarBleKeeps()
    {
        var l = new PersonLinker();
        var p = Person(1, 0f, 3f);
        l.Update(L(p), true, 0.3f, 3f, WristMotion.Unknown, 0f, 0f);
        Equal(LinkState.Linked, l.State, "linked first");
        float t = 0.2f;
        for (; t < 60f; t += 0.2f)
        {
            l.Update(L(p), true, 4f, 1f, WristMotion.Unknown, 0f, t);
            Equal(LinkState.Linked, l.State, $"Bluetooth 4.5 m away at {t:0.0} s: still linked");
            Near(0f, l.X, 0.001f, "panel at the person");
        }
        l.Update(L(), true, 4f, 1f, WristMotion.Unknown, 0f, t);
        Equal(LinkState.BleOnly, l.State, "person lost: link ended");
        Near(4f, l.X, 0.001f, "panel at the Bluetooth position");
    }

    private static void DoorBleNearOther()
    {
        // The patient at the door (seen), the clinician's helper in the ward; the Bluetooth
        // position jumps next to the helper for a minute: the panel stays on the patient
        var l = new PersonLinker();
        var patient = Person(1, 0f, 0.5f);
        var other = Person(2, 2f, 3f, speed: 0.4f);
        l.Update(L(patient), true, 0.2f, 0.6f, WristMotion.Unknown, 0f, 0f);
        Equal(1, l.LinkedTrackId, "the patient linked");
        for (float t = 0.2f; t < 60f; t += 0.2f)
        {
            l.Update(L(patient, other), true, 2.1f, 3f, WristMotion.Moving, 0f, t);
            Equal(1, l.LinkedTrackId, $"still the patient at {t:0.0} s");
            Near(0f, l.X, 0.001f, "panel at the patient");
        }
        // Out of view for a moment with the Bluetooth position far: the panel stays where last seen
        patient.Fresh = false;
        l.Update(L(patient, other), true, 2.1f, 3f, WristMotion.Moving, 0f, 60.2f);
        Equal(1, l.LinkedTrackId, "still the patient while unseen");
        Near(0f, l.X, 0.001f, "panel where the patient was seen, not at the far Bluetooth position");
        // Lost: decided again (the helper is now at the wristband position)
        l.Update(L(other), true, 2.1f, 3f, WristMotion.Moving, 0f, 62.4f);
        Equal(2, l.LinkedTrackId, "after the patient is lost, decided again");
    }

    // A 5 m x 6 m ward, the door on the south wall from x 2.0 to 2.9 m (world = ward here)
    private static PersonLinker DoorLinker() =>
        new PersonLinker { InDoorZone = (x, z, m) => DoorZone.Contains(5f, 6f, "SOUTH", 2f, 0.9f, x, z, m) };

    private static void DoorZoneBox()
    {
        True(DoorZone.Contains(5f, 6f, "SOUTH", 2f, 0.9f, 2.45f, 0.5f), "in front of the door");
        True(DoorZone.Contains(5f, 6f, "SOUTH", 2f, 0.9f, 1.95f, 0.95f), "door corner (0.1 m wider)");
        True(DoorZone.Contains(5f, 6f, "SOUTH", 2f, 0.9f, 2.45f, -0.5f), "in the doorway / just outside");
        True(!DoorZone.Contains(5f, 6f, "SOUTH", 2f, 0.9f, 2.45f, 1.2f), "1.2 m into the room");
        True(!DoorZone.Contains(5f, 6f, "SOUTH", 2f, 0.9f, 1.5f, 0.5f), "beside the door");
        True(DoorZone.Contains(5f, 6f, "SOUTH", 2f, 0.9f, 2.45f, 1.2f, 0.5f), "1.2 m in, with a 0.5 m margin");
        True(DoorZone.Contains(5f, 6f, "NORTH", 1f, 0.9f, 1.4f, 5.5f), "north door");
        True(DoorZone.Contains(5f, 6f, "EAST", 3f, 0.9f, 4.5f, 3.4f), "east door");
        True(DoorZone.Contains(5f, 6f, "WEST", 3f, 0.9f, 0.5f, 3.4f), "west door");
        True(DoorZone.Contains(5f, 6f, "", 2f, 0.9f, 2.45f, 0.5f), "no wall given: south, as the room setup");
    }

    private static void LostAtDoorLeft()
    {
        var l = DoorLinker();
        var patient = Person(1, 2.4f, 0.6f);
        var helper = Person(2, 2.5f, 3f);
        l.Update(L(patient, helper), true, 2.4f, 0.8f, WristMotion.Unknown, 0f, 0f);
        Equal(1, l.LinkedTrackId, "the patient linked at the door");
        // The patient goes out and is lost; the Bluetooth position lands next to the helper
        for (float t = 0.2f; t < 60f; t += 0.2f)
        {
            l.Update(L(helper), true, 2.5f, 3.1f, WristMotion.Unknown, 0f, t);
            Equal(LinkState.LeftAtDoor, l.State, $"assumed out of the ward at {t:0.0} s");
            Equal(-1, l.LinkedTrackId, "nobody linked");
            Near(2.4f, l.X, 0.001f, "panel at the door (x)");
            Near(0.6f, l.Z, 0.001f, "panel at the door (z)");
        }
        True(l.Reason.Contains("door"), $"reason says so ({l.Reason})");
        // Back in at the door: linked again
        var back = Person(3, 2.5f, 0.9f);
        l.Update(L(helper, back), true, 2.5f, 3.1f, WristMotion.Unknown, 0f, 60.2f);
        Equal(3, l.LinkedTrackId, "the person coming back in at the door");
        Equal(LinkState.Linked, l.State, "linked");
    }

    private static void LostInRoomRelinks()
    {
        var l = DoorLinker();
        var patient = Person(1, 3.5f, 3f);
        var other = Person(2, 1.0f, 4f);
        l.Update(L(patient), true, 3.5f, 3.2f, WristMotion.Unknown, 0f, 0f);
        Equal(1, l.LinkedTrackId, "linked in the room");
        l.Update(L(other), true, 1.1f, 4f, WristMotion.Unknown, 0f, 0.2f);
        Equal(2, l.LinkedTrackId, "lost in the room (not at the door): decided again from the wristband");
    }

    private static void LeftAtDoorChooseAndRelease()
    {
        var l = DoorLinker();
        var patient = Person(1, 2.4f, 0.6f);
        var helper = Person(2, 2.5f, 3f);
        l.Update(L(patient), true, 2.4f, 0.8f, WristMotion.Unknown, 0f, 0f);
        l.Update(L(helper), true, 2.5f, 3.1f, WristMotion.Unknown, 0f, 0.2f);
        Equal(LinkState.LeftAtDoor, l.State, "left at the door");
        l.ChooseManually(2);
        l.Update(L(helper), true, 2.5f, 3.1f, WristMotion.Unknown, 0f, 0.4f);
        Equal(LinkState.LinkedManual, l.State, "chosen by hand wins");
        l.Release();
        l.Update(L(helper), true, 2.5f, 3.1f, WristMotion.Unknown, 0f, 0.6f);
        Equal(LinkState.Linked, l.State, "Automatic (or the bed rule): the door rule is over");
    }

    private static void StillObjectNotLinked()
    {
        var l = new PersonLinker();
        l.Update(L(Person(1, 0f, 3f, kind: TrackKind.StillObject)), true, 0.2f, 3f, WristMotion.Unknown, 0f, 0f);
        Equal(LinkState.BleOnly, l.State, "state");
    }

    private static void TwoSimilarUnclear()
    {
        var l = new PersonLinker();
        l.Update(L(Person(1, -0.3f, 3f), Person(2, 0.3f, 3f)), true, 0f, 3f, WristMotion.Unknown, 0f, 0f);
        Equal(LinkState.Unclear, l.State, "state");
        Equal(-1, l.LinkedTrackId, "nobody linked");
    }

    private static void HeightDecides()
    {
        var l = new PersonLinker();
        l.Update(L(Person(1, -0.3f, 3f, 1.85f), Person(2, 0.3f, 3f, 1.58f)), true, 0f, 3f, WristMotion.Unknown, 1.60f, 0f);
        Equal(LinkState.Linked, l.State, "state");
        Equal(2, l.LinkedTrackId, "the 1.58 m person");
    }

    private static void MotionDecides()
    {
        var l = new PersonLinker();
        l.Update(L(Person(1, -0.3f, 3f, speed: 0.6f), Person(2, 0.3f, 3f, speed: 0f)), true, 0f, 3f, WristMotion.Moving, 0f, 0f);
        Equal(1, l.LinkedTrackId, "the moving person");
        var l2 = new PersonLinker();
        l2.Update(L(Person(1, -0.3f, 3f, speed: 0.6f), Person(2, 0.3f, 3f, speed: 0f)), true, 0f, 3f, WristMotion.Still, 0f, 0f);
        Equal(2, l2.LinkedTrackId, "the still person");
    }

    private static void Hysteresis()
    {
        var l = new PersonLinker();
        var a = Person(1, 0f, 3f);
        var b = Person(2, 1f, 3f);
        l.Update(L(a, b), true, 0f, 3f, WristMotion.Unknown, 0f, 0f);
        Equal(1, l.LinkedTrackId, "A first (B is 1 m away)");
        // The wristband moves towards B: B a little closer, A keeps the link
        float t = 0.2f;
        for (; t < 5f; t += 0.2f) l.Update(L(a, b), true, 0.55f, 3f, WristMotion.Unknown, 0f, t);
        Equal(1, l.LinkedTrackId, "A kept");
        // The wristband is at B and says "walking"; B walks, A stands: B fits better, but A is
        // still in view, so A keeps the link (final fixes 3)
        b.Speed = 0.6f;
        float start = t;
        for (; t < start + 30f; t += 0.2f) l.Update(L(a, b), true, 1f, 3f, WristMotion.Moving, 0f, t);
        Equal(1, l.LinkedTrackId, "A kept for 30 s");
        // A lost from view: B now
        l.Update(L(b), true, 1f, 3f, WristMotion.Moving, 0f, t);
        Equal(2, l.LinkedTrackId, "B once A is lost");
    }

    private static void ManualChoice()
    {
        var l = new PersonLinker();
        var a = Person(1, 0f, 3f);
        var far = Person(2, 4f, 3f);
        l.ChooseManually(2);
        for (int i = 0; i < 50; i++) l.Update(L(a, far), true, 0f, 3f, WristMotion.Unknown, 0f, i * 0.2f);
        Equal(LinkState.LinkedManual, l.State, "kept");
        Near(4f, l.X, 0.001f, "panel at the chosen person");
        l.Update(L(a), true, 0f, 3f, WristMotion.Unknown, 0f, 10.2f);
        True(l.State != LinkState.LinkedManual, "chosen person lost: no longer manual");
    }

    private static void LinkedLost()
    {
        var l = new PersonLinker();
        l.Update(L(Person(1, 0f, 3f)), true, 0.3f, 3f, WristMotion.Unknown, 0f, 0f);
        l.Update(L(), true, 0.3f, 3f, WristMotion.Unknown, 0f, 0.2f);
        Equal(LinkState.BleOnly, l.State, "state");
        Near(0.3f, l.X, 0.001f, "Bluetooth position");
        True(l.Reason.Contains("out of view"), "reason says why");
    }

    private static void CutHeightNeutral()
    {
        var l = new PersonLinker();
        var close = new Track { Id = 1, X = -0.3f, Z = 1.2f, LiveX = -0.3f, LiveZ = 1.2f, Height = 1.2f, HeightMaybeCut = true, Kind = TrackKind.PersonCandidate };
        var other = Person(2, 0.3f, 1.2f, 1.2f);
        l.Update(L(close, other), true, 0f, 1.2f, WristMotion.Unknown, 1.60f, 0f);
        Equal(1, l.LinkedTrackId, "the one whose top is out of view (could be 1.60 m)");
    }

    private static void ShorterAloneLinks()
    {
        foreach (float h in new[] { 1.20f, 1.25f, 1.30f })
        {
            var l = new PersonLinker();
            l.Update(L(Person(1, 0.3f, 3f, h)), true, 0f, 3f, WristMotion.Unknown, 1.65f, 0f);
            Equal(LinkState.Linked, l.State, $"{h:0.00} m person");
            // The wristband says "still" and the person stands still: linked too
            var l2 = new PersonLinker();
            l2.Update(L(Person(1, 0.4f, 3f, h, speed: 0.4f)), true, 0f, 3f, WristMotion.Still, 1.65f, 0f);
            Equal(LinkState.Linked, l2.State, $"{h:0.00} m person, motion not matching");
        }
    }

    private static void MatchingBeatsShorter()
    {
        var l = new PersonLinker();
        l.Update(L(Person(1, -0.3f, 3f, 1.25f), Person(2, 0.3f, 3f, 1.63f)), true, 0f, 3f, WristMotion.Unknown, 1.65f, 0f);
        Equal(LinkState.Linked, l.State, "state");
        Equal(2, l.LinkedTrackId, "the 1.63 m person");
    }

    private static void TallerNotLinked()
    {
        var l = new PersonLinker();
        l.Update(L(Person(1, 0.3f, 3f, 1.95f)), true, 0f, 3f, WristMotion.Unknown, 1.65f, 0f);
        Equal(LinkState.BleOnly, l.State, "state");
        True(l.Reason.Contains("taller"), $"reason says why ({l.Reason})");
    }

    // A ray from a hand at (0, 1.3, 0) towards a point
    private static int Aim(List<Track> tracks, float x, float y, float z, float floorY = 0f) =>
        PersonPicker.Pick(tracks, floorY, 0f, 1.3f, 0f, x, y - 1.3f, z);

    private static void PickerAims()
    {
        var a = Person(1, 0f, 3f, 1.60f);
        var b = Person(2, 1f, 3f, 1.70f);
        var still = Person(3, -1.2f, 2.5f, 1.50f, kind: TrackKind.StillObject);
        var tall = Person(4, 2f, 4f, 2.2f, kind: TrackKind.NotPerson);
        var all = L(a, b, still, tall);
        Equal(1, Aim(all, 0f, 1.2f, 3f), "at A's chest");
        Equal(2, Aim(all, 1.1f, 0.6f, 3f), "at B's legs, 10 cm to the side");
        Equal(3, Aim(all, -1.2f, 1.0f, 2.5f), "a still person can be chosen");
        Equal(-1, Aim(all, 2f, 1.2f, 4f), "not a person (too tall)");
        Equal(-1, Aim(all, 0.5f, 1.2f, 3f), "between A and B (0.5 m from each)");
        Equal(-1, Aim(all, 0f, 2.6f, 3f), "a metre over A's head");
        Equal(-1, Aim(all, 0f, 1.2f, -3f), "behind the wearer");
        Equal(1, Aim(all, 0.05f, 0f, 2.95f), "at the floor at A's feet");
        // Floor not at y = 0 (another tracking origin): heights count from the floor
        Equal(1, Aim(all, 0f, 0.4f, 3f, floorY: -0.8f), "floor at -0.8 m");
    }

    private static void PickerThenManual()
    {
        var near = Person(1, 0f, 3f);
        var far = Person(2, 4f, 3f, 1.62f);
        var tracks = L(near, far);
        int id = Aim(tracks, 4f, 1.0f, 3f);
        Equal(2, id, "picked");
        var l = new PersonLinker();
        l.Update(tracks, true, 0f, 3f, WristMotion.Unknown, 0f, 0f);
        Equal(1, l.LinkedTrackId, "linked automatically to the one at the wristband");
        l.ChooseManually(id);
        for (int i = 1; i < 60; i++) l.Update(tracks, true, 0f, 3f, WristMotion.Unknown, 0f, i * 0.2f);
        Equal(LinkState.LinkedManual, l.State, "chosen");
        Equal(2, l.LinkedTrackId, "still the chosen one after 12 s");
        Near(4f, l.X, 0.001f, "panel at the chosen person");
        l.Release();
        l.Update(tracks, true, 0f, 3f, WristMotion.Unknown, 0f, 12.2f);
        Equal(1, l.LinkedTrackId, "Auto: linked automatically again");
    }

    private static void Equal<T>(T expected, T actual, string what)
    {
        if (!EqualityComparer<T>.Default.Equals(expected, actual))
            throw new Exception($"{what}: expected {expected}, got {actual}");
    }

    private static void Near(float expected, float actual, float tol, string what)
    {
        if (Math.Abs(expected - actual) > tol) throw new Exception($"{what}: expected {expected} ± {tol}, got {actual:0.000}");
    }

    private static void True(bool cond, string what)
    {
        if (!cond) throw new Exception($"{what}: not true");
    }
}
