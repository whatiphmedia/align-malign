// Auto Malign set-dump probe (ARA phase 1, see claude/plan-ara-live13.md).
// Right-click actions that log what the Extensions API exposes for Auto Malign:
//   - Dump the set: tracks, groups, take lanes, arrangement clips (file paths, warping), devices, mixer, sends, returns.
//   - Set every "Auto Malign" plugin's first parameter (cross-instance macro test).
//   - Render the selection pre-FX (Live 12 learning path test).
// Output: console (terminal with `npm start`, or ExtensionHost.txt) + a JSON file in the extension's storage directory.

import * as fs from "node:fs/promises";
import * as path from "node:path";
import {
  initialize,
  AudioClip,
  AudioTrack,
  MidiTrack,
  Track,
  DataModelObject,
  TakeLane,
  type ActivationContext,
  type ArrangementSelection,
  type DeviceParameter,
  type Clip,
  type Device,
} from "@ableton-extensions/sdk";

type V = "1.0.0";

export function activate(activation: ActivationContext) {
  const api = initialize(activation, "1.0.0");
  const log = (...a: unknown[]) => console.log("[AM probe]", ...a);

  // Each read is wrapped: a beta API may throw on some property, and the dump should report that, not stop.
  const safe = <T>(label: string, f: () => T): T | string => {
    try { return f(); } catch (e) { return `ERROR(${label}): ${String(e)}`; }
  };
  const safeAsync = async <T>(label: string, f: () => Promise<T>): Promise<T | string> => {
    try { return await f(); } catch (e) { return `ERROR(${label}): ${String(e)}`; }
  };

  const paramValue = async (p: DeviceParameter<V>) => ({
    name: safe("name", () => p.name),
    value: await safeAsync("getValue", () => p.getValue()),
    min: safe("min", () => p.min),
    max: safe("max", () => p.max),
  });

  const clipInfo = (c: Clip<V>) => {
    const base: Record<string, unknown> = {
      kind: c instanceof AudioClip ? "audio" : "midi",
      name: safe("name", () => c.name),
      startBeat: safe("startTime", () => c.startTime),
      endBeat: safe("endTime", () => c.endTime),
      muted: safe("muted", () => c.muted),
      color: safe("color", () => c.color),
    };
    if (c instanceof AudioClip) {
      base.filePath = safe("filePath", () => c.filePath);
      base.warping = safe("warping", () => c.warping);
      base.warpMode = safe("warpMode", () => c.warpMode);
      base.warpMarkers = safe("warpMarkers", () => c.warpMarkers.length);
      base.startMarker = safe("startMarker", () => c.startMarker);
    }
    return base;
  };

  const deviceInfo = async (d: Device<V>, withValues: boolean) => {
    const params = safe("parameters", () => d.parameters);
    const info: Record<string, unknown> = {
      name: safe("name", () => d.name),
      class: d.constructor.name,
      parameterCount: Array.isArray(params) ? params.length : params,
    };
    // Full parameter values only for Auto Malign devices (keeps the dump small).
    if (withValues && Array.isArray(params)) info.parameters = await Promise.all(params.map(paramValue));
    return info;
  };

  const isAutoMalign = (d: Device<V>) => /auto malign/i.test(String(safe("name", () => d.name)));

  const trackInfo = async (t: Track<V>, index: number) => {
    const mixer = safe("mixer", () => t.mixer);
    const devices = safe("devices", () => t.devices);
    const lanes = safe("takeLanes", () => t.takeLanes);
    const clips = safe("arrangementClips", () => t.arrangementClips);
    return {
      index,
      name: safe("name", () => t.name),
      class: t instanceof AudioTrack ? "AudioTrack" : t instanceof MidiTrack ? "MidiTrack" : t.constructor.name,
      group: safe("groupTrack", () => t.groupTrack?.name ?? null),
      mute: safe("mute", () => t.mute),
      solo: safe("solo", () => t.solo),
      volume: typeof mixer === "string" ? mixer : await paramValue(mixer.volume),
      pan: typeof mixer === "string" ? mixer : await paramValue(mixer.panning),
      sends: typeof mixer === "string" ? mixer : await Promise.all(mixer.sends.map(paramValue)),
      devices: Array.isArray(devices) ? await Promise.all(devices.map((d) => deviceInfo(d, isAutoMalign(d)))) : devices,
      arrangementClips: Array.isArray(clips) ? clips.map(clipInfo) : clips,
      takeLanes: Array.isArray(lanes)
        ? lanes.map((l) => ({ name: safe("name", () => l.name), clips: safe("clips", () => l.clips.map(clipInfo)) }))
        : lanes,
    };
  };

  const dumpSet = async (trigger: string) => {
    const t0 = performance.now();
    const song = api.application.song;
    const tracks = song.tracks;
    const dump = {
      probe: "auto-malign-set-dump 0.1.0",
      trigger,
      time: new Date().toISOString(),
      tempo: safe("tempo", () => song.tempo),
      storageDirectory: api.environment.storageDirectory,
      tempDirectory: api.environment.tempDirectory,
      tracks: await Promise.all(tracks.map((t, i) => trackInfo(t, i))),
      returnTracks: await Promise.all(song.returnTracks.map((t, i) => trackInfo(t, i))),
      mainTrack: await trackInfo(song.mainTrack, -1),
      readMs: 0,
    };
    dump.readMs = Math.round(performance.now() - t0);

    const audioClips = dump.tracks.flatMap((t) => (Array.isArray(t.arrangementClips) ? t.arrangementClips : [])).filter((c) => c.kind === "audio");
    const withPath = audioClips.filter((c) => typeof c.filePath === "string" && !String(c.filePath).startsWith("ERROR"));
    const amDevices = dump.tracks.flatMap((t) => (Array.isArray(t.devices) ? t.devices : [])).filter((d) => /auto malign/i.test(String(d.name)));

    log(`set dump (${trigger}): ${dump.tracks.length} tracks, ${dump.returnTracks.length} returns, ` +
        `${audioClips.length} arrangement audio clips (${withPath.length} with file paths), ` +
        `${amDevices.length} Auto Malign devices, read in ${dump.readMs} ms`);
    for (const t of dump.tracks)
      log(`  #${t.index} ${t.name} [${t.class}] group=${t.group} clips=${Array.isArray(t.arrangementClips) ? t.arrangementClips.length : t.arrangementClips} ` +
          `lanes=${Array.isArray(t.takeLanes) ? t.takeLanes.length : t.takeLanes} sends=${Array.isArray(t.sends) ? t.sends.length : t.sends} ` +
          `devices=${Array.isArray(t.devices) ? t.devices.map((d) => d.name).join(", ") : t.devices}`);
    if (withPath[0]) log(`  first clip file: ${withPath[0].filePath}`);

    const dir = api.environment.storageDirectory ?? api.environment.tempDirectory;
    if (dir) {
      const file = path.join(dir, `set-dump-${Date.now()}.json`);
      await fs.writeFile(file, JSON.stringify(dump, (_k, v) => (typeof v === "bigint" ? v.toString() : v), 2));
      log(`  JSON written: ${file}`);
    }
  };

  // Cross-instance macro test: sets the first parameter of every Auto Malign plugin (the ARA probe's "Probe gain") to -6 dB.
  const setProbeGains = async () => {
    const t0 = performance.now();
    let n = 0;
    for (const t of api.application.song.tracks)
      for (const d of t.devices)
        if (isAutoMalign(d) && d.parameters.length > 0) {
          const p = d.parameters.find((x) => /probe gain/i.test(x.name)) ?? d.parameters[0]!;
          const target = p.min + (p.max - p.min) * ((-6 - -24) / (6 - -24)); // value range unknown: assume -24..+6 dB mapped linearly
          await p.setValue(Math.min(p.max, Math.max(p.min, target)));
          log(`  set ${t.name} / ${d.name} / ${p.name} = ${await p.getValue()} (range ${p.min}..${p.max})`);
          n++;
        }
    log(`set ${n} Auto Malign parameters in ${Math.round(performance.now() - t0)} ms`);
  };

  // Live 12 learning path test: render the selected audio tracks pre-FX and report the file.
  const renderSelection = async (arg: unknown) => {
    const sel = arg as ArrangementSelection;
    log(`render selection: beats ${sel.time_selection_start}..${sel.time_selection_end}, ${sel.selected_lanes.length} lanes`);
    for (const h of sel.selected_lanes) {
      const obj = api.getObjectFromHandle(h, DataModelObject);
      const track = obj instanceof TakeLane ? obj.parent : obj;
      if (!(track instanceof AudioTrack)) { log(`  skip ${obj.constructor.name} (not an audio track)`); continue; }
      const t0 = performance.now();
      const file = await safeAsync("renderPreFxAudio", () =>
        api.resources.renderPreFxAudio(track, sel.time_selection_start, sel.time_selection_end));
      const size = typeof file === "string" && !file.startsWith("ERROR") ? (await fs.stat(file)).size : 0;
      log(`  ${track.name}: ${file} (${size} bytes) in ${Math.round(performance.now() - t0)} ms`);
    }
  };

  api.commands.registerCommand("autoMalign.dumpSet", async (arg: unknown) => {
    try { await dumpSet(arg ? "context menu" : "command"); } catch (e) { log("dump failed:", e); }
  });
  api.commands.registerCommand("autoMalign.setProbeGains", async () => {
    try { await setProbeGains(); } catch (e) { log("set failed:", e); }
  });
  api.commands.registerCommand("autoMalign.renderSelection", async (arg: unknown) => {
    try { await renderSelection(arg); } catch (e) { log("render failed:", e); }
  });

  for (const scope of ["AudioTrack", "MidiTrack", "AudioClip"] as const) {
    void api.ui.registerContextMenuAction(scope, "Auto Malign probe: dump set", "autoMalign.dumpSet");
    void api.ui.registerContextMenuAction(scope, "Auto Malign probe: set probe gains -6 dB", "autoMalign.setProbeGains");
  }
  void api.ui.registerContextMenuAction("AudioTrack.ArrangementSelection", "Auto Malign probe: dump set", "autoMalign.dumpSet");
  void api.ui.registerContextMenuAction("AudioTrack.ArrangementSelection", "Auto Malign probe: render selection pre-FX", "autoMalign.renderSelection");

  log("activated; right-click a track, clip or arrangement selection for the Auto Malign probe actions");
  void dumpSet("activation").catch((e) => log("activation dump failed:", e));
}
