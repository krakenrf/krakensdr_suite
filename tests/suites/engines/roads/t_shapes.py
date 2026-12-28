# Test 2: shapes of the graph (rule F8) and any order of the extract (rule I9).
import os
import random
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from harness import Case, T, e7, run_import, WORK, IMP  # noqa: E402
import mkpbf  # noqa: E402

t = T()
R = {"highway": "residential"}


def P(lat, lon):
    return (e7(lat), e7(lon))


def node_at(c, lat, lon):
    return [n for n, v in c.g["nodes"].items() if (v["lat"], v["lon"]) == P(lat, lon)]


def outs(c, n):
    return [p for p in c.g["pieces"] if p["a"] == n and p["dirs"] & 1] + \
           [p for p in c.g["pieces"] if p["b"] == n and p["dirs"] & 2]


# 1 a crossing without a shared node (a bridge): no graph node there
c = Case("sh_bridge")
W = c.node(-41.0, 174.0); E = c.node(-41.0, 174.002)
S = c.node(-41.001, 174.001); N = c.node(-40.999, 174.001)
c.way([W, E], R); c.way([S, N], dict(R, bridge="yes"))
c.run()
t.ok(c.rc == 0 and len(c.g["pieces"]) == 2 and len(c.g["nodes"]) == 4 and not node_at(c, -41.0, 174.001),
     "bridge: 2 pieces 4 nodes, none at the crossing")

# 2 a shared node: a graph node with four roads
c = Case("sh_shared")
W = c.node(-41.0, 174.0); X = c.node(-41.0, 174.001); E = c.node(-41.0, 174.002)
S = c.node(-41.001, 174.001); N = c.node(-40.999, 174.001)
c.way([W, X, E], R); c.way([S, X, N], R)
c.run()
x = node_at(c, -41.0, 174.001)
t.ok(c.rc == 0 and len(c.g["pieces"]) == 4 and len(c.g["nodes"]) == 5 and len(x) == 1 and len(outs(c, x[0])) == 4,
     "shared node: 4 pieces 5 nodes, 4 roads out of the crossing")

# 3 a way that meets itself (a lollipop A B C D B)
c = Case("sh_self")
A = c.node(-41.0, 174.0); B = c.node(-41.0, 174.001); C = c.node(-41.0, 174.002)
D = c.node(-40.999, 174.0015)
c.way([A, B, C, D, B], R)
c.run()
b = node_at(c, -41.0, 174.001)
loop = [p for p in c.g["pieces"] if p["a"] == p["b"]]
t.ok(c.rc == 0 and len(c.g["nodes"]) == 2 and len(c.g["pieces"]) == 2 and len(b) == 1 and len(loop) == 1 and
     loop[0]["a"] == b[0] and len(loop[0]["shape"]) == 4, "self-meeting way: node at B, a loop piece B C D B")

# 4 a closed roundabout ring, alone and with an entry road
c = Case("sh_ring")
ring = [c.node(-41.0 + 0.0003 * s, 174.0 + 0.0003 * co) for (s, co) in
        [(0, 1), (-0.7, 0.7), (-1, 0), (-0.7, -0.7), (0, -1), (0.7, -0.7), (1, 0), (0.7, 0.7)]]
c.way(ring + [ring[0]], {"highway": "primary", "junction": "roundabout"})
c.run()
t.ok(c.rc == 0 and len(c.g["nodes"]) == 1 and len(c.g["pieces"]) == 1 and c.g["pieces"][0]["a"] == c.g["pieces"][0]["b"]
     and len(c.g["pieces"][0]["shape"]) == 9 and c.g["pieces"][0]["dirs"] == 1 and c.g["pieces"][0]["flags"] & 1,
     "a ring alone: one node, one one-way loop piece of 9 points")
c2 = Case("sh_ring_entry")
c2.nodes, c2.ways = list(c.nodes), list(c.ways)
c2.nid, c2.wid = c.nid, c.wid
far = c2.node(-41.0, 174.003)
c2.way([ring[2] if False else ring[0], far], R)   # entry at the ring's first node
q = c2.node(-41.0 - 0.0006, 174.0)
c2.way([ring[2], q], R)                            # and one at the third node
c2.run()
t.ok(c2.rc == 0 and len(c2.g["nodes"]) == 4 and len(c2.g["pieces"]) == 4 and
     len([p for p in c2.g["pieces"] if p["flags"] & 1]) == 2, "a ring with two roads in: cut in two pieces")

# 5 two ways between the same two nodes: never merged
c = Case("sh_twin_ways")
A = c.node(-41.0, 174.0); B = c.node(-41.0, 174.002)
M1 = c.node(-40.9995, 174.001); M2 = c.node(-41.0005, 174.001)
c.way([A, M1, B], R); c.way([A, M2, B], R)
c.way([A, B], R)   # and a third, straight
c.run()
t.ok(c.rc == 0 and len(c.g["nodes"]) == 2 and len(c.g["pieces"]) == 3, "three ways between two nodes: three pieces")

# 6 a way cut at the extract's border
c = Case("sh_cut")
A = c.node(-41.0, 174.0); B = c.node(-41.0, 174.001); C = c.node(-41.0, 174.003); D = c.node(-41.0, 174.004)
X = 777777   # not in the extract
c.way([A, B, X, C, D], R)
E1 = c.node(-41.01, 174.0); E2 = c.node(-41.01, 174.001)
c.way([X + 1, E1, E2], R)              # missing first node
c.way([X + 2, X + 3], R)              # no node there at all
F1 = c.node(-41.02, 174.0)
c.way([X + 4, F1, X + 5], R)          # one node left
c.run()
ab = c.pieces_at((-41.0, 174.0), (-41.0, 174.001))
cd = c.pieces_at((-41.0, 174.003), (-41.0, 174.004))
t.ok(c.rc == 0 and len(c.g["pieces"]) == 3 and len(ab) == 1 and len(cd) == 1 and len(ab[0]["shape"]) == 2 and
     not node_at(c, -41.02, 174.0), "a way cut at a missing node: two pieces; one node left: none")

# 7 a way with one node; the same node twice
c = Case("sh_one")
A = c.node(-41.0, 174.0); B = c.node(-41.0, 174.001)
c.way([A], R); c.way([B, B], R)
c.run()
t.ok(c.rc == 3 and "error " in c.stdout and not os.path.exists(c.out), "only one-node ways: exit 3, no file: %s" % c.stdout)
c = Case("sh_dup")
A = c.node(-41.0, 174.0); B = c.node(-41.0, 174.001); C = c.node(-41.0, 174.002)
c.way([A, B, B, C], R)
c.run()
t.ok(c.rc == 0 and len(c.g["pieces"]) == 1 and len(c.g["pieces"][0]["shape"]) == 3,
     "the same node twice in a row counts once: %s" % (c.g and c.g["pieces"]))

# 8 an attribute change in the middle of a road (two ways end to end)
c = Case("sh_attr")
A = c.node(-41.0, 174.0); B = c.node(-41.0, 174.001); C = c.node(-41.0, 174.002)
D = c.node(-41.0, 174.003); E = c.node(-41.0, 174.004)
c.way([A, B, C], dict(R, maxspeed="50")); c.way([C, D, E], dict(R, maxspeed="80"))
c.run()
cn = node_at(c, -41.0, 174.002)
sp = sorted(p["speed"] for p in c.g["pieces"])
t.ok(c.rc == 0 and len(cn) == 1 and sp == [50, 80] and not node_at(c, -41.0, 174.001),
     "attribute change: a graph node there, pieces 50 and 80")

# 9 a barrier in the middle of a way
c = Case("sh_barrier")
A = c.node(-41.0, 174.0); B = c.node(-41.0, 174.001, {"barrier": "bollard"}); C = c.node(-41.0, 174.002)
c.way([A, B, C], R)
c.run()
bn = node_at(c, -41.0, 174.001)
t.ok(c.rc == 0 and len(bn) == 2 and len(c.g["pieces"]) == 2 and
     all(len(outs(c, n)) == 1 for n in bn), "barrier mid-way: two dead ends at the barrier")

# 10 a traffic light mid-way: a graph node, still connected
c = Case("sh_signal")
A = c.node(-41.0, 174.0); B = c.node(-41.0, 174.001, {"highway": "traffic_signals"}); C = c.node(-41.0, 174.002)
c.way([A, B, C], R)
c.run()
bn = node_at(c, -41.0, 174.001)
t.ok(c.rc == 0 and len(bn) == 1 and len(outs(c, bn[0])) == 2, "signals mid-way: a graph node with two roads")

# ---------------------------------------------------------------- I9: any order
rnd = random.Random(7)
nodes, ways, rels = [], [], []
nid = 1
grid = {}
for i in range(24):
    for j in range(24):
        tags = {}
        r = rnd.random()
        if r < 0.03: tags = {"highway": "traffic_signals"}
        elif r < 0.05: tags = {"barrier": "gate"}
        elif r < 0.06: tags = {"barrier": "bollard"}
        elif r < 0.07: tags = {"highway": "motorway_junction", "ref": str(i * 24 + j), "name": "Exit %d" % j}
        grid[(i, j)] = nid
        nodes.append((nid, -41.0 + i * 0.0011 + rnd.random() * 1e-4, 174.0 + j * 0.0013 + rnd.random() * 1e-4, tags))
        nid += 1
# untagged nodes no road uses
for k in range(300):
    nodes.append((nid, -41.5 + rnd.random(), 174.5 + rnd.random(), {}))
    nid += 1
wid = 1
classes = ["residential", "primary", "service", "track", "tertiary", "motorway", "footway", "unclassified"]
for i in range(24):
    for j0 in range(0, 24, 6):
        tags = {"highway": rnd.choice(classes), "name": "Street %d" % rnd.randrange(30)}
        if rnd.random() < 0.3: tags["oneway"] = rnd.choice(["yes", "-1"])
        if rnd.random() < 0.3: tags["maxspeed"] = rnd.choice(["50", "30 mph", "none", "walk"])
        refs = [grid[(i, j)] for j in range(j0, min(24, j0 + 7))]
        if rnd.random() < 0.05: refs.insert(2, 999999)   # a missing node
        ways.append((wid, refs, tags)); wid += 1
for j in range(24):
    for i0 in range(0, 24, 8):
        tags = {"highway": rnd.choice(classes)}
        if rnd.random() < 0.2: tags["access"] = rnd.choice(["private", "no", "destination"])
        ways.append((wid, [grid[(i, j)] for i in range(i0, min(24, i0 + 9))], tags)); wid += 1
ring_ids = []
for k in range(6):
    ring_ids.append(nid)
    nodes.append((nid, -41.1 + 0.0003 * (k % 2), 174.1 + 0.0004 * k, {})); nid += 1
ways.append((wid, ring_ids + [ring_ids[0]], {"highway": "primary", "junction": "roundabout"})); wid += 1
# restrictions at grid crossings
rid = 1
for k in range(40):
    # rule I15 (a) keeps only member ways that end at the via - the crossings where
    # the grid's ways end (rows 8 / 16, columns 6 / 12 / 18), not those they pass through
    i, j = rnd.choice([8, 16]), rnd.choice([6, 12, 18])
    via = grid[(i, j)]
    users = [w for w in ways if via in w[1]]
    if len(users) < 2:
        continue
    a, b = rnd.sample(users, 2)
    rels.append((rid, [("w", a[0], "from"), ("n", via, "via"), ("w", b[0], "to")],
                 {"type": "restriction", "restriction": rnd.choice(["no_left_turn", "only_straight_on", "no_u_turn", "no_right_turn"])}))
    rid += 1
rels.append((rid, [("w", 1, "from"), ("w", 2, "via"), ("w", 3, "to")], {"type": "restriction", "restriction": "no_left_turn"}))

variants = [
    ("sorted_dense", dict(sorted_flag=True, order="sorted", dense=True, per_block=50)),
    ("sorted_plain", dict(sorted_flag=True, order="sorted", dense=False, per_block=37)),
    ("sorted_raw", dict(sorted_flag=True, order="sorted", dense=True, per_block=50, compress="raw")),
    ("one_block_each", dict(sorted_flag=True, order="sorted", dense=True, per_block=100000)),
    ("unsorted_shuffle", dict(sorted_flag=False, order="shuffle", dense=True, per_block=29, seed=3)),
    ("unsorted_relfirst", dict(sorted_flag=False, order="relfirst", dense=False, per_block=41)),
    ("unsorted_mixed", dict(sorted_flag=False, order="mixed", dense=True, per_block=23)),
    ("lying_sorted_shuffle", dict(sorted_flag=True, order="shuffle", dense=True, per_block=31, seed=5)),
    ("lying_sorted_reverse", dict(sorted_flag=True, order="reverse", dense=True, per_block=31)),
    ("lying_sorted_mixed", dict(sorted_flag=True, order="mixed", dense=False, per_block=19)),
]
outs_ = {}
for (name, kw) in variants:
    pbf = os.path.join(WORK, "ord_%s.osm.pbf" % name)
    out = os.path.join(WORK, "ord_%s.kroads" % name)
    mkpbf.write(pbf, nodes, ways, rels, **kw)
    env = dict(os.environ, KRAKEN_ROADS_STATS="1")
    rc, so, se = run_import(pbf, out, ["--name", "order", "--mem-mb", "64"], env=env)
    path = [l for l in so.splitlines() if l.startswith("stat path=")]
    outs_[name] = (rc, out, path[0] if path else "")
    t.ok(rc == 0, "I9 %s: rc %d %s %s" % (name, rc, so[-200:], se[-200:]))
ref = open(outs_["sorted_dense"][1], "rb").read()


def same(a, b):
    if len(a) != len(b):
        return False
    for i in range(len(a)):
        if a[i] != b[i] and not (24 <= i <= 31 or 124 <= i <= 127):
            return False
    return True


from harness import dump  # noqa: E402


def canon(path):
    """the graph by positions: independent of node / piece numbering"""
    g = dump(path)
    nodes = sorted((v["lat"], v["lon"], v["flags"], v["exit"] or ("", "")) for v in g["nodes"].values())
    pcs = sorted((tuple(p["shape"]), p["len"], p["dirs"], p["cls"], p["speed"], p["flags"], p["name"], p["ref"],
                  p["dest"], p["destref"]) for p in g["pieces"])
    def ends(e):
        sh = g["pieces"][e >> 1]["shape"]
        return tuple(sh if e % 2 == 0 else list(reversed(sh)))
    rs = sorted(((g["nodes"][r["node"]]["lat"], g["nodes"][r["node"]]["lon"]), ends(r["from"]), ends(r["to"]),
                 r["only"], r["type"]) for r in g["restr"])
    return (g["head"], nodes, pcs, rs)


cref = canon(outs_["sorted_dense"][1])
# the same way order: the same bytes; another order: the same graph
for name in ("sorted_plain", "sorted_raw", "one_block_each"):
    if outs_[name][0] == 0:
        t.ok(same(ref, open(outs_[name][1], "rb").read()), "I9 %s: the same road file as sorted_dense" % name)
for name, (rc, out, path) in outs_.items():
    if rc == 0:
        t.ok(canon(out) == cref, "I9 %s: the same graph as sorted_dense" % name)
t.ok(len(cref[2]) > 500 and len(cref[3]) > 10 and cref[0]["left"] in (0, 1),
     "I9 the order test has a real graph: %d pieces, %d restrictions" % (len(cref[2]), len(cref[3])))
t.ok("path=fast restart=0" in outs_["sorted_dense"][2], "I9 sorted: the fast path: %s" % outs_["sorted_dense"][2])
t.ok("path=slow" in outs_["unsorted_shuffle"][2], "I9 unsorted: the slow path: %s" % outs_["unsorted_shuffle"][2])
t.ok("restart=1" in outs_["lying_sorted_shuffle"][2], "I9 a false sort flag: restarted: %s" % outs_["lying_sorted_shuffle"][2])
ok_rc = subprocess.run([os.environ.get("CHECK", os.path.join(os.path.dirname(IMP), "check_opt")), outs_["sorted_dense"][1]],
                       capture_output=True).returncode
t.ok(ok_rc == 0, "I9 roads_check on the order test's file")
sys.exit(t.summary("t_shapes"))
