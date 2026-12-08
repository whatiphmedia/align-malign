# Auto Malign ARA 0.1.9 (ARA phase 3: processing + playback)

What it does now: learns every clip that uses it, as one session, and **plays the processed session**. Clips on Double tracks play flam-fixed and split. With Pocket on, Beat tracks play pocketed. Other clips play dry, resampled to the set's rate. The session effects (reverb, delay, throws, freeze...) play on the Main track device.

## Install
Copy `Auto Malign ARA.vst3` to `C:\Program Files\Common Files\VST3\`, then rescan plugins in Live 13.

## Where to put it (Live 13, Arrangement View)
| Place | What it does | Needed? |
|---|---|---|
| **Clip View > ARA slot** on each audio clip (the **clip instance**) | Joins that clip to the session. The clip is read, learned and processed. | **Yes: every clip you want in the session.** |
| Track device on an audio track (a **track instance**) | Passes audio through and opens the session window. | No |
| Device on the **Main** track (the **Main instance**) | Plays the session effects. It turns on by itself when Live reports the track name "Main". Otherwise, tick **Play session FX here**. | Only when an effect is on |

- All clips with Auto Malign ARA in one set form **one session**, across tracks.
- Turn on **Play session FX here** on exactly one device. The status line warns when more than one plays.
- Don't also put the normal **Auto Malign** VST3 on those tracks.

## Roles: you set them (name tags until the phase-4 groups UI)
Nothing is detected or guessed. Add a tag to the **Live track name**, or name the track exactly the role word (`lead`, `double`, `fx`...):
| Tag | Role | What happens |
|---|---|---|
| `[lead]` | lead | the reference of the vocals: never changed |
| `[double]` | double | flam-fixed to its lead and split (with several leads: the one it shares the most notes with) |
| `[harmony]` | harmony | in the vocal bus, not time-corrected |
| `[beat]` | beat | gets the phase pocket (when Pocket is on) |
| `[fx]` | printed FX | a printed effect WAV (e.g. the vocals' reverb): part of the vocal bus, not used for phrase/gap triggers or as an effect source |
| `[return]` | return | a real return (send) track: left out |

An untagged track has no role (other).

## What 0.1.7 changes in the sound
- **Flam fix v2:** each double is time-warped smoothly onto the lead's consonants (pitch kept, no cuts), so nothing repeats or drops out. Offsets under 5 ms are left alone.
- **Doubles keep their pan.** The preset "Doubles: tight" still centres them.
- **Level stage, "balance as recorded":** after alignment, each vocal-group track gets one gain, so its share of the group and the group's level match the recording.
- **Pocket default: 50 %.**

## Controls in the debug window (until the phase-4 UI)
- **Preset...**: applies a Studio preset.
- **Bypass (A/B)**: every clip plays dry, with no effects. Instant.
- **Listen: changes only**: clips play only what Auto Malign changes (processed minus dry). Silence means nothing is processed there.
- **Doubles** and **Pocket** toggles.
- The settings are saved in the Live set.
- The second status line shows what is processed, where the effects play, the tempo source (Live or detected) and the render time.
- **Process on solo** (0.2.0, default OFF): with it OFF, a track you solo in Live plays its clips dry, and the session FX on Main are left out while any track is soloed (10 ms fade). Tick it to keep processing while soloing. Needs the AutoMalign Control Surface (Remote Script 4.2.0); without it the window says "Live link not connected" and processing stays on. Not saved in the set yet (4.3).
- **Live routing** (top of the window): the tracks, groups, returns and Main as the Remote Script reports them, each Auto Malign's L_up (latency in front of it), and which ARA clip track maps to which Live track ("DRY (solo)" or "processed"). Also written to `Documents/Auto Malign/ARA/live-graph.txt`.

## Test in Live 13 (Arrangement View)
Use a lead vocal plus at least one double (same words and notes) on separate tracks, and a beat track.
1. **Action:** add Auto Malign ARA to every clip of those tracks (**clip instances**).
2. **Action:** open any clip instance and check:
   - The Double track's role is `double of <lead>`, and the second status line shows `1 processed track(s)` (or more).
   - Play with **Listen: changes only** on. You should hear the Double's changes; silence means nothing is processed. Then turn it off and toggle **Bypass (A/B)** while playing. Each toggle should switch at once, without a click.
   - `tempo ... (Live)` matches the set's tempo. The log has a `Live tempo:` line; send it even when it says `none`.
3. **Action:** drag a Double clip along the timeline while playing. Until `render v…` appears in the log, that clip plays **dry**, never stale audio. Then it plays processed again.
4. **Action:** put a plain Auto Malign ARA device on the **Main** track (**Main instance**). Open it and check that **Play session FX here** is ticked (tick it if not). Choose the preset **Vocal space** and play: delay throws should appear on phrase ends.
5. **Action:** with Vocal space on, export the arrangement (File > Export Audio/Video). Check that the export has the processing and the throws. The log shows `offline render waited ...` if it had to wait.
6. **Action:** save, close and reopen the set. Vocal space should still be on (log: `archive: settings restored`, then `settings from the Live set applied`).
7. **Action:** send me `Documents\Auto Malign\ARA\ara-log.txt` (or press **Copy log** and paste it).

**Note:** warped/stretched clips are still varispeeded for learning and playback, and the session timeline starts at host time 0.

Cache: `Documents\Auto Malign\ARA cache\` (safe to delete).
