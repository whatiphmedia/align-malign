// Auto Malign Extension probe 0.3 (milestone 4.0, see claude/plan-phase4-graph.md).
// P1: can the Extension see solo + routing and talk to the plugin over local IPC?
//     The SDK (1.0.0-beta.1) has no change listeners and no output-routing property, so solo is polled.
// P3: can it read each "Auto Malign Probe4" instance's Link ID parameter (instance <-> track map)?
// Sends JSON over UDP to 127.0.0.1:47864 (the Probe4 plugin's listener): hello, set (routing text), solo (changes),
// probe (Link IDs). A status file probe4-ext.json is written to the extension's storage directory.
// The 0.2 set dump lives in git history (commit 005e1e2), not in this build.

import * as fs from "node:fs/promises";
import * as path from "node:path";
import * as dgram from "node:dgram";   // static: the Extension host has no dynamic import()
import { initialize, AudioTrack, MidiTrack, Track, type ActivationContext, type Device, type DeviceParameter } from "@ableton-extensions/sdk";

type V = "1.0.0";
const PORT = 47864;
const VERSION = "0.3.1";

export function activate(activation: ActivationContext) {
  const api = initialize(activation, "1.0.0");
  const log = (...a: unknown[]) => console.log("[AM probe4]", ...a);
  const status: Record<string, unknown> = { version: VERSION, started: new Date().toISOString() };
  const dir = api.environment.storageDirectory ?? api.environment.tempDirectory;
  const saveStatus = async () => {
    if (!dir) return;
    try { await fs.writeFile(path.join(dir, "probe4-ext.json"), JSON.stringify(status, null, 2)); } catch (e) { log("status write failed", e); }
  };

  // ---- IPC: UDP (node:dgram). Recorded in the status file if the extension host refuses it.
  let send: (msg: Record<string, unknown>) => void = () => {};
  const ipcReady = (async () => {
    try {
      const sock = dgram.createSocket("udp4");
      sock.on("error", (e) => { status.udpError = String(e); void saveStatus(); });
      send = (msg) => {
        const buf = Buffer.from(JSON.stringify({ src: "ext", t: Date.now(), ...msg }));
        sock.send(buf, PORT, "127.0.0.1", (e) => { if (e) status.udpSendError = String(e); });
      };
      status.udp = "ok";
    } catch (e) {
      status.udp = `FAILED: ${String(e)}`;
    }
    await saveStatus();
  })();

  const safe = <T>(f: () => T, d: T): T => { try { return f(); } catch { return d; } };
  const kind = (t: Track<V>) => (t instanceof AudioTrack ? "audio" : t instanceof MidiTrack ? "midi" : t.constructor.name);
  const allTracks = () => {
    const s = api.application.song;
    return [
      ...s.tracks.map((t, i) => ({ t, label: `${i + 1} ${safe(() => t.name, "?")}` })),
      ...s.returnTracks.map((t, i) => ({ t, label: `R${i + 1} ${safe(() => t.name, "?")}` })),
      { t: s.mainTrack, label: "Main" },
    ];
  };

  // Effective solo: soloed itself or under a soloed group (Live plays a soloed group's children).
  const effSolo = (t: Track<V>): boolean => {
    for (let g: Track<V> | null = t; g; ) {
      const cur: Track<V> = g;
      if (safe(() => cur.solo, false)) return true;
      g = safe((): Track<V> | null => cur.groupTrack, null);
    }
    return false;
  };

  // ---- routing / set text (what the Extension can see: groups, sends; no output routing in this SDK)
  const setText = async () => {
    const lines: string[] = [];
    for (const { t, label } of allTracks()) {
      const g = safe(() => t.groupTrack?.name ?? "", "");
      const sends = await Promise.all(safe(() => t.mixer.sends, []).map(async (p) => {
        const v = await p.getValue().catch(() => NaN);
        return `${safe(() => p.name, "?")}=${Number(v).toFixed(2)}`;
      }));
      const devs = safe(() => t.devices.map((d) => d.name), [] as string[]);
      lines.push(`    ${label} [${kind(t)}] group=${g || "-"} output=(not in SDK) sends ${sends.join(" ") || "-"} devices ${devs.join(" > ") || "-"}`);
    }
    return lines.join("\n");
  };

  // ---- P3: Link IDs of Probe4 devices (racks not walked: put Probe4 directly on the track)
  const sendProbes = async () => {
    let n = 0;
    for (const { t, label } of allTracks())
      for (const d of safe(() => t.devices, [] as Device<V>[])) {
        if (!/probe4/i.test(safe(() => d.name, ""))) continue;
        const p = safe(() => d.parameters.find((x) => x.name === "Link ID"), undefined);
        if (!p) continue;
        const raw = await p.getValue().catch(() => NaN);
        const value = p.max > p.min ? (raw - p.min) / (p.max - p.min) : raw;
        send({ type: "probe", track: label, value, raw, min: p.min, max: p.max });
        n++;
      }
    status.probesSent = n;
  };

  // ---- solo polling (no listener API): 100 ms
  let last = "";
  let polls = 0, pollMsMax = 0, pollMsSum = 0;
  const poll = () => {
    const t0 = performance.now();
    const parts: string[] = [];
    let any = false;
    for (const { t, label } of allTracks()) {
      const s = safe(() => t.solo, false), m = safe(() => t.mutedViaSolo, false), e = effSolo(t);
      any ||= s;
      if (s || m || e) parts.push(`${label}: solo=${s ? 1 : 0} eff=${e ? 1 : 0} mutedViaSolo=${m ? 1 : 0}`);
    }
    const text = `anySolo=${any ? 1 : 0}` + (parts.length ? " | " + parts.join(" | ") : "");
    const ms = performance.now() - t0;
    polls++; pollMsSum += ms; pollMsMax = Math.max(pollMsMax, ms);
    if (text !== last) { last = text; send({ type: "solo", how: "poll100ms", text }); log("solo:", text); }
  };

  const sendSet = async (why: string) => {
    send({ type: "set", why, text: await setText() });
    await sendProbes();
  };

  void (async () => {
    await ipcReady;
    send({ type: "hello", info: `Extension ${VERSION}, SDK 1.0.0-beta.1, udp=${status.udp}, solo by polling (no listener API), output routing not exposed` });
    await sendSet("activation");
    try {
      setInterval(poll, 100);
      let tick = 0;
      setInterval(() => {
        tick++;
        status.polls = polls; status.pollMsAvg = polls ? +(pollMsSum / polls).toFixed(3) : 0; status.pollMsMax = +pollMsMax.toFixed(3);
        void saveStatus();
        if (tick % 5 === 0) void sendSet("every 10 s").catch((e) => log("set failed", e));   // picks up new Probe4 instances
      }, 2000);
      status.timers = "ok";
    } catch (e) {
      status.timers = `FAILED: ${String(e)}`;
    }
    await saveStatus();
  })().catch((e) => { status.startError = String(e); void saveStatus(); });

  api.commands.registerCommand("autoMalign.sendSet", () => { void sendSet("context menu").catch((e) => log("set failed", e)); });
  for (const scope of ["AudioTrack", "MidiTrack", "AudioClip"] as const)
    void api.ui.registerContextMenuAction(scope, "Auto Malign probe4: send set now", "autoMalign.sendSet");
  log(`activated ${VERSION}`);
}
