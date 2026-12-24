# Rule I15 (a) - (c) (kraken_doa_v2/docs/dev/nav-road-file.md): restriction relations whose member ways do not END
# at the via node, no_u_turn relations that turn by less than 90 degrees, and
# relations with more than 32 (from, to) pairs are left out and counted in
# done's "restr_skipped"; the others give exactly the R lines expected.
# Every case prints the R lines of roads_check --dump.
# Run: IMP=<importer> CHECK=<roads_check> WORK=<dir> python3 t_restr.py
import json
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from harness import Case, T, e7  # noqa: E402

t = T()
LAT0, LON0 = -41.0, 174.0
KM_LAT = 111320.0
KM_LON = 111320.0 * math.cos(math.radians(LAT0))


def at(east_m, north_m):
    return (LAT0 + north_m / KM_LAT, LON0 + east_m / KM_LON)


def bearing_pt(deg, m, frm=(0.0, 0.0)):
    """the point m metres from frm (east, north in metres) at a compass bearing"""
    r = math.radians(deg)
    return (frm[0] + m * math.sin(r), frm[1] + m * math.cos(r))


KIND = {"left_turn": 1, "right_turn": 2, "straight_on": 3, "u_turn": 4, "entry": 5, "exit": 6}


class J:
    """one junction case: nodes by name at (east, north) metres from V"""

    def __init__(self, name):
        self.c = Case("r_" + name)
        self.name = name
        self.ids = {}
        self.pos = {}

    def n(self, name, east, north):
        if name not in self.ids:
            lat, lon = at(east, north)
            self.ids[name] = self.c.node(lat, lon)
            self.pos[name] = (e7(lat), e7(lon))
        return self.ids[name]

    def way(self, names, tags=None):
        tg = {"highway": "residential"}
        tg.update(tags or {})
        return self.c.way([self.ids[x] for x in names], tg)

    def rel(self, kind, froms, tos, via="V"):
        m = [("w", f, "from") for f in froms] + [("n", self.ids[via], "via")] + [("w", x, "to") for x in tos]
        return self.c.rel(m, {"type": "restriction", "restriction": kind})

    def run(self):
        self.c.run()
        self.done = None
        for line in self.c.stdout.splitlines():
            if line.startswith("done "):
                self.done = json.loads(line[5:])
        return self

    # graph ids from the dump
    def node(self, name):
        p = self.pos[name]
        for k, v in self.c.g["nodes"].items():
            if (v["lat"], v["lon"]) == p:
                return k
        return None

    def piece(self, a, b):
        """the piece whose shape has the points of node names a, b next to each other"""
        pa, pb = self.pos[a], self.pos[b]
        for p in self.c.g["pieces"]:
            sh = p["shape"]
            for i in range(len(sh) - 1):
                if (sh[i], sh[i + 1]) in ((pa, pb), (pb, pa)):
                    return p
        return None

    def arrive(self, a, v="V"):
        """the edge arriving at v from neighbour a"""
        p = self.piece(a, v)
        sh = p["shape"]
        pv = self.pos[v]
        # direction a->b of the piece ends at v when the shape's last point is v and the one before it is a
        if sh[-1] == pv and sh[-2] == self.pos[a]:
            return p["p"] * 2
        return p["p"] * 2 + 1

    def leave(self, b, v="V"):
        p = self.piece(v, b)
        sh = p["shape"]
        if sh[0] == self.pos[v] and sh[1] == self.pos[b]:
            return p["p"] * 2
        return p["p"] * 2 + 1

    def rlines(self):
        return sorted((r["node"], r["from"], r["to"], "only" if r["only"] else "no", r["type"]) for r in self.c.g["restr"])


def show(j):
    print("  %s: rc %s restrictions %s restr_skipped %s" % (j.name, j.c.rc, j.done and j.done.get("restrictions"),
                                                            j.done and j.done.get("restr_skipped")))
    if j.c.g:
        for r in j.rlines():
            print("    R %d from %d to %d %s %d" % r)


def expect(j, want, skipped, why=""):
    show(j)
    t.ok(j.c.rc == 0, "%s: import rc %s %s" % (j.name, j.c.rc, j.c.stdout[-300:]))
    if j.c.rc != 0:
        return
    got = j.rlines()
    t.ok(got == sorted(want), "%s: R lines %s, wanted %s %s" % (j.name, got, sorted(want), why))
    t.ok(j.done is not None and j.done.get("restr_skipped") == skipped,
         "%s: restr_skipped %s, wanted %d" % (j.name, j.done and j.done.get("restr_skipped"), skipped))


# ---------------------------------------------------------------- (a) member ways that must END at the via
print("== (a) member ways ending at the via")
W, E, N, S = (-100, 0), (100, 0), (0, 100), (0, -100)
for form in ("no", "only"):
    kind = form + "_left_turn"
    ty = KIND["left_turn"]
    # 1. both end at V: kept
    j = J("ends_both_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("E", E)):
        j.n(nm, *p)
    f = j.way(["W", "V"])
    to = j.way(["V", "N"])
    j.way(["V", "E"])
    j.rel(kind, [f], [to])
    j.run()
    if j.c.rc == 0:
        expect(j, [(j.node("V"), j.arrive("W"), j.leave("N"), form, ty)], 0)
    else:
        expect(j, [], 0)
    # 2. via in the middle of from (two-way W-V-E), to ends at V
    j = J("mid_from_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("E", E)):
        j.n(nm, *p)
    f = j.way(["W", "V", "E"])
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [], 1, "(the via in the middle of the from way)")
    # 3. via in the middle of to
    j = J("mid_to_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("S", S)):
        j.n(nm, *p)
    f = j.way(["W", "V"])
    to = j.way(["S", "V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [], 1, "(the via in the middle of the to way)")
    # 4. via in the middle of both
    j = J("mid_both_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("S", S), ("E", E)):
        j.n(nm, *p)
    f = j.way(["W", "V", "E"])
    to = j.way(["S", "V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [], 1, "(the via in the middle of both)")
    # 5. a closed from way whose closing node is the via: kept, both of its ends arrive
    j = J("closed_at_via_" + form)
    for nm, p in (("V", (0, 0)), ("A", (-100, 50)), ("B", (-100, -50)), ("N", N)):
        j.n(nm, *p)
    f = j.way(["V", "A", "B", "V"])
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    if j.c.rc == 0:
        expect(j, [(j.node("V"), j.arrive("A"), j.leave("N"), form, ty),
                   (j.node("V"), j.arrive("B"), j.leave("N"), form, ty)], 0)
    else:
        expect(j, [], 0)
    # 6. a closed from way that meets the via elsewhere along it (its two ends apart from the via)
    j = J("closed_elsewhere_" + form)
    for nm, p in (("V", (0, 0)), ("A", (-100, 50)), ("B", (-100, -50)), ("N", N)):
        j.n(nm, *p)
    f = j.way(["A", "V", "B", "A"])
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [], 1, "(a closed way's ends apart from the via)")
    # 7. a from way that meets the via twice: V at its start and again further along
    j = J("twice_" + form)
    for nm, p in (("V", (0, 0)), ("A", (-100, 50)), ("B", (-100, -50)), ("C", (-200, 0)), ("N", N)):
        j.n(nm, *p)
    f = j.way(["V", "A", "B", "V", "C"])
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [], 1, "(the from way meets the via twice)")
    # 8. ... and one that ends at the via after passing it once
    j = J("twice_end_" + form)
    for nm, p in (("V", (0, 0)), ("A", (-100, 50)), ("B", (-100, -50)), ("C", (-200, 0)), ("N", N)):
        j.n(nm, *p)
    f = j.way(["C", "V", "A", "B", "V"])
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [], 1, "(the from way passes the via, then ends there)")

# from = to: a U-turn ban on one way
for form in ("no", "only"):
    kind = form + "_u_turn"
    ty = KIND["u_turn"]
    # 9. at a dead end: kept, the turn back along the same piece
    j = J("uturn_dead_end_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("X", (-200, 0)), ("N", (-100, 100))):
        j.n(nm, *p)
    wy = j.way(["X", "W", "V"])
    j.way(["W", "N"])
    j.rel(kind, [wy], [wy])
    j.run()
    if j.c.rc == 0:
        expect(j, [(j.node("V"), j.arrive("W"), j.leave("W"), form, ty)], 0)
    else:
        expect(j, [], 0)
    # 10. at a node the way passes through (two-way): left out
    j = J("uturn_through_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("E", E), ("N", N)):
        j.n(nm, *p)
    wy = j.way(["W", "V", "E"])
    j.way(["V", "N"])
    j.rel(kind, [wy], [wy])
    j.run()
    expect(j, [], 1, "(from = to passing through the via)")
    # 11. the same with a one-way way (applied, it cuts the road)
    j = J("uturn_through_oneway_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("E", E), ("N", N)):
        j.n(nm, *p)
    wy = j.way(["W", "V", "E"], {"oneway": "yes"})
    j.way(["V", "N"])
    j.rel(kind, [wy], [wy])
    j.run()
    expect(j, [], 1, "(one-way from = to passing through the via)")

# ---------------------------------------------------------------- (a) refined: a one-way member through the via
print("== (a) a one-way member way passing the via: one edge for its role")
for form in ("no", "only"):
    kind = form + "_left_turn"
    # from one-way W -> V -> E through the via, to V -> N: kept, the one arriving edge (from W)
    j = J("ow_from_through_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("E", E)):
        j.n(nm, *p)
    f = j.way(["W", "V", "E"], {"oneway": "yes"})
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [(j.node("V"), j.arrive("W"), j.leave("N"), form, 1)] if j.c.rc == 0 else [], 0, "(one-way from through the via)")
    # from W -> V, to one-way S -> V -> N through the via: kept, the one leaving edge (to N)
    j = J("ow_to_through_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("S", S)):
        j.n(nm, *p)
    f = j.way(["W", "V"])
    to = j.way(["S", "V", "N"], {"oneway": "yes"})
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [(j.node("V"), j.arrive("W"), j.leave("N"), form, 1)] if j.c.rc == 0 else [], 0, "(one-way to through the via)")
    # the from way drawn the other way round, E -> V -> W: the one arriving edge is from E
    j = J("ow_from_through_rev_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("E", E)):
        j.n(nm, *p)
    f = j.way(["E", "V", "W"], {"oneway": "yes"})
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [(j.node("V"), j.arrive("E"), j.leave("N"), form, 1)] if j.c.rc == 0 else [], 0, "(one-way from E -> V -> W)")
    # oneway=-1: W - V - E driven E -> V -> W: arriving from E
    j = J("ow_from_through_minus1_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("E", E)):
        j.n(nm, *p)
    f = j.way(["W", "V", "E"], {"oneway": "-1"})
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [(j.node("V"), j.arrive("E"), j.leave("N"), form, 1)] if j.c.rc == 0 else [], 0, "(oneway=-1 from through the via)")
    # a one-way from way that only LEAVES the via (it starts there): no arriving edge, no restriction
    j = J("ow_from_leaves_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N)):
        j.n(nm, *p)
    f = j.way(["V", "W"], {"oneway": "yes"})
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [], 0, "(the from way only leaves the via: no edge, skipped as before, not counted)")
    # a roundabout (one-way by rule I12) passing the via, as the from way: arriving from A
    j = J("ow_roundabout_from_" + form)
    for nm, p in (("V", (0, 0)), ("A", (-60, 30)), ("B", (-60, -30)), ("C", (-90, 0)), ("N", (100, 0))):
        j.n(nm, *p)
    f = j.way(["A", "V", "B", "C", "A"], {"junction": "roundabout"})
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [(j.node("V"), j.arrive("A"), j.leave("N"), form, 1)] if j.c.rc == 0 else [], 0, "(a roundabout through the via)")
    # both members one-way through the via, different ways: one R line
    j = J("ow_both_through_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("E", E), ("S", S)):
        j.n(nm, *p)
    f = j.way(["W", "V", "E"], {"oneway": "yes"})
    to = j.way(["S", "V", "N"], {"oneway": "yes"})
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [(j.node("V"), j.arrive("W"), j.leave("N"), form, 1)] if j.c.rc == 0 else [], 0, "(both one-way through the via)")
    # from = to, the same one-way way through the via: left out
    j = J("ow_same_through_" + form)
    for nm, p in (("V", (0, 0)), ("W", W), ("N", N), ("E", E)):
        j.n(nm, *p)
    f = j.way(["W", "V", "E"], {"oneway": "yes"})
    j.way(["V", "N"])
    j.rel(kind, [f], [f])
    j.run()
    expect(j, [], 1, "(from = to: one one-way way through the via)")
    # a one-way way meeting the via twice: left out
    j = J("ow_twice_" + form)
    for nm, p in (("V", (0, 0)), ("A", (-100, 50)), ("B", (-100, -50)), ("C", (-200, 0)), ("D", (100, 50)), ("N", N)):
        j.n(nm, *p)
    f = j.way(["C", "V", "A", "B", "V", "D"], {"oneway": "yes"})
    to = j.way(["V", "N"])
    j.rel(kind, [f], [to])
    j.run()
    expect(j, [], 1, "(a one-way way meeting the via twice)")

# ---------------------------------------------------------------- the silent skips, now counted
print("== a member way away from the via; over 64 members (counted)")
j = J("member_not_at_via")
for nm, p in (("V", (0, 0)), ("W", W), ("X", (-100, 100)), ("N", N), ("E", E)):
    j.n(nm, *p)
j.way(["W", "V"])
f = j.way(["W", "X"])     # meets neither the via nor the to way's end
to = j.way(["V", "N"])
j.way(["V", "E"])
j.rel("no_left_turn", [f], [to])
j.run()
expect(j, [], 1, "(the from way does not meet the via)")
# a second from way that meets the via: the stray member is ignored as before, the relation kept, not counted
j = J("member_away_other_kept")
for nm, p in (("V", (0, 0)), ("W", W), ("X", (-100, 100)), ("N", N), ("E", E)):
    j.n(nm, *p)
f1 = j.way(["W", "V"])
f2 = j.way(["W", "X"])
to = j.way(["V", "N"])
j.way(["V", "E"])
j.rel("no_left_turn", [f1, f2], [to])
j.run()
expect(j, [(j.node("V"), j.arrive("W"), j.leave("N"), "no", 1)] if j.c.rc == 0 else [], 0, "(one from way away, the other at the via)")

# ---------------------------------------------------------------- (b) no_u_turn that turns by less than 90 degrees
print("== (b) no_u_turn between two ways, by the turn at the via")
# arriving from the west heading east; the to way leaves at bearing 90 - turn (a left turn of `turn` degrees)
for turn in (0, 45, 89, 91, 135, 180):
    for side in (1, -1):
        if side == -1 and turn in (0, 180):
            continue
        name = "uturn_angle_%s%d" % ("L" if side == 1 else "R", turn)
        j = J(name)
        j.n("V", 0, 0)
        j.n("W", -100, 0)
        b = 90 - side * turn
        j.n("T", *bearing_pt(b, 80))   # (80 m: at 180 degrees not on W's position)
        f = j.way(["W", "V"], {"oneway": "yes"})
        to = j.way(["V", "T"], {"oneway": "yes"})
        j.rel("no_u_turn", [f], [to])
        j.run()
        if turn < 90:
            expect(j, [], 1, "(turn %d: not a U-turn)" % turn)
        else:
            expect(j, [(j.node("V"), j.arrive("W"), j.leave("T"), "no", 4)] if j.c.rc == 0 else [], 0,
                   "(turn %d: a U-turn)" % turn)
# a bent first segment: 2 m at one angle, then 100 m at another; the turn is measured over 15 m
for (true_turn, first_turn, keep) in ((80, 110, False), (100, 70, True)):
    name = "uturn_bent_%d_first_%d" % (true_turn, first_turn)
    j = J(name)
    j.n("V", 0, 0)
    j.n("W", -100, 0)
    k1 = bearing_pt(90 - first_turn, 2)
    j.n("K", *k1)
    j.n("T", *bearing_pt(90 - true_turn, 100, k1))
    f = j.way(["W", "V"], {"oneway": "yes"})
    to = j.way(["V", "K", "T"], {"oneway": "yes"})
    j.rel("no_u_turn", [f], [to])
    j.run()
    if not keep:
        expect(j, [], 1, "(turn %d over 15 m, %d on the first 2 m)" % (true_turn, first_turn))
    else:
        expect(j, [(j.node("V"), j.arrive("W"), j.leave("K"), "no", 4)] if j.c.rc == 0 else [], 0,
               "(turn %d over 15 m, %d on the first 2 m)" % (true_turn, first_turn))
# the same way back onto itself is always a U-turn ban (case 9 above); a real U-turn across a median: kept
j = J("uturn_median")
j.n("V", 0, 0)
j.n("W", -100, 0)
j.n("T", -100, -10)
f = j.way(["W", "V"], {"oneway": "yes"})
to = j.way(["V", "T"], {"oneway": "yes"})
j.rel("no_u_turn", [f], [to])
j.run()
expect(j, [(j.node("V"), j.arrive("W"), j.leave("T"), "no", 4)] if j.c.rc == 0 else [], 0, "(a U-turn across a median)")

# ---------------------------------------------------------------- (c) more than 32 (from, to) pairs
print("== (c) at most 32 (from, to) pairs")


def fan(name, nf, nt, nrel=1):
    j = J(name)
    j.n("V", 0, 0)
    froms, tos = [], []
    for i in range(nf):
        a = 180 + 170.0 * (i + 0.5) / nf - 85   # from ways arrive from the south-west .. north-west half
        j.n("F%d" % i, *bearing_pt(a + 90, 100))
        froms.append(j.way(["F%d" % i, "V"]))
    for i in range(nt):
        a = 170.0 * (i + 0.5) / nt - 85   # to ways leave to the east half
        j.n("T%d" % i, *bearing_pt(a + 90, 100))
        tos.append(j.way(["V", "T%d" % i]))
    for _ in range(nrel):
        j.rel("no_left_turn", froms, tos)
    j.run()
    return j, nf, nt


for (nf, nt) in ((4, 8), (3, 11), (31, 32)):
    j, nf, nt = fan("pairs_%dx%d" % (nf, nt), nf, nt)
    if nf * nt <= 32:
        want = [(j.node("V"), j.arrive("F%d" % a), j.leave("T%d" % b), "no", 1) for a in range(nf) for b in range(nt)] \
            if j.c.rc == 0 else []
        expect(j, want, 0, "(%d pairs)" % (nf * nt))
    else:
        expect(j, [], 1, "(%d pairs)" % (nf * nt))
# 32 + 32 members (65 with the via): over MAX_MEMBERS, left out before (c), counted
j, nf, nt = fan("pairs_32x32", 32, 32)
expect(j, [], 1, "(65 members: over the 64-member cap, left out and counted)")
# many relations, each just under the cap: all kept (the same 32 entries, once)
j, nf, nt = fan("pairs_4x8_x3000", 4, 8, 3000)
want = [(j.node("V"), j.arrive("F%d" % a), j.leave("T%d" % b), "no", 1) for a in range(4) for b in range(8)] \
    if j.c.rc == 0 else []
show(j)
t.ok(j.c.rc == 0 and j.rlines() == sorted(want) and j.done.get("restrictions") == 3000 and j.done.get("restr_skipped") == 0,
     "pairs_4x8_x3000: 3000 relations kept, 32 entries")

sys.exit(t.summary("t_restr"))
