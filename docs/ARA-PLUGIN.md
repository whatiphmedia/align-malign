# Auto Malign ARA 0.1.1 (ARA phase 2: shell + learning)

What it does now: learns every clip that uses it, as one session. It does **not** process audio yet (phase 3): clips play dry, resampled to the set's rate.

## Install
Copy `Auto Malign ARA.vst3` to `C:\Program Files\Common Files\VST3\`, then rescan plugins in Live 13.
The probe can stay installed. Remove it once you no longer need it.

## Where to put it (Live 13, Arrangement View)
| Place | What it does | Needed? |
|---|---|---|
| **Clip View > ARA slot** on each audio clip | Joins that clip to the Auto Malign session: it is read, learned and (from phase 3) processed. | **Yes: every clip you want aligned.** |
| Track device (Device View) | A plain instance: audio passes through. It doesn't learn or process. It only opens the same session window. | No (from phase 4: an optional per-track panel) |
| Main track device | The same, today. From phase 4: the session window (big knob, Master finishing). | Not yet |

- All clips with Auto Malign ARA in one set form **one session**, across tracks. Clips without it are not part of the session.
- One clip takes one ARA plugin. Other clips can still use Melodyne.
- Don't also put the normal **Auto Malign** VST3 on those tracks. It would learn the same audio a second time.
- The window's first line says where that instance sits (clip or track device).

## Test in Live 13 (Arrangement View)
1. Add **Auto Malign ARA** in Clip View to the clips on 2+ audio tracks. Include one clip at another sample rate (e.g. a 48 kHz file in a 44.1 kHz set).
2. Open the device. The top panel shows the session: tracks, clips, role, phrases/onsets, % active, and how each track was learned. The bottom panel is the live log.
3. Check:
   - **Reading:** a `read ... via ARA` line per source. The 48 kHz clip now **plays** (resampled).
   - **Learning:** each track says `learned`. Tempo and key are shown.
   - **Debounced re-learn:** drag a clip along the timeline. One `sync: updated` should arrive ~0.3 s after you let go, and the track says `re-learned a-b s`, not a whole re-learn.
   - **Cache:** save, close and reopen the set. Tracks should say `cache` and the sync should be fast.
   - **Re-learn all** ignores the cache.
   - **Take lanes** are listed as not in the session.
4. Send me `Documents\Auto Malign\ARA\ara-log.txt` (or press **Copy log** and paste it).

Cache: `Documents\Auto Malign\ARA cache\` (safe to delete).
