# Auto Malign Probe4: milestone 4.0 probes (Live 13)

What it measures: P1 solo + routing + local IPC (Extension and Remote Script), P2 song position across instances under
delay compensation, P3 Link ID → track mapping, P4 cross-track timing (minimum lookahead) and latency while bypassed.
The probe doesn't change the sound except "Latency", which delays its own output by that many samples.

## Install
- **Action:** close Live. Put `auto-malign-set-dump-0.3.0.ablx` (sent in chat) in this `Probe4` folder or leave it in Downloads.
- **Action:** double-click `install-probe4.bat` (say Yes to the admin prompt). It copies the probe plugin to
  `C:\Program Files\Common Files\VST3\`, the updated control surface script to
  `Documents\Ableton\User Library\Remote Scripts\AutoMalign\`, and opens Explorer on the .ablx.
- **Action:** open Live. Settings → Extensions: drag the .ablx onto that page (replaces 0.2).
  Settings → Link, Tempo & MIDI → Control Surface: pick "AutoMalign" (if already picked: None, then back).

## Set (44.1 kHz, any buffer to start)
Rename the **tracks** (not clips, not devices): the summary labels each probe by its track name.

| Track (rename to) | Content | Probe4 devices, in order |
|---|---|---|
| **A** (audio) | a clip with clear hits (drum loop or the Cannonball lead) at bar 1 | Probe4, Latency 0 |
| **B** (audio) | a copy of the same clip at the same position | 1st Probe4: Latency **4096** ("B-lat") · 2nd Probe4: Latency 0 |
| **G** (group: select A and B, Ctrl+G) | none | Probe4, Latency 0 |
| **Main** | none | Probe4, Latency 0 |

Plus a send from A to Return A at any amount (routing check only).

Note: "B-lat" below = the **first** Probe4 on track B. It's the only device you change during the runs; the other four just observe.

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
