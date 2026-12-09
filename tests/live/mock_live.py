#!/usr/bin/env python3
"""Offline check for 4.1b: a fake Live (minimal LOM) serving the real Remote Script command port, driven by the real
runner. Catches plan-file and command bugs before a Live round. Usage: python tests/live/mock_live.py [plan]
Manual prompts and inputs are answered automatically (inputs get this file's path)."""
import builtins
import json
import importlib.util
import os
import sys
import tempfile
import threading
import time

ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))


class P(object):  # DeviceParameter
    def __init__(self, name, lo=0.0, hi=1.0, v=0.0, items=None):
        self.name, self.min, self.max, self.value, self.value_items = name, lo, hi, v, items or []
        self.is_quantized = bool(items)

    def str_for_value(self, x):
        if self.value_items:
            return self.value_items[int(round(x))]
        return "%.2f" % x


class Dev(object):
    def __init__(self, name):
        self.name, self.class_display_name, self.can_have_chains = name, name, False
        self.parameters = [P("Device On", v=1.0), P("Link ID", v=0.123), P("Latency", 0, 2, 0, ["0", "1024", "4096"]),
                           P("Report 0 when bypassed", 0, 1, 1, ["Off", "On"]), P("Bypass", 0, 1, 0, ["Off", "On"])]

    @property
    def latency_in_samples(self):
        return 0 if self.parameters[0].value < 0.5 else int(self.parameters[2].str_for_value(self.parameters[2].value))


class RT(object):
    def __init__(self, n):
        self.display_name = n


class Track(object):
    def __init__(self, name, song):
        self.name, self.song, self.devices, self.solo, self.mute = name, song, [], False, False
        self.arrangement_clips, self.clip_slots, self.is_foldable, self.has_midi_input = [], [], False, False
        self.output_routing_type, self.group = RT("Main"), None
        self.mixer_device = type("M", (), {})()
        self.mixer_device.sends = [P("send", v=0.0) for _ in song.return_tracks]

    is_grouped = property(lambda s: s.group is not None)
    group_track = property(lambda s: s.group)
    muted_via_solo = property(lambda s: False)
    available_output_routing_types = property(lambda s: [RT("Main"), RT("Sends Only")])

    def create_audio_clip(self, path, pos):
        if not os.path.isfile(path):
            raise RuntimeError("no file")
        self.arrangement_clips.append((path, pos))


class Song(object):
    def __init__(self):
        self.return_tracks, self.tracks, self.tempo, self.is_playing, self.current_song_time = [], [], 120.0, False, 0.0
        self.tracks = [Track("1-Audio", self), Track("2-MIDI", self)]
        self.master_track = Track("Main", self)
        self.view = type("V", (), {"selected_track": None, "select_device": lambda s, d: None})()

    def create_audio_track(self, i):
        self.tracks.append(Track("%d-Audio" % (len(self.tracks) + 1), self))

    create_midi_track = create_audio_track

    def create_return_track(self):
        self.return_tracks.append(Track("%s-Return" % "ABCD"[len(self.return_tracks)], self))
        for t in self.tracks + self.return_tracks:
            t.mixer_device.sends.append(P("send"))

    def delete_track(self, i):
        del self.tracks[i]

    def delete_return_track(self, i):
        del self.return_tracks[i]

    def group_tracks(self, tracks):  # stands in for Ctrl+G (Live names the group "1-Group")
        g = Track("1-Group", self)
        g.is_foldable = True
        self.tracks.insert(self.tracks.index(tracks[0]), g)
        for t in tracks:
            t.group, t.output_routing_type = g, RT(g.name)

    def stop_playing(self):
        self.is_playing = False

    def continue_playing(self):
        self.is_playing = True


class Item(object):
    def __init__(self, name, children=()):
        self.name, self.children, self.is_folder, self.is_loadable = name, list(children), bool(children), not children


class App(object):
    def __init__(self, song):
        self.song = song
        self.browser = type("B", (), {})()
        self.browser.plugins = Item("Plug-Ins", [Item("VST3", [Item("KracKill$", [Item("Auto Malign"), Item("Auto Malign ARA"), Item("Auto Malign Probe4")])])])
        self.browser.load_item = self.load

    def load(self, item):
        self.song.view.selected_track.devices.append(Dev(item.name))

    def get_major_version(self):
        return 13

    get_minor_version = get_bugfix_version = lambda s: 0


def main():
    spec = importlib.util.spec_from_file_location("am_rs", os.path.join(ROOT, "live", "AutoMalign", "__init__.py"))
    rs = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(rs)
    song = Song()
    app = App(song)

    class Fake(rs._Graph, rs._Commands):
        _kind, _latency, _link_id = staticmethod(rs.AutoMalign._kind), staticmethod(rs.AutoMalign._latency), staticmethod(rs.AutoMalign._link_id)

        def song(self):
            return song

        def application(self):
            return app

        def log_message(self, m):
            print("LIVE LOG:", m)

        def _sample_rate(self):
            return 44100

    f = Fake()
    f._cmd_init()
    stop = []

    def loop():
        while not stop:
            f._cmd_tick()
            threading.Event().wait(0.02)
    threading.Thread(target=loop, daemon=True).start()

    runner_spec = importlib.util.spec_from_file_location("runner", os.path.join(ROOT, "tools", "live_test_runner.py"))
    runner = importlib.util.module_from_spec(runner_spec)
    runner_spec.loader.exec_module(runner)
    runner.OUT_ROOT = tempfile.mkdtemp()
    runner.time.sleep = lambda s: None  # skip waits
    runner.ARA_DIR = tempfile.mkdtemp()  # 4.4: a fake plugin test hook answers every test-cmd.json
    runner.ARA_POLL = lambda s: threading.Event().wait(0.02)

    def fake_ara():
        cmd = os.path.join(runner.ARA_DIR, "test-cmd.json")
        while not stop:
            try:
                with open(cmd, encoding="utf-8") as fh:
                    c = json.load(fh)
                os.remove(cmd)
                with open(os.path.join(runner.ARA_DIR, "test-cmd-result.json"), "w", encoding="utf-8") as fh:
                    json.dump({"id": c["id"], "fails": 0, "log": "\n".join(o["op"] + ": ok" for o in c["ops"])}, fh)
            except Exception:
                pass
            threading.Event().wait(0.02)
    threading.Thread(target=fake_ara, daemon=True).start()
    builtins.input = lambda prompt="": "y" if "[y/N]" in prompt else __file__
    plan = sys.argv[1] if len(sys.argv) > 1 else "probe4"
    p = runner.find_plan(plan)
    with open(p, encoding="utf-8") as fh:
        data = json.load(fh)
    for s in data["steps"]:  # 8 s plays -> 0.2 s
        if s.get("cmd") == "transport.play_range":
            s["args"]["seconds"] = 0.2
    r = runner.Run(data, plan, {}, False, False)
    r.quiet = True  # no clipboard / Explorer
    r.go()
    stop.append(1)
    text = open(r.summary_path, encoding="utf-8").read()
    print("\n" + text[:6000])
    errs = [l for l in r.errors if "missing" not in l]
    print("MOCK RESULT: %d errors (missing files ignored)" % len(errs))
    sys.exit(1 if errs else 0)


if __name__ == "__main__":
    main()
