#!/usr/bin/env python3
"""4.2: the Remote Script's set graph (routing, effective solo, L_up per instance) on a fake Live. CI step.
Usage: python tests/live/test_rs_graph.py"""
import importlib.util
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


rs = load("am_rs", os.path.join(ROOT, "live", "AutoMalign", "__init__.py"))
mock = load("mock_live", os.path.join(HERE, "mock_live.py"))


def dev(name, link=0, latency_idx=0):
    d = mock.Dev(name)
    d.parameters[1].value = link / 100000.0  # Link ID
    d.parameters[2].value = latency_idx      # 0 / 1024 / 4096
    if not link:
        d.parameters[1].name = "Gain"
    return d


class Fake(rs._Graph):
    _kind, _latency, _link_id = staticmethod(rs.AutoMalign._kind), staticmethod(rs.AutoMalign._latency), staticmethod(rs.AutoMalign._link_id)

    def __init__(self, song):
        self._song = song

    def song(self):
        return self._song


fails = []


def check(what, got, want):
    ok = got == want
    print("%s %s: %r%s" % ("ok  " if ok else "FAIL", what, got, "" if ok else " (want %r)" % want))
    if not ok:
        fails.append(what)


def build():
    s = mock.Song()
    s.tracks = []
    s.create_return_track()  # A-Return
    for n in ("A", "B", "C"):
        s.create_audio_track(-1)
        s.tracks[-1].name = n
    s.group_tracks(s.tracks[0:2])  # G = A + B
    s.tracks[0].name = "G"
    for t in s.tracks:
        if t.group is not None:
            t.output_routing_type = mock.RT("G")
    A, B, C, G, R, M = s.tracks[1], s.tracks[2], s.tracks[3], s.tracks[0], s.return_tracks[0], s.master_track
    A.devices = [dev("Auto Malign ARA", 101)]
    B.devices = [dev("Probe4", 0, 2), dev("Auto Malign ARA", 102)]          # 4096 in front
    C.devices = [dev("Auto Malign ARA", 103), dev("Probe4", 0, 1)]          # 1024 after
    G.devices = [dev("Probe4", 0, 1), dev("Auto Malign ARA", 104)]          # bus: 1024 in front
    R.devices = [dev("Auto Malign ARA", 105)]
    M.devices = [dev("Auto Malign ARA", 106)]
    A.mixer_device.sends[0].value = 0.5
    return s, (A, B, C, G, R, M)


s, (A, B, C, G, R, M) = build()
f = Fake(s)
g = f._graph()
nodes = dict((n["n"], n) for n in g["nodes"])
lup = dict((i["id"], i["lup"]) for n in g["nodes"] for i in n["inst"])
check("parents", [nodes[x]["p"] for x in ("A", "B", "C", "G", "A-Return")], ["t0", "t0", "main", "main", "main"])
check("L_up A (first device)", lup[101], 0)
check("L_up B (Probe4 4096 in front)", lup[102], 4096)
check("L_up C (latency after the instance does not count)", lup[103], 0)
check("L_up G (children max 4096 + 1024 in front)", lup[104], 4096 + 1024)
check("L_up Return (all tracks: max out = G 5120)", lup[105], 5120)
check("L_up Main (max of G 5120, C 1024, Return 5120)", lup[106], 5120)
rs.RETURN_CHILDREN = "sending"
g2 = f._graph()
check("L_up Return (only sending tracks: A = 0)", [i["lup"] for n in g2["nodes"] for i in n["inst"] if i["id"] == 105][0], 0)
rs.RETURN_CHILDREN = "all"

check("return to Main: compensated", [n.get("nc") for n in g["nodes"] if n["k"] == "return"], [0])
R.mixer_device.sends[0].value = 0.3  # its own send on
check("return with its own sends on: NOT compensated", [n.get("nc") for n in f._graph()["nodes"] if n["k"] == "return"], [1])
R.mixer_device.sends[0].value = 0.0
check("anySolo off", g["anySolo"], 0)
G.solo = True
g = f._graph()
es = dict((n["n"], n.get("es")) for n in g["nodes"])
check("solo G -> A, B, G effective", [es["A"], es["B"], es["G"], es["C"], es["A-Return"]], [1, 1, 1, 0, 0])
check("anySolo on", g["anySolo"], 1)
G.solo = False
A.solo = True
g = f._graph()
es = dict((n["n"], n.get("es")) for n in g["nodes"])
check("solo A -> only A", [es["A"], es["B"], es["G"]], [1, 0, 0])

text = f.graph_text(g)
print(text)
check("tree lists every instance", all(("AM#%d" % i) in text for i in range(101, 107)), True)
import json
check("one datagram", len(json.dumps(g)) < 65000, True)
print("RESULT: %d failures" % len(fails))
sys.exit(1 if fails else 0)
