# Shared helpers of the road importer tests: IMP, CHECK, WORK = the importer, roads_check, a scratch folder.
import os
import re
import subprocess
import sys

S = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, S)
import mkpbf  # noqa: E402

IMP = os.environ.get("IMP", os.path.join(S, "bin", "imp_opt"))
CHECK = os.environ.get("CHECK", os.path.join(S, "bin", "check_opt"))
WORK = os.environ.get("WORK", os.path.join(S, "work"))
CHECKED = []   # (case name, roads_check rc) of every imported case
os.makedirs(WORK, exist_ok=True)


def run_import(pbf, out, extra=(), env=None, timeout=600):
    tmp = out + ".tmpdir"
    os.makedirs(tmp, exist_ok=True)
    cmd = [IMP, "--roads-import", pbf, out, "--tmp", tmp] + list(extra)
    p = subprocess.run(cmd, capture_output=True, timeout=timeout, env=env)
    return p.returncode, p.stdout.decode("utf-8", "replace"), p.stderr.decode("utf-8", "replace")


def check(path):
    p = subprocess.run([CHECK, path], capture_output=True, timeout=600)
    return p.returncode, p.stdout.decode("utf-8", "replace")


def dump(path):
    p = subprocess.run([CHECK, path, "--dump"], capture_output=True, timeout=600)
    out = p.stdout.decode("utf-8", "replace")
    g = {"nodes": {}, "pieces": [], "restr": [], "head": {}}
    for line in out.splitlines():
        if line.startswith("left "):
            t = line.split()
            g["head"] = {t[i]: int(t[i + 1]) for i in range(0, len(t), 2)}
        elif line.startswith("N "):
            m = re.match(r'N (\d+) (-?\d+) (-?\d+) (-?\d+)(?: exit "(.*)" "(.*)")?$', line)
            g["nodes"][int(m.group(1))] = {"lat": int(m.group(2)), "lon": int(m.group(3)), "flags": int(m.group(4)),
                                           "exit": (m.group(5), m.group(6)) if m.group(5) is not None else None}
        elif line.startswith("P "):
            m = re.match(r'P (\d+) (\d+) (\d+) len (\d+) dirs (\d+) class (\d+) speed (-?\d+) flags (\d+) '
                         r'name "(.*)" ref "(.*)" dest "(.*)" destref "(.*)" shape(.*)$', line)
            pts = [tuple(int(x) for x in s.split(",")) for s in m.group(13).split()]
            g["pieces"].append({"p": int(m.group(1)), "a": int(m.group(2)), "b": int(m.group(3)), "len": int(m.group(4)),
                                "dirs": int(m.group(5)), "cls": int(m.group(6)), "speed": int(m.group(7)),
                                "flags": int(m.group(8)), "name": m.group(9), "ref": m.group(10), "dest": m.group(11),
                                "destref": m.group(12), "shape": pts})
        elif line.startswith("R "):
            t = line.split()
            g["restr"].append({"node": int(t[1]), "from": int(t[3]), "to": int(t[5]), "only": t[6] == "only",
                               "type": int(t[7])})
    return g


def e7(x):
    return int(round(x * 1e7))


class Case:
    """one small extract: nodes on a grid, ways and relations, imported and dumped"""

    def __init__(self, name):
        self.name = name
        self.nodes = []
        self.ways = []
        self.rels = []
        self.nid = 1000
        self.wid = 5000
        self.rid = 9000

    def node(self, lat, lon, tags=None, nid=None):
        if nid is None:
            self.nid += 1
            nid = self.nid
        self.nodes.append((nid, lat, lon, tags or {}))
        return nid

    def way(self, refs, tags, wid=None):
        if wid is None:
            self.wid += 1
            wid = self.wid
        self.ways.append((wid, list(refs), tags))
        return wid

    def rel(self, members, tags):
        self.rid += 1
        self.rels.append((self.rid, members, tags))
        return self.rid

    def run(self, **kw):
        extra = kw.pop("extra", [])
        pbf = os.path.join(WORK, self.name + ".osm.pbf")
        out = os.path.join(WORK, self.name + ".kroads")
        for f in (out,):
            if os.path.exists(f):
                os.remove(f)
        mkpbf.write(pbf, self.nodes, self.ways, self.rels, **kw)
        rc, so, se = run_import(pbf, out, extra)
        self.rc, self.stdout, self.stderr = rc, so, se
        self.out = out
        self.g = dump(out) if rc == 0 else None
        if rc == 0:
            crc, cout = check(out)
            self.check_rc, self.check_out = crc, cout
            CHECKED.append((self.name, crc))
        return self

    # pieces whose shape contains these positions (lat, lon in degrees), in this order
    def pieces_at(self, *pts):
        want = [(e7(a), e7(b)) for (a, b) in pts]
        res = []
        for p in self.g["pieces"]:
            sh = p["shape"]
            if all(w in sh for w in want):
                res.append(p)
        return res


class T:
    def __init__(self):
        self.n = 0
        self.fails = []

    def ok(self, cond, what):
        self.n += 1
        if not cond:
            self.fails.append(what)
            print("FAIL", what)

    def summary(self, name):
        bad = [n for (n, rc) in CHECKED if rc != 0]
        self.ok(not bad, "roads_check failed on %s" % bad)
        line = "%s: %d checks, %d failed" % (name, self.n, len(self.fails))
        print(line)
        return 0 if not self.fails else 1
