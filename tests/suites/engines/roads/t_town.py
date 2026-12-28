# A made-up town (about 5,000 pieces, one-way streets, a motorway, winding roads): the reader's nearest() against
# brute force, searches from random nodes, random calls of every reader function (roads_check).
import math
import os
import random
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from harness import CHECK, Case, T  # noqa: E402
import subprocess  # noqa: E402

t = T()
rnd = random.Random(7)
c = Case("town")
N = 48
at = {}
for i in range(N):
    for j in range(N):
        at[i, j] = c.node(-41 + 0.0012 * i + rnd.uniform(-3e-4, 3e-4), 174 + 0.0016 * j + rnd.uniform(-4e-4, 4e-4))
KINDS = ["residential", "residential", "tertiary", "secondary", "primary", "service"]
for i in range(N):
    for refs in ([at[i, j] for j in range(N)], [at[j, i] for j in range(N)]):
        tags = {"highway": rnd.choice(KINDS), "name": "Road %d" % rnd.randrange(60)}
        if rnd.random() < 0.3:
            tags["oneway"] = rnd.choice(["yes", "-1"])
        c.way(refs, tags)
for k in range(40):       # winding roads across the grid, joined to it at both ends
    lat, lon = -41 + 0.0012 * rnd.randrange(N), 174 + 0.0016 * rnd.randrange(N)
    mid = [c.node(lat + 0.004 * math.sin(s / 6 + k), lon + 0.0004 * s) for s in range(40)]
    c.way([at[rnd.randrange(N), rnd.randrange(N)]] + mid + [at[rnd.randrange(N), rnd.randrange(N)]], {"highway": "unclassified"})
c.way([c.node(-40.99 + 0.0004 * s, 173.98 + 0.002 * s) for s in range(80)], {"highway": "motorway", "ref": "1"})
c.run(per_block=2000)
t.ok(c.rc == 0 and len(c.g["pieces"]) > 4000, "the town is imported: rc %s, %s pieces" % (c.rc, c.g and len(c.g["pieces"])))
for args in (["--nearest", "1500", "7"], ["--search", "8", "5", "3"], ["--search", "1", "0", "5"], ["--queries", "20000", "9"]):
    p = subprocess.run([CHECK, c.out] + args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=600)
    text = p.stdout.decode("utf-8", "replace").strip()
    print("  %s: %s" % (" ".join(args), text[-300:]))
    t.ok(p.returncode == 0, "roads_check %s: exit code %d: %s" % (" ".join(args), p.returncode, text[-300:]))
sys.exit(t.summary("t_town"))
