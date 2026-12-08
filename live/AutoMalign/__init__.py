# Auto Malign control surface for Ableton Live (Live 11 / 12).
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

PORT = 47863
PROBE_PORT = 47864  # milestone 4.0 probe (Auto Malign Probe4): solo via listeners + output routing
LINK_PARAM = "Link ID"


def create_instance(c_instance):
    return AutoMalign(c_instance)


class AutoMalign(ControlSurface):
    def __init__(self, c_instance):
        ControlSurface.__init__(self, c_instance)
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
        try:
            self._sock.close()
        except Exception:
            pass
        ControlSurface.disconnect(self)

    # Live calls this roughly every 100 ms
    def update_display(self):
        ControlSurface.update_display(self)
        self._tick += 1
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
            key = id(t)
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
