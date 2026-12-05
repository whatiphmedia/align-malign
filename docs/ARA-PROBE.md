# Auto Malign ARA probe (Live 13 test)

Two small tools that record what Live 13 actually supports, before we build ARA Auto Malign. Nothing here changes your audio except the probe's own "Probe gain" knob.

- **Auto Malign ARA Probe.vst3**: a pass-through ARA 2 plugin. It writes everything Live tells it to `Documents\Auto Malign ARA Probe\probe-log.txt`, and a checklist to `probe-summary.txt` in the same folder.
- **am-set-dump**: an Ableton Extension (Suite, Developer Mode) that dumps the set (tracks, groups, take lanes, clip file paths, devices, sends) and tests two control ideas.

## Install
1. Copy `Auto Malign ARA Probe.vst3` to `C:\Program Files\Common Files\VST3\` and rescan plugins in Live 13.
2. Extension: copy the `am-set-dump` folder into the SDK's `examples` folder (next to `context-menu`), then in a terminal there:
   `npm install`, then `npm start -- --live "<path to Live 13 Beta.exe>"` (Developer Mode on in Settings → Extensions). Its output prints in that terminal.

## Probe steps (press **Mark step** in the plugin window before each step)
1. New set, 3 audio tracks with clips in Arrangement. Add the probe as an ARA effect to each clip/track (the way Live 13 offers ARA). Open the probe window on one.
2. Add a second clip on one track, and use **take lanes** on another (record or add a lane with a clip).
3. Move a clip, trim its start, drag it to another track, then Undo.
4. Turn **Probe gain** to -12 dB on one instance, then use Live's **render to audio** (commit/freeze/flatten, whatever Live 13 calls it). Check the rendered clip is quieter.
5. Put a normal (non-ARA) probe on the **Master** track and open its window: it says whether it sees the ARA documents.
6. Save the set, close it, reopen it.
7. Add Melodyne (or any second ARA plugin) to a clip, and note what Live does.
8. Extension: right-click a track → **Auto Malign probe: dump set**. Right-click an arrangement time selection on an audio track → **render selection pre-FX**. Right-click → **set probe gains -6 dB** and watch the probe knobs move.

## Send back
- `probe-log.txt` and `probe-summary.txt` from `Documents\Auto Malign ARA Probe\`
- the newest `set-dump-*.json` (its path is printed in the extension terminal) and the terminal text
- a line on anything you saw: did audio play through the probe, did the editor open inside Live, what the second ARA plugin did.

## Probe 0.2 re-test (short)
Replace the `.vst3` with 0.2 (and drop the 0.2 `.ablx` onto Settings → Extensions). Then:
1. Open a set with 2–3 audio clips, put the probe on them, wait 5 seconds, press play for ~10 seconds.
2. Right-click a track → **Auto Malign probe: dump set** (this time the set has clips).
3. Right-click an arrangement time selection on an audio track → **render selection pre-FX**.
4. Right-click → **set probe gains -6 dB** and check the knobs moved.
Send `probe-summary.txt`, and the newest `set-dump-*.json`. The log only if the summary is unclear.
