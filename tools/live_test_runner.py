#!/usr/bin/env python3
"""Auto Malign Live test runner (milestone 4.1b). Python 3 standard library only.

Drives Ableton Live through the AutoMalign control surface's command port (UDP 127.0.0.1:47865) from a plan
file, asks you only for the steps Live can't automate (export, buffer size...), and writes ONE summary file:
    Documents/Auto Malign Tests/<plan>-<date>-summary.txt   (also copied to the clipboard on Windows)

Run:  python live_test_runner.py [plan.json | plan name] [--var=name=value] [--ask] [--dry-run]
      With no plan it lists the plans next to it (plans/ or ../tests/live/).

Plan file (JSON): {"name", "title", "min_script", "steps": [step, ...]}. A step is one of:
  {"cmd": "track.solo", "args": {...}}          a Remote Script command (see live/AutoMalign/__init__.py, _Commands)
      optional: "label", "timeout" (s), "fallback_prompt" (shown if the command fails; you do it by hand),
                "show": true (put the result in the summary),
                "required": true (stop the run on failure), "confirm" (a yes/no question asked first)
  {"wait": 2}                                    seconds
  {"prompt": "text"}                             a manual step: do it in Live, press Enter (s = skip)
  {"input": "clip", "text": "...", "type": "file"}   asks once, then remembers the answer (--ask asks again)
  {"collect": "path", "label": "...", "optional": true}   copies a file into the run folder and the summary
  {"snapshot": "label"}                          song.state: compact table in the summary, full JSON in the run folder
  {"section": "Run 1"}                           a heading in the log
Strings may use ${var} (inputs, --var), ${DOCS} (your Documents folder) and %ENVVAR%.
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import time

HOST, PORT = "127.0.0.1", 47865
HERE = os.path.dirname(os.path.abspath(__file__))


def documents_dir():
    if os.name == "nt":  # the real Documents folder (OneDrive may redirect it), as JUCE and Live see it
        try:
            import ctypes
            buf = ctypes.create_unicode_buffer(260)
            if ctypes.windll.shell32.SHGetFolderPathW(None, 5, None, 0, buf) == 0:
                return buf.value
        except Exception:
            pass
    return os.path.join(os.path.expanduser("~"), "Documents")


DOCS = documents_dir()
OUT_ROOT = os.path.join(DOCS, "Auto Malign Tests")
ARA_DIR = os.path.join(DOCS, "Auto Malign", "ARA")
ARA_POLL = time.sleep  # 4.4: the plugin's test hook (test-cmd.json -> test-cmd-result.json)


class Live(object):
    def __init__(self):
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.next_id = 1

    def call(self, cmd, args=None, timeout=10.0):
        rid = self.next_id
        self.next_id += 1
        self.sock.sendto(json.dumps({"id": rid, "cmd": cmd, "args": args or {}}).encode("utf-8"), (HOST, PORT))
        parts, end = {}, time.time() + timeout
        while True:
            left = end - time.time()
            if left <= 0:
                raise TimeoutError("no reply from Live in %.0f s" % timeout)
            self.sock.settimeout(left)
            try:
                data, _ = self.sock.recvfrom(65535)
            except socket.timeout:
                continue
            msg = json.loads(data.decode("utf-8"))
            if msg.get("id") != rid:
                continue  # a late reply to an earlier request
            if "part" in msg:
                parts[msg["part"]] = msg["data"]
                if len(parts) < msg["of"]:
                    continue
                msg = json.loads("".join(parts[i] for i in range(msg["of"])))
            if not msg.get("ok"):
                raise RuntimeError(msg.get("error", "failed"))
            return msg.get("result", {})


class Run(object):
    def __init__(self, plan, plan_name, vars_, ask, dry):
        self.plan, self.ask, self.dry = plan, ask, dry
        self.vars = vars_
        stamp = time.strftime("%Y-%m-%d_%H%M")
        self.name = plan_name
        self.dir = os.path.join(OUT_ROOT, "%s-%s" % (plan_name, stamp))
        self.summary_path = os.path.join(OUT_ROOT, "%s-%s-summary.txt" % (plan_name, stamp))
        self.log, self.errors, self.collected, self.header = [], [], [], []
        self.t0 = time.time()
        self.live = None if dry else Live()
        self.cache_path = os.path.join(OUT_ROOT, "runner-vars.json")
        try:
            with open(self.cache_path, encoding="utf-8") as f:
                self.cache = json.load(f)
        except Exception:
            self.cache = {}

    # ---- helpers
    def sub(self, v):
        if isinstance(v, str):
            for k, x in list(self.vars.items()) + [("DOCS", DOCS)]:
                v = v.replace("${%s}" % k, str(x))
            return os.path.expandvars(v)
        if isinstance(v, list):
            return [self.sub(x) for x in v]
        if isinstance(v, dict):
            return {k: self.sub(x) for k, x in v.items()}
        return v

    def note(self, text, err=False):
        line = "[%6.1fs] %s" % (time.time() - self.t0, text)
        print(("  !! " if err else "  ") + line)
        self.log.append(line)
        if err:
            self.errors.append(line)

    @staticmethod
    def ask_enter(text):
        print("\n>>> MANUAL STEP: %s" % text)
        r = ask(("MANUAL STEP: %s\n" % text if UNATTENDED else "") + "    Press Enter when done (s = skip, q = stop the run): ").strip().lower()
        if r == "q":
            raise KeyboardInterrupt
        return r != "s"

    # ---- steps
    def connect(self):
        if self.dry:
            return
        while True:
            try:
                info = self.live.call("ping", timeout=3)
                self.header.append("Live %s, Remote Script %s, %s Hz" % (info.get("live"), info.get("version"), info.get("sr") or "?"))
                need = self.plan.get("min_script")
                if need and str(info.get("version", "")) < need:
                    print("Remote Script %s is older than this plan needs (%s): run run-live-test.bat to update it." % (info.get("version"), need))
                return
            except Exception:
                print("\nLive isn't answering on port %d. Check: Live is open, and Settings > Link, Tempo & MIDI >"
                      " Control Surface = AutoMalign (if it is: set None, then AutoMalign)." % PORT)
                if ask("Enter = try again, q = quit: ").strip().lower() == "q":
                    raise SystemExit(1)

    def step(self, i, s):
        label = s.get("label", "")
        if "section" in s:
            self.log.append("")
            self.note("== %s ==" % s["section"])
            print()
        elif "wait" in s:
            if not self.dry:
                time.sleep(float(s["wait"]))
        elif "prompt" in s:
            text = self.sub(s["prompt"])
            done = True if self.dry else self.ask_enter(text)
            self.note("manual: %s -> %s" % (label or text[:70], "done" if done else "SKIPPED"))
        elif "input" in s:
            self.do_input(s)
        elif "cmd" in s:
            self.do_cmd(i, s)
        elif "ara" in s:
            self.do_ara(i, s)
        elif "collect" in s:
            self.do_collect(s)
        elif "snapshot" in s:
            self.do_snapshot(s)
        else:
            self.note("step %d: unknown step %s" % (i, json.dumps(s)[:80]), err=True)

    def do_ara(self, i, s):
        """4.4: groups-UI edits by name through the plugin's test hook (polled once a second by the Main-track ARA instance)."""
        label = s.get("label", "ara ops")
        if self.dry:
            self.note("ara: %s (dry run)" % label)
            return
        cmd, res = os.path.join(ARA_DIR, "test-cmd.json"), os.path.join(ARA_DIR, "test-cmd-result.json")
        rid = int(time.time() * 1000) % 1000000000 + i
        try:
            if os.path.exists(res):
                os.remove(res)
            with open(cmd, "w", encoding="utf-8") as f:
                json.dump({"id": rid, "ops": self.sub(s["ara"])}, f)
        except Exception as e:
            self.note("ara: %s -> cannot write %s: %s" % (label, cmd, e), err=True)
            return
        end = time.time() + float(s.get("timeout", 20))
        while time.time() < end:
            try:
                with open(res, encoding="utf-8") as f:
                    r = json.load(f)
                if r.get("id") == rid:
                    bad = int(r.get("fails", 0))
                    self.note("ara: %s -> %s\n      %s" % (label, "ok" if not bad else "%d FAILED" % bad,
                                                         r.get("log", "").strip().replace("\n", "\n      ")), err=bool(bad))
                    return
            except Exception:
                pass
            ARA_POLL(0.25)
        self.note("ara: %s -> no answer from the plugin in %ss (Auto Malign ARA 0.3.2+ on Main, window not needed)" % (label, s.get("timeout", 20)), err=True)

    def do_input(self, s):
        key = s["input"]
        if key in self.vars:
            return
        old = self.cache.get(key)
        ok_old = old and (s.get("type") != "file" or os.path.isfile(old))
        if ok_old and not self.ask:
            val = old
        elif self.dry:
            val = old or "<%s>" % key
        else:
            print("\n>>> INPUT: %s" % s.get("text", key))
            if ok_old:
                print("    (Enter = %s)" % old)
            while True:
                val = ask("    %s: " % key).strip().strip('"').strip("'") or (old if ok_old else "")
                if s.get("type") != "file" or os.path.isfile(val):
                    break
                print("    file not found: %s (drag the file into this window)" % val)
            self.cache[key] = val
            try:
                os.makedirs(OUT_ROOT, exist_ok=True)
                with open(self.cache_path, "w", encoding="utf-8") as f:
                    json.dump(self.cache, f, indent=1)
            except Exception:
                pass
        self.vars[key] = val
        self.note("input %s = %s" % (key, val))

    def do_cmd(self, i, s):
        cmd, args = s["cmd"], self.sub(s.get("args", {}))
        desc = s.get("label") or "%s %s" % (cmd, json.dumps(args, separators=(",", ":"))[:90])
        if s.get("confirm") and not self.dry:
            if ask("\n>>> %s [y/N]: " % s["confirm"]).strip().lower() != "y":
                raise SystemExit("Stopped: not confirmed.")
        if self.dry:
            self.note("cmd %s" % desc)
            return None
        timeout = float(s.get("timeout", float(args.get("seconds", 0)) + 30 if cmd == "transport.play_range" else 20))
        t = time.time()
        try:
            res = self.live.call(cmd, args, timeout)
            short = json.dumps(res, separators=(",", ":"))
            self.note("%s -> ok %s (%d ms)" % (desc, short[:160] if short != "{}" else "", (time.time() - t) * 1000))
            if s.get("show"):  # the whole result in the summary (a "text" field as is)
                self.collected.append((s.get("label") or cmd, res.get("text") if isinstance(res, dict) and "text" in res else json.dumps(res, indent=1)))
            return res
        except Exception as e:
            fb = s.get("fallback_prompt")
            if fb:
                self.note("%s -> not automatic (%s); manual fallback" % (desc, e))
                done = self.ask_enter(self.sub(fb))
                self.note("manual: %s -> %s" % (desc, "done" if done else "SKIPPED"), err=not done)
            else:
                self.note("%s -> FAILED: %s" % (desc, e), err=True)
                if s.get("required"):
                    raise SystemExit("Stopped: a required step failed.")
            return None

    def do_collect(self, s):
        src = self.sub(s["collect"])
        label = s.get("label") or os.path.basename(src)
        if self.dry:
            self.note("collect %s" % src)
            return
        if not os.path.isfile(src):
            self.note("collect %s: missing (%s)" % (label, src), err=not s.get("optional"))
            self.collected.append((label, "(missing: %s)" % src))
            return
        os.makedirs(self.dir, exist_ok=True)
        shutil.copy2(src, os.path.join(self.dir, os.path.basename(src)))
        with open(src, encoding="utf-8", errors="replace") as f:
            text = f.read()
        cap = int(s.get("max_chars", 60000))
        if len(text) > cap:
            text = text[-cap:] + "\n(... cut: last %d chars; full file in the run folder)" % cap
        self.collected.append((label, text))
        self.note("collected %s (%d chars)" % (label, len(text)))

    def do_snapshot(self, s):
        label = s["snapshot"] if isinstance(s["snapshot"], str) else "state"
        if self.dry:
            self.note("snapshot %s" % label)
            return
        try:
            st = self.live.call("song.state", {"max_params": 8}, timeout=20)
        except Exception as e:
            self.note("snapshot %s FAILED: %s" % (label, e), err=True)
            return
        os.makedirs(self.dir, exist_ok=True)
        with open(os.path.join(self.dir, "state-%s.json" % label.replace(" ", "_")), "w", encoding="utf-8") as f:
            json.dump(st, f, indent=1)
        lines = ["tempo %.2f, %s Hz" % (st.get("tempo", 0), st.get("sr") or "?")]
        for t in st.get("tracks", []):
            flags = "".join(x for x, k in (("S", "solo"), ("m", "muted_via_solo"), ("M", "mute")) if t.get(k))
            devs = []
            for d in t.get("devices", []):
                ps = " ".join("%s=%s" % (p["name"], p.get("text", round(p["value"], 3))) for p in d.get("params", [])
                              if p["name"] not in ("Link ID",))
                devs.append("%s%s lat %s%s%s" % (d["name"], "" if d.get("on", True) else " (OFF)", d.get("latency"),
                                                  " link %s" % d["link"] if d.get("link") else "", " [%s]" % ps if ps else ""))
            lines.append("  %-12s %-6s out=%s group=%s sends=%s %s\n      %s" % (
                t["name"][:12], t.get("kind"), t.get("output", "-"), t.get("group") or "-",
                t.get("sends", "-"), flags, "\n      ".join(devs) or "(no devices)"))
        self.collected.append(("Live state: %s" % label, "\n".join(lines)))
        self.note("snapshot %s (%d tracks)" % (label, len(st.get("tracks", []))))

    # ---- output
    def write_summary(self, status):
        os.makedirs(OUT_ROOT, exist_ok=True)
        out = ["Auto Malign Live test: %s (%s)" % (self.plan.get("title", self.name), self.name),
               "Date %s, %s, run time %.0f s" % (time.strftime("%Y-%m-%d %H:%M"), status, time.time() - self.t0)]
        out += self.header
        out.append("Errors: %d" % len(self.errors))
        out += ["  " + e for e in self.errors]
        out += ["", "---- Step log"] + self.log
        for label, text in self.collected:
            out += ["", "---- %s" % label, text.rstrip()]
        text = "\n".join(out) + "\n"
        with open(self.summary_path, "w", encoding="utf-8") as f:
            f.write(text)
        return text

    def go(self):
        print("Auto Malign Live test: %s" % self.plan.get("title", self.name))
        self.connect()
        status = "complete"
        try:
            for i, s in enumerate(self.plan.get("steps", []), 1):
                self.step(i, s)
        except KeyboardInterrupt:
            status = "STOPPED by user"
            self.note("stopped by user", err=True)
        except SystemExit as e:
            status = "STOPPED: %s" % e
            self.note(str(e), err=True)
        if self.dry:
            print("\nDry run: %d steps OK." % len(self.plan.get("steps", [])))
            return
        text = self.write_summary(status)
        print("\nSummary: %s" % self.summary_path)
        if os.name == "nt" and not getattr(self, "quiet", False):
            try:
                subprocess.run(["clip"], input=text.encode("utf-16-le"), check=False)
                print("Copied to the clipboard: paste it in the chat.")
            except Exception:
                pass
            try:
                subprocess.Popen(["explorer", "/select,", self.summary_path])
            except Exception:
                pass


UNATTENDED = False


def ask(prompt=""):
    """input(), or with --unattended: the answer comes from <Auto Malign Tests>/go.txt (its text; empty = Enter).
    The pending question is in waiting.txt, so a remote driver (Claude) can answer without typing into the console."""
    if not UNATTENDED:
        return input(prompt)
    print(prompt + " [waiting for go.txt]", flush=True)
    wait, go = os.path.join(OUT_ROOT, "waiting.txt"), os.path.join(OUT_ROOT, "go.txt")
    os.makedirs(OUT_ROOT, exist_ok=True)
    with open(wait, "w", encoding="utf-8") as f:
        f.write(prompt)
    while not os.path.exists(go):
        ARA_POLL(0.5)
    ARA_POLL(0.2)
    with open(go, encoding="utf-8-sig") as f:
        a = f.read().strip()
    os.remove(go)
    try:
        os.remove(wait)
    except OSError:
        pass
    print("    -> %r" % a, flush=True)
    return a


def plan_dirs():
    return [os.path.join(HERE, "plans"), os.path.normpath(os.path.join(HERE, "..", "tests", "live"))]


def find_plan(arg):
    if arg and os.path.isfile(arg):
        return arg
    plans = []
    for d in plan_dirs():
        if os.path.isdir(d):
            plans += [os.path.join(d, f) for f in sorted(os.listdir(d)) if f.endswith(".json")]
    if arg:
        for p in plans:
            if os.path.splitext(os.path.basename(p))[0] == arg:
                return p
        raise SystemExit("plan %r not found" % arg)
    if not plans:
        raise SystemExit("no plans found in %s" % " or ".join(plan_dirs()))
    if len(plans) == 1:
        return plans[0]
    for k, p in enumerate(plans, 1):
        try:
            with open(p, encoding="utf-8") as f:
                title = json.load(f).get("title", "")
        except Exception:
            title = "(unreadable)"
        print("  %d) %s  %s" % (k, os.path.splitext(os.path.basename(p))[0], title))
    k = ask("Plan number: ").strip()
    return plans[int(k) - 1]


def main(argv):
    vars_, ask, dry, arg = {}, False, False, None
    for a in argv:
        if a == "--unattended":
            global UNATTENDED
            UNATTENDED = True
        elif a == "--ask":
            ask = True
        elif a == "--dry-run":
            dry = True
        elif a.startswith("--var="):
            k, v = a[6:].split("=", 1)
            vars_[k] = v
        elif not a.startswith("--"):
            arg = a
    path = find_plan(arg)
    with open(path, encoding="utf-8") as f:
        plan = json.load(f)
    Run(plan, os.path.splitext(os.path.basename(path))[0], vars_, ask, dry).go()


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except KeyboardInterrupt:
        print("\nStopped.")
