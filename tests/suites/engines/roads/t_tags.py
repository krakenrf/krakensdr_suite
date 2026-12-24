# Test 1: the tag rules I10 - I16, each line kept and not kept, checked on the
# road file through the reader (roads_check --dump). Run: python3 -I t_tags.py
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from harness import Case, T, e7  # noqa: E402

t = T()
FLAG = {"roundabout": 1, "link": 2, "ferry": 4, "toll": 8, "tunnel": 16, "bridge": 32, "unpaved": 64,
        "restricted": 128, "speed_none": 256}


def line(c, i, tags, ntags=None, n=3, lon0=174.0):
    """a way of n nodes in its own row; returns its first point"""
    lat = -41.0 + i * 0.01
    ids = [c.node(lat, lon0 + k * 0.001, (ntags or {}).get(k)) for k in range(n)]
    c.way(ids, tags)
    return (lat, lon0)


def one(c, pt):
    ps = c.pieces_at(pt)
    return ps[0] if len(ps) == 1 else None


# ---------------------------------------------------------------- I10 classes
c = Case("i10")
kept = [("motorway", 1, 0), ("trunk", 2, 0), ("primary", 3, 0), ("secondary", 4, 0), ("tertiary", 5, 0),
        ("unclassified", 6, 0), ("residential", 7, 0), ("living_street", 8, 0), ("service", 9, 0), ("road", 10, 0),
        ("track", 11, 0), ("motorway_link", 1, 2), ("trunk_link", 2, 2), ("primary_link", 3, 2),
        ("secondary_link", 4, 2), ("tertiary_link", 5, 2)]
notkept = ["footway", "path", "cycleway", "pedestrian", "steps", "bridleway", "corridor", "platform", "construction",
           "proposed", "raceway", "bus_guideway", "escape", "bus_stop", "services"]
pts = {}
i = 0
for (v, cls, fl) in kept:
    pts["k:" + v] = (line(c, i, {"highway": v}), cls, fl)
    i += 1
for v in notkept:
    pts["n:" + v] = (line(c, i, {"highway": v}), None, None)
    i += 1
pts["n:area"] = (line(c, i, {"highway": "residential", "area": "yes"}), None, None); i += 1
pts["k:area=no"] = (line(c, i, {"highway": "residential", "area": "no"}), 7, 0); i += 1
ferries = [({"route": "ferry", "motorcar": "yes"}, True, 0), ({"route": "ferry", "motor_vehicle": "yes"}, True, 0),
           ({"route": "ferry", "vehicle": "yes"}, True, 0), ({"route": "ferry", "access": "yes"}, True, 0),
           ({"route": "ferry", "motor_vehicle": "private"}, True, 128), ({"route": "ferry"}, False, 0),
           ({"route": "ferry", "foot": "yes"}, False, 0), ({"route": "ferry", "motorcar": "no"}, False, 0),
           ({"route": "ferry", "motor_vehicle": "no", "access": "yes"}, False, 0),
           ({"route": "bus", "motorcar": "yes"}, False, 0)]
for k, (tags, keep, fl) in enumerate(ferries):
    pts["f%d" % k] = (line(c, i, tags), 12 if keep else None, (4 | fl) if keep else None)
    i += 1
c.run()
t.ok(c.rc == 0, "i10 import rc %s %s" % (c.rc, c.stdout))
for name, (pt, cls, fl) in pts.items():
    p = one(c, pt)
    if cls is None:
        t.ok(p is None and not c.pieces_at(pt), "I10 %s must not be a road" % name)
    else:
        t.ok(p is not None and p["cls"] == cls and p["flags"] == fl, "I10 %s class %s flags %s: %s" % (name, cls, fl, p))

# ---------------------------------------------------------------- I11 access
c = Case("i11")
cases = []
i = 0
for v in ["no", "agricultural", "forestry", "military", "emergency", "bus", "psv"]:
    cases.append(({"highway": "residential", "access": v}, None, "deny " + v))
for v in ["private", "destination", "customers", "delivery", "permit", "residents"]:
    cases.append(({"highway": "residential", "access": v}, 128, "restricted " + v))
for v in ["yes", "permissive", "designated", "unknown_value"]:
    cases.append(({"highway": "residential", "access": v}, 0, "open " + v))
order = [
    ({"highway": "residential", "access": "no", "motorcar": "yes"}, 0, "motorcar beats access"),
    ({"highway": "residential", "access": "yes", "motor_vehicle": "no"}, None, "motor_vehicle beats access"),
    ({"highway": "residential", "access": "yes", "vehicle": "private"}, 128, "vehicle beats access"),
    ({"highway": "residential", "motor_vehicle": "yes", "motorcar": "no"}, None, "motorcar beats motor_vehicle"),
    ({"highway": "residential", "vehicle": "no", "motor_vehicle": "destination"}, 128, "motor_vehicle beats vehicle"),
    ({"highway": "residential", "vehicle": "yes", "access": "no"}, 0, "vehicle beats access (open)"),
    ({"highway": "residential", "motorcar": "yes", "motor_vehicle": "no", "vehicle": "no", "access": "no"}, 0, "all four"),
    ({"highway": "service", "service": "driveway"}, 128, "driveway"),
    ({"highway": "service", "service": "parking_aisle"}, 128, "parking_aisle"),
    ({"highway": "service", "service": "alley"}, 0, "alley"),
    ({"highway": "residential", "service": "driveway"}, 0, "driveway on residential"),
    ({"highway": "service", "service": "driveway", "access": "no"}, None, "driveway access=no"),
]
cases += order
for (tags, fl, what) in cases:
    cases[i] = (line(c, i, tags), fl, what)
    i += 1
c.run()
t.ok(c.rc == 0, "i11 import rc %s" % c.rc)
for (pt, fl, what) in cases:
    p = one(c, pt)
    if fl is None:
        t.ok(p is None, "I11 %s: must not be a road" % what)
    else:
        t.ok(p is not None and (p["flags"] & 128) == fl, "I11 %s: restricted flag %s: %s" % (what, fl, p))

# ---------------------------------------------------------------- I12 direction
c = Case("i12")
cases = []
for v in ["yes", "true", "1"]:
    cases.append(({"highway": "residential", "oneway": v}, 1, "oneway=" + v))
for v in ["-1", "reverse"]:
    cases.append(({"highway": "residential", "oneway": v}, 2, "oneway=" + v))
for v in ["no", "false", "0", "reversible", "alternating"]:
    cases.append(({"highway": "residential", "oneway": v}, 3, "oneway=" + v))
cases += [
    ({"highway": "residential"}, 3, "residential, no tag"),
    ({"highway": "residential", "oneway": "maybe"}, 3, "residential, unreadable oneway"),
    ({"highway": "motorway"}, 1, "motorway implied"),
    ({"highway": "motorway_link"}, 1, "motorway_link implied"),
    ({"highway": "motorway", "oneway": "no"}, 3, "motorway oneway=no"),
    ({"highway": "motorway", "oneway": "-1"}, 2, "motorway oneway=-1"),
    ({"highway": "motorway", "oneway": "maybe"}, 1, "motorway unreadable oneway"),
    ({"highway": "trunk"}, 3, "trunk not implied"),
    ({"highway": "trunk_link"}, 3, "trunk_link not implied"),
    ({"highway": "primary", "junction": "roundabout"}, 1, "roundabout implied"),
    ({"highway": "primary", "junction": "circular"}, 1, "circular implied"),
    ({"highway": "primary", "junction": "roundabout", "oneway": "no"}, 3, "roundabout oneway=no"),
    ({"route": "ferry", "motorcar": "yes"}, 3, "ferry both"),
    ({"route": "ferry", "motorcar": "yes", "oneway": "yes"}, 1, "ferry oneway"),
]
for k, (tags, d, what) in enumerate(cases):
    cases[k] = (line(c, k, tags), d, what)
c.run()
t.ok(c.rc == 0, "i12 import rc %s" % c.rc)
for (pt, d, what) in cases:
    p = one(c, pt)
    t.ok(p is not None and p["dirs"] == d, "I12 %s: dirs %d: %s" % (what, d, p and p["dirs"]))

# ---------------------------------------------------------------- I13 attributes
c = Case("i13")
cases = []
sp = [("50", 50, 0), ("30 mph", 48, 0), ("30mph", 48, 0), ("walk", 7, 0), ("none", 0, 256), ("NZ:urban", -1, 0),
      ("50;60", -1, 0), ("", -1, 0), ("300", -1, 0), ("60.5", 61, 0), ("0", -1, 0), (" 80 ", 80, 0), ("signals", -1, 0)]
for (v, kmh, fl) in sp:
    cases.append(({"highway": "residential", "maxspeed": v}, ("speed", kmh, fl), "maxspeed=%r" % v))
cases.append(({"highway": "residential"}, ("speed", -1, 0), "no maxspeed"))
flagcases = [
    ({"highway": "primary", "junction": "roundabout"}, 1, "roundabout"),
    ({"highway": "primary", "junction": "circular"}, 1, "circular"),
    ({"highway": "primary_link"}, 2, "link"),
    ({"highway": "primary", "toll": "yes"}, 8, "toll"),
    ({"highway": "primary", "toll": "no"}, 0, "toll=no"),
    ({"highway": "primary", "tunnel": "yes"}, 16, "tunnel"),
    ({"highway": "primary", "tunnel": "building_passage"}, 16, "tunnel=building_passage"),
    ({"highway": "primary", "tunnel": "no"}, 0, "tunnel=no"),
    ({"highway": "primary", "bridge": "yes"}, 32, "bridge"),
    ({"highway": "primary", "bridge": "viaduct"}, 32, "bridge=viaduct"),
    ({"highway": "primary", "bridge": "no"}, 0, "bridge=no"),
    ({"highway": "track", "surface": "gravel"}, 64, "surface=gravel"),
    ({"highway": "track", "surface": "compacted"}, 64, "surface=compacted"),
    ({"highway": "track", "surface": "asphalt", "tracktype": "grade3"}, 0, "asphalt beats tracktype"),
    ({"highway": "track", "tracktype": "grade3"}, 64, "tracktype=grade3"),
    ({"highway": "track", "tracktype": "grade1"}, 0, "tracktype=grade1"),
    ({"highway": "track"}, 0, "track, no surface"),
    ({"highway": "residential", "access": "private"}, 128, "restricted"),
]
for (tags, fl, what) in flagcases:
    cases.append((tags, ("flags", fl), what))
cases += [
    ({"highway": "primary", "name": "Main Street", "ref": "SH1"}, ("names", "Main Street", "SH1", "", ""), "name ref"),
    ({"highway": "primary_link", "name": "Ramp", "destination": "Auckland", "destination:ref": "SH16"},
     ("names", "Ramp", "", "Auckland", "SH16"), "link destination"),
    ({"highway": "primary", "destination": "Auckland", "destination:ref": "SH16"}, ("names", "", "", "", ""),
     "destination on a non-link"),
    ({"highway": "primary", "name": "Ōtāhuhu Road"}, ("names", "Ōtāhuhu Road", "", "", ""), "utf-8 name"),
    ({"highway": "primary", "name": "x" * 300}, ("names", "x" * 255, "", "", ""), "long name cut at 255"),
    ({"highway": "primary", "name": "é" * 200}, ("names", "é" * 127, "", "", ""), "long name cut at a character"),
]
for k, (tags, exp, what) in enumerate(cases):
    cases[k] = (line(c, k, tags), exp, what)
c.run()
t.ok(c.rc == 0, "i13 import rc %s" % c.rc)
for (pt, exp, what) in cases:
    p = one(c, pt)
    if p is None:
        t.ok(False, "I13 %s: no piece" % what)
        continue
    if exp[0] == "speed":
        t.ok(p["speed"] == exp[1] and (p["flags"] & 256) == exp[2], "I13 %s: speed %s: %s" % (what, exp[1:], (p["speed"], p["flags"])))
    elif exp[0] == "flags":
        t.ok((p["flags"] & ~0) == exp[1], "I13 %s: flags %d: %d" % (what, exp[1], p["flags"]))
    else:
        got = (p["name"], p["ref"], p["dest"], p["destref"])
        t.ok(got == exp[1:], "I13 %s: %r" % (what, got))

# ---------------------------------------------------------------- I14 nodes
c = Case("i14")
blocking = ["bollard", "block", "jersey_barrier", "chain", "debris", "log", "cycle_barrier", "turnstile", "stile",
            "kissing_gate", "sump_buster", "bus_trap", "planter"]
cases = []
for v in blocking:
    cases.append(({"barrier": v}, "split", "barrier=" + v))
    cases.append(({"barrier": v, "access": "yes"}, "plain", "barrier=%s access=yes" % v))
    cases.append(({"barrier": v, "motorcar": "designated"}, "plain", "barrier=%s motorcar=designated" % v))
cases += [
    ({"barrier": "bollard", "access": "private"}, "split", "bollard access=private"),
    ({"barrier": "bollard", "motorcar": "yes", "access": "no"}, "plain", "bollard motorcar=yes access=no"),
    ({"barrier": "gate"}, ("node", 2), "gate"),
    ({"barrier": "lift_gate"}, ("node", 2), "lift_gate"),
    ({"barrier": "gate", "access": "no"}, "split", "gate access=no"),
    ({"barrier": "lift_gate", "access": "private"}, "split", "lift_gate access=private"),
    ({"barrier": "gate", "motorcar": "no", "access": "yes"}, "split", "gate motorcar=no"),
    ({"barrier": "gate", "access": "destination"}, ("node", 2), "gate access=destination"),
    ({"barrier": "cattle_grid"}, "plain", "cattle_grid (not in the list)"),
    ({"barrier": "toll_booth"}, "plain", "toll_booth (not in the list)"),
    ({"highway": "traffic_signals"}, ("node", 4), "traffic_signals"),
    ({"highway": "stop"}, ("node", 8), "stop"),
    ({"highway": "give_way"}, ("node", 16), "give_way"),
    ({"highway": "mini_roundabout"}, ("node", 32), "mini_roundabout"),
    ({"highway": "motorway_junction", "ref": "12", "name": "Takanini"}, ("exit", "12", "Takanini"), "junction ref name"),
    ({"highway": "motorway_junction", "ref": "7"}, ("exit", "7", ""), "junction ref only"),
    ({"highway": "motorway_junction"}, ("node", 64), "junction, no text"),
    ({"highway": "crossing"}, "plain", "crossing (not kept)"),
]
for k, (ntags, exp, what) in enumerate(cases):
    cases[k] = (line(c, k, {"highway": "residential"}, ntags={1: ntags}), exp, what)
# a junction node that no road uses: its text must not be in the file
c.node(-30.0, 170.0, {"highway": "motorway_junction", "ref": "UNUSED", "name": "Nowhere"})
c.run()
t.ok(c.rc == 0, "i14 import rc %s" % c.rc)
for (pt, exp, what) in cases:
    lat, lon = pt
    mid = (e7(lat), e7(lon + 0.001))
    ps = c.pieces_at(pt) + [p for p in c.g["pieces"] if mid in p["shape"] and (e7(lat), e7(lon)) not in p["shape"]]
    mids = [n for n, v in c.g["nodes"].items() if (v["lat"], v["lon"]) == mid]
    if exp == "split":
        ok = len(ps) == 2 and len(mids) == 2 and all(c.g["nodes"][m]["flags"] & 1 for m in mids)
        # each barrier copy has one piece
        ok = ok and all(sum(1 for p in ps if m in (p["a"], p["b"])) == 1 for m in mids)
        t.ok(ok, "I14 %s: split at the barrier: %d pieces, %d nodes" % (what, len(ps), len(mids)))
    elif exp == "plain":
        t.ok(len(ps) == 1 and not mids, "I14 %s: one piece through: %d pieces, %d nodes" % (what, len(ps), len(mids)))
    elif exp[0] == "node":
        ok = len(ps) == 2 and len(mids) == 1 and c.g["nodes"][mids[0]]["flags"] == exp[1]
        t.ok(ok, "I14 %s: a graph node with flags %d: %s" % (what, exp[1], [c.g["nodes"][m] for m in mids]))
    else:
        ok = len(mids) == 1 and c.g["nodes"][mids[0]]["flags"] == 64 and c.g["nodes"][mids[0]]["exit"] == exp[1:]
        t.ok(ok, "I14 %s: exit %s: %s" % (what, exp[1:], [c.g["nodes"][m] for m in mids]))
t.ok("UNUSED" not in open(c.out, "rb").read().decode("latin-1"), "I14 a junction no road uses leaves no text")

# ---------------------------------------------------------------- I15 restrictions
c = Case("i15")
crosses = []


def cross(c, k):
    """a + junction: centre and four arms, each arm its own way (S->C, C->N, W->C, C->E)"""
    lat, lon = -40.0 + k * 0.01, 175.0
    C = c.node(lat, lon)
    N = c.node(lat + 0.001, lon)
    S = c.node(lat - 0.001, lon)
    E = c.node(lat, lon + 0.001)
    W = c.node(lat, lon - 0.001)
    ws = {"S": c.way([S, C], {"highway": "residential"}), "N": c.way([C, N], {"highway": "residential"}),
          "W": c.way([W, C], {"highway": "residential"}), "E": c.way([C, E], {"highway": "residential"})}
    pos = {"C": (lat, lon), "N": (lat + 0.001, lon), "S": (lat - 0.001, lon), "E": (lat, lon + 0.001),
           "W": (lat, lon - 0.001)}
    return C, ws, pos


kinds = [("no_left_turn", "no", 1), ("no_right_turn", "no", 2), ("no_straight_on", "no", 3), ("no_u_turn", "no", 4),
         ("no_entry", "no", 5), ("no_exit", "no", 6), ("only_left_turn", "only", 1), ("only_right_turn", "only", 2),
         ("only_straight_on", "only", 3), ("only_u_turn", "only", 4)]
rcases = []
k = 0
for (kind, no_only, typ) in kinds:
    C, ws, pos = cross(c, k)
    c.rel([("w", ws["S"], "from"), ("n", C, "via"), ("w", ws["E"], "to")], {"type": "restriction", "restriction": kind})
    rcases.append((pos, [("S", "E")], no_only, typ, kind))
    k += 1
extra = [
    ({"type": "restriction", "restriction": "no_left_turn", "except": "motorcar"}, None, "except motorcar"),
    ({"type": "restriction", "restriction": "no_left_turn", "except": "psv;motor_vehicle"}, None, "except motor_vehicle"),
    ({"type": "restriction", "restriction": "no_left_turn", "except": "bicycle"}, "kept", "except bicycle"),
    ({"type": "restriction", "restriction:conditional": "no_left_turn @ (07:00-09:00)"}, None, "conditional only"),
    ({"type": "restriction", "restriction": "no_left_turn", "day_on": "Monday"}, None, "day_on"),
    ({"type": "restriction", "restriction:motorcar": "no_left_turn"}, "kept", "restriction:motorcar"),
    ({"type": "restriction", "restriction:motor_vehicle": "no_left_turn"}, "kept", "restriction:motor_vehicle"),
    ({"type": "restriction", "restriction:hgv": "no_left_turn"}, None, "restriction:hgv only"),
    ({"type": "restriction", "restriction": "no_left_turn", "restriction:motorcar": "only_straight_on"}, "only3",
     "motorcar beats plain"),
    ({"type": "restriction", "restriction": "give_way"}, None, "unknown value"),
    ({"type": "multipolygon", "restriction": "no_left_turn"}, None, "not type=restriction"),
]
for (tags, exp, what) in extra:
    C, ws, pos = cross(c, k)
    c.rel([("w", ws["S"], "from"), ("n", C, "via"), ("w", ws["E"], "to")], tags)
    rcases.append((pos, [("S", "E")] if exp else [], "only" if exp == "only3" else "no", 3 if exp == "only3" else 1, what))
    k += 1
# a missing member (a way the extract does not hold), a from way that is not a road
C, ws, pos = cross(c, k); k += 1
c.rel([("w", 999999, "from"), ("n", C, "via"), ("w", ws["E"], "to")], {"type": "restriction", "restriction": "no_left_turn"})
rcases.append((pos, [], "no", 1, "missing from way"))
C, ws, pos = cross(c, k); k += 1
foot = c.way([c.node(pos["C"][0] - 0.0005, pos["C"][1] + 0.0005), C], {"highway": "footway"})
c.rel([("w", foot, "from"), ("n", C, "via"), ("w", ws["E"], "to")], {"type": "restriction", "restriction": "no_left_turn"})
rcases.append((pos, [], "no", 1, "from way not a road"))
# no_entry with several from ways
C, ws, pos = cross(c, k); k += 1
c.rel([("w", ws["S"], "from"), ("w", ws["W"], "from"), ("n", C, "via"), ("w", ws["E"], "to")],
      {"type": "restriction", "restriction": "no_entry"})
rcases.append((pos, [("S", "E"), ("W", "E")], "no", 5, "no_entry several from"))
# no_exit with several to ways
C, ws, pos = cross(c, k); k += 1
c.rel([("w", ws["S"], "from"), ("n", C, "via"), ("w", ws["E"], "to"), ("w", ws["N"], "to")],
      {"type": "restriction", "restriction": "no_exit"})
rcases.append((pos, [("S", "E"), ("S", "N")], "no", 6, "no_exit several to"))
# a via way: skipped, counted
C, ws, pos = cross(c, k); k += 1
c.rel([("w", ws["S"], "from"), ("w", ws["N"], "via"), ("w", ws["E"], "to")], {"type": "restriction", "restriction": "no_left_turn"})
rcases.append((pos, [], "no", 1, "via way"))
# two via nodes: skipped
C, ws, pos = cross(c, k); k += 1
c.rel([("w", ws["S"], "from"), ("n", C, "via"), ("n", C + 1, "via"), ("w", ws["E"], "to")],
      {"type": "restriction", "restriction": "no_left_turn"})
rcases.append((pos, [], "no", 1, "two via nodes"))
# a via node in the middle of a straight way (from and to the same way): u-turn there
lat, lon = -40.0 + k * 0.01, 175.0; k += 1
A_ = c.node(lat, lon); M = c.node(lat, lon + 0.001); B_ = c.node(lat, lon + 0.002)
wid = c.way([A_, M, B_], {"highway": "residential"})
c.rel([("w", wid, "from"), ("n", M, "via"), ("w", wid, "to")], {"type": "restriction", "restriction": "no_u_turn"})
mid_case = ((lat, lon + 0.001), "no_u_turn mid-way")
# a oneway from way that leaves the via node: no edge arrives, nothing kept
C, ws, pos = cross(c, k); k += 1
for (wid2, refs, tags) in c.ways:
    if wid2 == ws["N"]:
        tags["oneway"] = "yes"
c.rel([("w", ws["N"], "from"), ("n", C, "via"), ("w", ws["E"], "to")], {"type": "restriction", "restriction": "no_left_turn"})
rcases.append((pos, [], "no", 1, "from way only leaves the via"))
c.run()
t.ok(c.rc == 0, "i15 import rc %s %s" % (c.rc, c.stderr))
done_line = [l for l in c.stdout.splitlines() if l.startswith("done ")]
t.ok(done_line and '"via_way_skipped":1' in done_line[0], "I15 via_way_skipped 1: %s" % done_line)
nodes_by_pos = {(v["lat"], v["lon"]): n for n, v in c.g["nodes"].items()}


def edge_ends(e):
    p = c.g["pieces"][e >> 1]
    sh = p["shape"] if (e & 1) == 0 else list(reversed(p["shape"]))
    return sh[0], sh[-1]


kept_rel = 0
for (pos, pairs, no_only, typ, what) in rcases:
    Cn = nodes_by_pos.get((e7(pos["C"][0]), e7(pos["C"][1])))
    rs = [r for r in c.g["restr"] if r["node"] == Cn]
    got = set()
    ok = True
    for r in rs:
        fs, fe = edge_ends(r["from"])
        ts, te = edge_ends(r["to"])
        arm_from = [a for a in "NSEW" if (e7(pos[a][0]), e7(pos[a][1])) == fs]
        arm_to = [a for a in "NSEW" if (e7(pos[a][0]), e7(pos[a][1])) == te]
        if fe != (e7(pos["C"][0]), e7(pos["C"][1])) or ts != fe or not arm_from or not arm_to:
            ok = False
        else:
            got.add((arm_from[0], arm_to[0]))
        if r["only"] != (no_only == "only") or r["type"] != typ:
            ok = False
    if pairs:
        kept_rel += 1
    flag = Cn is not None and bool(c.g["nodes"][Cn]["flags"] & 128)
    t.ok(ok and got == set(pairs) and flag == bool(pairs), "I15 %s: want %s, got %s (%s)" % (what, pairs, got, rs))
# the mid-way u-turn: the via node is a graph node; the u-turns there are forbidden
M_n = nodes_by_pos.get((e7(mid_case[0][0]), e7(mid_case[0][1])))
rs = [r for r in c.g["restr"] if r["node"] == M_n]
# rule I15 (a) as amended - from = to passing through the via is left out (counted),
# the via node is still made a graph node
t.ok(M_n is not None and len(rs) == 0, "I15 %s: via made a graph node, no restriction: %s" % (mid_case[1], rs))
t.ok(c.g["head"]["restrictions"] == kept_rel, "I15 restrictions kept %d, file says %d" % (kept_rel, c.g["head"]["restrictions"]))

# ---------------------------------------------------------------- I16 driving side
import math  # noqa: E402


def ring(c, lat, lon, cw, tags, n=8):
    ids = []
    for j in range(n):
        a = 2 * math.pi * j / n * (-1 if cw else 1)
        ids.append(c.node(lat + 0.0003 * math.sin(a), lon + 0.0003 * math.cos(a)))
    ids.append(ids[0])
    c.way(ids, tags)


for (name, rings, want) in [
    ("i16_cw", [(True, {})], 1), ("i16_ccw", [(False, {})], 0), ("i16_none", [], 0),
    ("i16_major_cw", [(True, {}), (True, {}), (False, {})], 1),
    ("i16_major_ccw", [(True, {}), (False, {}), (False, {})], 0),
    ("i16_tie", [(True, {}), (False, {})], 0),
    ("i16_reversed", [(False, {"oneway": "-1"})], 1),     # drawn counter-clockwise, driven clockwise
    ("i16_two_way", [(True, {"oneway": "no"})], 0),      # no direction: no evidence
    ("i16_circular", [(True, {"junction": "circular"})], 0),
]:
    c = Case(name)
    line(c, 0, {"highway": "residential"})
    for j, (cw, extra_tags) in enumerate(rings):
        tags = {"highway": "primary", "junction": "roundabout"}
        tags.update(extra_tags)
        ring(c, -39.0 + j * 0.01, 176.0, cw, tags)
    c.run()
    t.ok(c.rc == 0 and c.g["head"]["left"] == want, "I16 %s: left %d, got %s" % (name, want, c.g and c.g["head"]))
    t.ok(c.rc == 0 and ('"left":true' if want else '"left":false') in c.stdout, "I16 %s: the done line" % name)

# every file of this test passes roads_check
sys.exit(t.summary("t_tags"))
