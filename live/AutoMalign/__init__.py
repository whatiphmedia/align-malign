# Auto Malign control surface for Ableton Live (Live 11 / 12 / 13).
# 4.1b: also a local test-automation command port (UDP 47865, see _Commands); harmless when nothing sends to it.
#
# Tells every Auto Malign plugin how much latency sits in front of it on its track (synths, effects, racks), so
# Auto Malign can go last in the chain and still learn every track at its true song position.
#
# Install: the plugin's Pro page > Alignment > "Install for Ableton Live" copies this folder to
#   <Documents>/Ableton/User Library/Remote Scripts/AutoMalign
# then in Live: Settings > Link, Tempo & MIDI > Control Surface > "AutoMalign" (no input/output ports needed).
#
# How it finds the plugins: each Auto Malign instance publishes a random ID through its "Link ID" parameter.
# Twice a second this script walks every track's devices (including inside racks), adds up the latency of
# everything before each Auto Malign, and sends {id, latency, track} to the plugins over UDP on 127.0.0.1.
from __future__ import absolute_import
import json
import socket

try:
    from _Framework.ControlSurface import ControlSurface
except ImportError:  # very old Live
    ControlSurface = object

SCRIPT_VERSION = "4.1b.2"
PORT = 47863
CMD_PORT = 47865  # milestone 4.1b: test-automation command port (tools/live_test_runner.py)
PROBE_PORT = 47864  # milestone 4.0 probe (Auto Malign Probe4): solo via listeners + output routing
LINK_PARAM = "Link ID"


def create_instance(c_instance):
    return AutoMalign(c_instance)


# ---------------------------------------------------------------- milestone 4.1b: command port (test automation)
# Pattern after ideoforms/AbletonOSC (MIT): request/response over local UDP, every reply carries the request id.
# Our own minimal command set; no third-party code. Runs on Live's main thread (update_display, ~100 ms).
# Request:  {"id": 7, "cmd": "track.solo", "args": {"track": "A", "on": true}}
# Reply:    {"id": 7, "ok": true, "result": {...}}  or  {"id": 7, "ok": false, "error": "..."}
# Replies over ~60 kB are split: {"id": 7, "part": 0, "of": 3, "data": "<slice of the JSON reply>"}.
# Slow commands (device.load, transport.play) reply when they finish.
class _Pending(object):
    def __init__(self, poll, timeout_s):
        import time
        self.poll = poll  # () -> None while waiting, else the result dict
        self.deadline = time.time() + timeout_s


class _Commands(object):
    def _cmd_init(self):
        self._csock = None
        self._pending = []  # (req_id, addr, _Pending)
        try:
            cs = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            cs.bind(("127.0.0.1", CMD_PORT))
            cs.setblocking(False)
            self._csock = cs
        except Exception as e:  # port taken (second Live open?): automation off, everything else unaffected
            self.log_message("Auto Malign: command port %d unavailable: %s" % (CMD_PORT, e))

    def _cmd_close(self):
        try:
            if self._csock is not None:
                self._csock.close()
        except Exception:
            pass
        self._csock = None

    def _cmd_tick(self):
        import time
        if self._csock is None:
            return
        for _ in range(32):  # bounded per tick
            try:
                data, addr = self._csock.recvfrom(65535)
            except Exception:
                break
            rid = None
            try:
                req = json.loads(data.decode("utf-8"))
                rid = req.get("id")
                h = getattr(self, "_c_" + str(req.get("cmd", "")).replace(".", "_"), None)
                if h is None:
                    raise ValueError("unknown command %r" % req.get("cmd"))
                res = h(req.get("args") or {})
                if isinstance(res, _Pending):
                    self._pending.append((rid, addr, res))
                else:
                    self._reply(addr, {"id": rid, "ok": True, "result": res})
            except Exception as e:
                self._reply(addr, {"id": rid, "ok": False, "error": "%s: %s" % (type(e).__name__, e)})
        still = []
        for rid, addr, p in self._pending:
            try:
                r = p.poll()
                if r is not None:
                    self._reply(addr, {"id": rid, "ok": True, "result": r})
                elif time.time() > p.deadline:
                    self._reply(addr, {"id": rid, "ok": False, "error": "timeout in Live"})
                else:
                    still.append((rid, addr, p))
            except Exception as e:
                self._reply(addr, {"id": rid, "ok": False, "error": "%s: %s" % (type(e).__name__, e)})
        self._pending = still

    def _reply(self, addr, msg):
        s = json.dumps(msg)
        n = 60000
        try:
            if len(s) <= n:
                self._csock.sendto(s.encode("utf-8"), addr)
                return
            parts = [s[i:i + n] for i in range(0, len(s), n)]
            for i, part in enumerate(parts):
                self._csock.sendto(json.dumps({"id": msg.get("id"), "part": i, "of": len(parts), "data": part}).encode("utf-8"), addr)
        except Exception as e:
            self.log_message("Auto Malign cmd reply: %s" % e)

    # ---- lookups (by name; names must be unique in test sets; "Main" = the main track)
    def _tracks_all(self):
        song = self.song()
        return [(t, "track", i) for i, t in enumerate(song.tracks)] + \
               [(t, "return", i) for i, t in enumerate(song.return_tracks)] + [(song.master_track, "main", 0)]

    def _track(self, ref):
        if isinstance(ref, dict) and "group_of" in ref:  # the group a track sits in (after a manual Ctrl+G)
            t = self._track(ref["group_of"])
            if not t.is_grouped:
                raise ValueError("track %r is not in a group" % ref["group_of"])
            return t.group_track
        if isinstance(ref, int):
            return self.song().tracks[ref]
        if str(ref).lower() in ("main", "master"):
            return self.song().master_track
        hits = [t for t, kind, _ in self._tracks_all() if kind != "main" and t.name == ref]
        if not hits:  # Live prefixes return names with their letter ("A-Return A")
            hits = [t for t, kind, _ in self._tracks_all() if kind == "return" and t.name.split("-", 1)[-1] == ref]
        if len(hits) != 1:
            raise ValueError("track %r: %d matches" % (ref, len(hits)))
        return hits[0]

    def _device(self, a):
        t = self._track(a["track"])
        if "index" in a:
            return t, t.devices[int(a["index"])]
        name = str(a.get("device", "")).lower()
        hits = [d for d in t.devices if name in d.name.lower() or name in str(getattr(d, "class_display_name", "")).lower()]
        nth = int(a.get("nth", 0))
        if nth >= len(hits):
            raise ValueError("device %r #%d not on track %r (%d matches)" % (a.get("device"), nth, a["track"], len(hits)))
        return t, hits[nth]

    @staticmethod
    def _param(d, name):
        for p in d.parameters:
            if p.name == name:
                return p
        raise ValueError("parameter %r not on %s (has: %s)" % (name, d.name, ", ".join(p.name for p in d.parameters)[:400]))

    @staticmethod
    def _pval(p):
        out = {"name": p.name, "value": float(p.value), "min": float(p.min), "max": float(p.max)}
        try:
            out["text"] = p.str_for_value(p.value)
        except Exception:
            pass
        return out

    # ---- commands: session
    def _c_ping(self, a):
        return {"version": SCRIPT_VERSION, "live": self._live_version(), "sr": self._sample_rate()}

    def _live_version(self):
        try:
            app = self.application()
            return "%d.%d.%d" % (app.get_major_version(), app.get_minor_version(), app.get_bugfix_version())
        except Exception:
            return "?"

    def _c_set_clear(self, a):
        # Leaves one empty audio track. Refuses a set with clips (protects real work) unless force.
        song = self.song()
        if not a.get("force"):
            for t in list(song.tracks):
                n = 0
                try:
                    n += len(t.arrangement_clips)
                except Exception:
                    pass
                try:
                    n += sum(1 for cs in t.clip_slots if cs.has_clip)
                except Exception:
                    pass
                if n:
                    raise ValueError("track %r has clips: open a new Live Set first" % t.name)
        song.create_audio_track(-1)
        while len(song.tracks) > 1:
            song.delete_track(0)
        while len(song.return_tracks) > 0:
            song.delete_return_track(0)
        return {"tracks": len(song.tracks)}

    def _c_set_new_tracks(self, a):
        # {"tracks": [{"type": "audio"|"midi"|"return", "name": "A"}, ...]}; group tracks: see track.group
        song, made = self.song(), []
        for spec in a.get("tracks", []):
            kind = spec.get("type", "audio")
            if kind == "return":
                song.create_return_track()
                t = song.return_tracks[-1]
            elif kind == "midi":
                song.create_midi_track(-1)
                t = song.tracks[-1]
            elif kind == "audio":
                song.create_audio_track(-1)
                t = song.tracks[-1]
            else:
                raise ValueError("type %r (group tracks: use track.group)" % kind)
            if spec.get("name"):
                t.name = spec["name"]
            made.append(t.name)
        return {"made": made}

    def _c_track_delete(self, a):
        song, t = self.song(), self._track(a["track"])
        for i, x in enumerate(song.tracks):
            if x == t:
                song.delete_track(i)
                return {}
        for i, x in enumerate(song.return_tracks):
            if x == t:
                song.delete_return_track(i)
                return {}
        raise ValueError("can't delete %r" % a["track"])

    def _c_track_rename(self, a):
        t = self._track(a["track"])
        t.name = a["name"]
        return {"name": t.name}

    def _c_track_group(self, a):
        # The LOM has no documented "group tracks" call; try what a future Live may offer, else the runner prompts.
        song = self.song()
        for fn in ("group_tracks", "create_group_track"):
            f = getattr(song, fn, None)
            if f is not None:
                members = [self._track(n) for n in a["tracks"]]
                f(members)
                g = members[0].group_track
                if a.get("name"):
                    g.name = a["name"]
                return {"via": fn, "group": g.name}
        raise NotImplementedError("no LOM call to group tracks in this Live")

    def _c_track_route(self, a):
        t = self._track(a["track"])
        want = str(a["to"])
        for rt in t.available_output_routing_types:
            if rt.display_name == want:
                t.output_routing_type = rt
                return {"output": rt.display_name}
        raise ValueError("output %r not available (has: %s)" % (want, ", ".join(r.display_name for r in t.available_output_routing_types)))

    def _c_track_send(self, a):
        t = self._track(a["track"])
        song, idx = self.song(), a.get("send")
        if not isinstance(idx, int):
            names = [r.name for r in song.return_tracks]
            if idx not in names:
                names = [n.split("-", 1)[-1] for n in names]
            if idx not in names:
                raise ValueError("return %r not found (has: %s)" % (idx, ", ".join(names)))
            idx = names.index(idx)
        p = t.mixer_device.sends[idx]
        p.value = max(p.min, min(p.max, float(a.get("value", 0.5))))
        return {"send": idx, "value": float(p.value)}

    def _c_track_solo(self, a):
        t = self._track(a["track"])
        t.solo = bool(a.get("on", True))
        return {"solo": bool(t.solo)}

    def _c_track_mute(self, a):
        t = self._track(a["track"])
        t.mute = bool(a.get("on", True))
        return {"mute": bool(t.mute)}

    def _c_song_unsolo_all(self, a):
        for t, kind, _ in self._tracks_all():
            if kind == "main":
                continue
            try:
                t.solo = False
            except Exception:
                pass
        return {}

    # ---- commands: clips + devices
    def _c_clip_load_audio(self, a):
        # Live 12+: Track.create_audio_clip(path, position in beats) in the arrangement
        t = self._track(a["track"])
        f = getattr(t, "create_audio_clip", None)
        if f is None:
            raise NotImplementedError("Track.create_audio_clip not in this Live")
        f(str(a["path"]), float(a.get("beat", 0.0)))
        return {"clips": len(t.arrangement_clips)}

    def _browser_find(self, name):
        br = self.application().browser
        roots = [getattr(br, r, None) for r in ("plugins", "audio_effects", "instruments", "user_library")]
        queue = [(r, 0) for r in roots if r is not None]
        seen, prefix, want = 0, None, name.lower()
        while queue and seen < 20000:
            item, depth = queue.pop(0)
            seen += 1
            try:
                if item.is_loadable:
                    n = item.name.lower()
                    if n == want or n.rsplit(".", 1)[0] == want:  # exact ("X" or "X.vst3") wins
                        return item
                    if prefix is None and n.startswith(want):
                        prefix = item
                if depth == 0 or (depth < 5 and item.is_folder):
                    queue.extend((c, depth + 1) for c in item.children)
            except Exception:
                pass
        return prefix

    def _c_device_load(self, a):
        # Loads a browser item (VST3 by name, e.g. "Auto Malign Probe4") at the end of the track's chain.
        import time
        song, t = self.song(), self._track(a["track"])
        item = self._browser_find(a["name"])
        if item is None:
            raise ValueError("browser item %r not found (rescan plug-ins?)" % a["name"])
        before = len(t.devices)
        song.view.selected_track = t
        if before:
            song.view.select_device(t.devices[before - 1])
        self.application().browser.load_item(item)
        t0 = time.time()

        def poll():
            if len(t.devices) > before:
                return {"device": t.devices[-1].name, "index": len(t.devices) - 1, "ms": int((time.time() - t0) * 1000)}
            return None
        return _Pending(poll, 15.0)

    def _c_device_param_set(self, a):
        # value: number (raw), bool (max/min), or text as Live shows it ("4096", "Off")
        _, d = self._device(a)
        p = self._param(d, a["param"])
        v = a["value"]
        if isinstance(v, bool):
            p.value = p.max if v else p.min
        elif isinstance(v, (int, float)):
            p.value = max(p.min, min(p.max, float(a["value"])))
        else:
            steps = len(p.value_items) - 1 if getattr(p, "is_quantized", False) and len(p.value_items) > 1 else 200
            for k in range(steps + 1):
                x = p.min + (p.max - p.min) * k / float(steps)
                if p.str_for_value(x).strip() == str(v):
                    p.value = x
                    break
            else:
                raise ValueError("%s has no value shown as %r" % (p.name, v))
        return self._pval(p)

    def _c_device_param_get(self, a):
        _, d = self._device(a)
        if "param" in a:
            return self._pval(self._param(d, a["param"]))
        return {"params": [self._pval(p) for p in d.parameters]}

    def _c_device_on(self, a):
        _, d = self._device(a)
        p = d.parameters[0]  # "Device On"
        p.value = p.max if a.get("on", True) else p.min
        return {"on": bool(p.value)}

    # ---- commands: transport
    def _c_transport_play_range(self, a):
        # {"start": beat, "seconds": s} or {"start": beat, "end": beat}; replies after it stops
        import time
        song = self.song()
        song.stop_playing()
        song.current_song_time = float(a.get("start", 0.0))
        song.continue_playing()
        t0, secs, end = time.time(), a.get("seconds"), a.get("end")

        def poll():
            done = (secs is not None and time.time() - t0 >= float(secs)) or \
                   (end is not None and song.current_song_time >= float(end)) or \
                   (time.time() - t0 > 2.0 and not song.is_playing)
            if not done:
                return None
            song.stop_playing()
            return {"stopped_at": float(song.current_song_time), "s": round(time.time() - t0, 2)}
        return _Pending(poll, float(secs or 600) + 30.0)

    def _c_transport_stop(self, a):
        self.song().stop_playing()
        return {}

    def _c_song_tempo(self, a):
        if "bpm" in a:
            self.song().tempo = float(a["bpm"])
        return {"bpm": float(self.song().tempo)}

    def _c_song_buffer_hint(self, a):
        return {"note": "the LOM can't read or set the audio buffer; Probe4 reports block sizes", "sr": self._sample_rate()}

    def _c_set_save(self, a):
        raise NotImplementedError("the LOM can't save the set")

    def _c_song_state(self, a):
        song, tracks = self.song(), []
        maxp = int(a.get("max_params", 8))
        for t, kind, i in self._tracks_all():
            e = {"name": t.name, "kind": kind if kind != "track" else self._kind(t), "index": i}
            for key, fn in (("output", lambda: t.output_routing_type.display_name),
                            ("group", lambda: t.group_track.name if t.is_grouped else None),
                            ("solo", lambda: bool(t.solo)), ("muted_via_solo", lambda: bool(t.muted_via_solo)),
                            ("mute", lambda: bool(t.mute)),
                            ("sends", lambda: [round(float(s.value), 3) for s in t.mixer_device.sends])):
                try:
                    e[key] = fn()
                except Exception:
                    pass  # Main track: no solo/mute/group (raises)
            devs = []
            for d in t.devices:
                dv = {"name": d.name, "on": bool(d.parameters[0].value) if len(d.parameters) else None,
                      "latency": self._latency(d), "link": self._link_id(d)}
                if a.get("params", True):
                    dv["params"] = [self._pval(p) for p in list(d.parameters)[1:1 + maxp]]
                devs.append(dv)
            e["devices"] = devs
            tracks.append(e)
        return {"tempo": float(song.tempo), "playing": bool(song.is_playing), "sr": self._sample_rate(), "tracks": tracks}



class AutoMalign(_Commands, ControlSurface):
    def __init__(self, c_instance):
        ControlSurface.__init__(self, c_instance)
        self._cmd_init()
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._tick = 0
        self._last = None
        self._solo_cbs = {}
        self._probe_last = None
        self._probe_send({"type": "hello", "info": "Remote Script, solo via add_solo_listener, output_routing_type"})
        self.show_message("Auto Malign: linked")

    def disconnect(self):
        for t, cb in list(self._solo_cbs.values()):
            if t is None:
                continue
            try:
                t.remove_solo_listener(cb)
            except Exception:
                pass
        self._solo_cbs = {}
        self._cmd_close()
        try:
            self._sock.close()
        except Exception:
            pass
        ControlSurface.disconnect(self)

    # Live calls this roughly every 100 ms
    def update_display(self):
        ControlSurface.update_display(self)
        self._tick += 1
        try:
            self._cmd_tick()
        except Exception as e:
            self.log_message("Auto Malign cmd: %s" % e)
        if self._tick % 5:
            return
        try:
            self._probe_tick()
        except Exception as e:
            self.log_message("Auto Malign probe: %s" % e)
        try:
            found = self._scan()
            payload = json.dumps({"am": 1, "sr": self._sample_rate(), "tracks": found})
            # resend every second even if unchanged, so newly opened plugins hear it quickly
            if payload != self._last or self._tick % 10 == 0:
                self._last = payload
                self._sock.sendto(payload.encode("utf-8"), ("127.0.0.1", PORT))
                for f in found:  # milestone 4.0 probe: Link IDs -> the Probe4 listener
                    self._probe_send({"type": "probe", "track": f["track"], "value": f["id"] / 100000.0})
        except Exception as e:  # never break Live
            self.log_message("Auto Malign: %s" % e)

    # ---- milestone 4.0 probe (Probe4 plugin on PROBE_PORT): harmless when nothing listens
    def _probe_send(self, msg):
        try:
            import time
            msg = dict(msg)
            msg["src"] = "rs"
            msg["t"] = int(time.time() * 1000)
            self._sock.sendto(json.dumps(msg).encode("utf-8"), ("127.0.0.1", PROBE_PORT))
        except Exception:
            pass

    def _all_tracks(self):
        song = self.song()
        out = [("%d %s" % (i + 1, t.name), t) for i, t in enumerate(song.tracks)]
        out += [("R%d %s" % (i + 1, t.name), t) for i, t in enumerate(song.return_tracks)]
        out.append(("Main", song.master_track))
        return out

    def _solo_text(self):
        parts, anyc = [], False
        for label, t in self._all_tracks():
            if label == "Main":  # the main track has no solo; Live raises (not AttributeError) on access
                continue
            try:
                s = bool(t.solo)
                m = bool(t.muted_via_solo)
            except Exception:
                continue
            anyc = anyc or s
            if s or m:
                parts.append("%s: solo=%d mutedViaSolo=%d" % (label, s, m))
        return "anySolo=%d" % anyc + (" | " + " | ".join(parts) if parts else "")

    def _on_solo(self):
        self._probe_send({"type": "solo", "how": "listener", "text": self._solo_text()})

    def _probe_tick(self):
        for label, t in self._all_tracks():
            key = label
            if label == "Main" or key in self._solo_cbs:
                continue
            cb = lambda: self._on_solo()
            try:
                t.add_solo_listener(cb)
                self._solo_cbs[key] = (t, cb)
            except Exception:
                self._solo_cbs[key] = (None, None)  # don't retry every tick
        if self._tick % 20:
            return
        lines = []
        for label, t in self._all_tracks():
            out = "?"
            try:
                out = t.output_routing_type.display_name
                ch = getattr(t, "output_routing_channel", None)
                if ch is not None and ch.display_name not in ("", out):
                    out += "/" + ch.display_name
            except Exception as e:
                out = "ERR %s" % e
            grp = ""
            try:
                if getattr(t, "is_grouped", False):
                    grp = t.group_track.name
            except Exception:
                pass
            sends = []
            try:
                sends = ["%.2f" % s.value for s in t.mixer_device.sends]
            except Exception:
                pass
            lines.append("    %s [%s] output=%s group=%s sends %s" % (label, self._kind(t), out, grp or "-", " ".join(sends) or "-"))
        text = "\n".join(lines)
        if text != self._probe_last:
            self._probe_last = text
            self._probe_send({"type": "set", "text": text})

    def _sample_rate(self):
        try:
            return int(self.application().get_document().sample_rate)  # not on every Live version
        except Exception:
            return 0

    def _scan(self):
        song = self.song()
        out = []
        tracks = [(t, self._kind(t)) for t in song.tracks]
        tracks += [(t, "return") for t in song.return_tracks]
        tracks.append((song.master_track, "master"))
        for order, (t, kind) in enumerate(tracks):
            self._walk(t.devices, 0, t.name, out, kind, order)
        return out

    @staticmethod
    def _kind(t):
        # where an Auto Malign sits: group buses (like the master) carry the sum of other tracks
        try:
            if getattr(t, "is_foldable", False):
                return "group"
            if getattr(t, "has_midi_input", False):
                return "midi"
        except Exception:
            pass
        return "audio"

    def _walk(self, devices, base, track_name, out, kind, order):
        acc = base
        for d in devices:
            link = self._link_id(d)
            if link:
                out.append({"id": link, "latency": int(acc), "track": track_name, "kind": kind, "order": order})
            if getattr(d, "can_have_chains", False):
                for ch in getattr(d, "chains", []):
                    self._walk(ch.devices, acc, track_name, out, kind, order)
            acc += self._latency(d)

    @staticmethod
    def _latency(d):
        try:
            return int(getattr(d, "latency_in_samples", 0) or 0)
        except Exception:
            return 0

    @staticmethod
    def _link_id(d):
        try:
            for p in d.parameters:
                if p.name == LINK_PARAM:
                    lo, hi = float(p.min), float(p.max)
                    v = (float(p.value) - lo) / (hi - lo) if hi > lo else float(p.value)
                    lid = int(round(v * 100000.0))
                    return lid if lid > 0 else None
        except Exception:
            pass
        return None
