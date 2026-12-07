# Auto Malign Probe4: milestone 4.0 probes (Live 13)

What it measures: P1 solo + routing + local IPC (Extension and Remote Script), P2 song position across instances under
delay compensation, P3 Link ID → track mapping, P4 cross-track timing (minimum lookahead) and latency while bypassed.
The probe doesn't change the sound except "Latency", which delays its own output by that many samples.

## Install
- **Action:** copy `Probe4/Auto Malign Probe4.vst3` to `C:\Program Files\Common Files\VST3\`, then rescan plug-ins in Live.
- **Action:** install the Extension `auto-malign-set-dump-0.3.0.ablx` (sent separately in chat: the SDK may not go in this public repo, so CI cannot build it) (drop it on Settings → Extensions; it replaces 0.2).
- **Action:** install the updated control surface script: copy `Ableton Live control surface/AutoMalign/__init__.py` over
  `Documents\Ableton\User Library\Remote Scripts\AutoMalign\__init__.py`. In Settings → Link, Tempo & MIDI → Control Surface,
  pick "AutoMalign" (if it's already picked, switch it to None and back so the new script loads).

## Set (44.1 kHz, any buffer to start)
Five Probe4 instances. Rename each device (right-click → Rename) so the steps below are unambiguous.
- **Track 1 "A":** an audio clip with clear transients (a drum loop or the Cannonball lead), at bar 1. Device: Probe4 renamed **A-obs** (Latency 0).
- **Track 2 "B":** the *same* clip at the same position. Devices in order: Probe4 renamed **B-lat** (Latency **4096**), then Probe4 renamed **B-obs** (Latency 0).
- **Group "G":** select A and B, Ctrl+G. On the group track: Probe4 renamed **G-obs** (Latency 0).
- **Main:** Probe4 renamed **Main-obs** (Latency 0).
- A send from A to Return A at any amount (routing check only).

Note: B-lat is the latency source and the bypass subject. The four "-obs" instances only observe.

## Runs (play from bar 1 for about 8 s each, then Stop and wait 2 s)
1. **Action:** play. (Baseline.)
2. **Action:** turn **B-lat** off with its device power button. Play.
3. **Action:** turn **B-lat** back on, set its Latency to **1024**. Play.
4. **Action:** on **B-lat** set "Report 0 when bypassed" to **Off**, then turn it off with the power button. Play. Then turn it back on.
5. **Action:** File → Export Audio/Video, Main, 8 s, any file name. (Offline run.)
6. **Action:** Settings → Audio → buffer size **128**. Play.

## Solo (no playback needed)
7. **Action:** solo A. Wait 1 s. Unsolo. Solo G. Wait 1 s. Unsolo. Ctrl-click solo A and Return A. Wait 1 s. Unsolo all.
8. **Action:** right-click any track → "Auto Malign probe4: send set now".

## Send back (2 files)
- `Documents\Auto Malign Probe4\probe4-summary.txt` (rewritten every 2 s; paste the whole file).
- `probe4-ext.json` from `C:\Users\<you>\AppData\Local\Ableton\Extensions Data\krackill.auto-malign-set-dump\` (if it's missing, say so).
- Not needed unless something looks wrong: `probe4-log.txt` in the same folder as the summary.

## Reading the summary (notes)
- "P2 lag X vs Y": how many samples Y's signal is late against X's at the same reported song position. **0 between A-obs and B-obs** = Live reports PDC-corrected positions.
- "P4 … behind by max N": when one instance starts a block, how many samples another instance still has to write. The worst value over the reference pairs = minimum lookahead.
- Run 2/4: whether "Device Off" calls processBlockBypassed or stops calling the plugin, and whether the latency reported then reaches delay compensation (B-obs vs A-obs lag stays 0 → yes).
