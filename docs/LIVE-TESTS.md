# Auto Malign Live tests (milestone 4.1b)

One command per test round: the runner builds the set in Live, plays the runs, asks only for what Live can't automate
(export, buffer size), and writes **one summary file** to paste in the chat.

## One-time setup
- **Action:** install Python 3 from python.org (tick "Add python.exe to PATH"), if `py` doesn't work in a terminal yet.
- **Action:** Live: Settings > Link, Tempo & MIDI > Control Surface = **AutoMalign** (already done if you ran Probe4).

## Each round
- **Action:** start Live (fresh, if the plan says so), open a new empty Live Set.
- **Action:** in the build zip's `Live tests` folder, double-click `run-live-test.bat` and pick the plan (or run
  `run-live-test.bat probe4`). If it says the Remote Script was updated: Control Surface None, then AutoMalign.
- **Action:** follow the `>>> MANUAL STEP` lines only; everything else runs by itself. Ctrl+C stops (a summary is still written).
- **Action:** paste the summary in the chat (it's on the clipboard; file: `Documents\Auto Malign Tests\<plan>-<date>-summary.txt`).

## Notes
- **Note:** `set.clear` deletes every track of the **open** set, after a y/N question, and refuses a set that has clips.
- **Note:** the runner remembers answers (e.g. the clip path) in `Documents\Auto Malign Tests\runner-vars.json`; add `--ask` to change them.
- **Note:** steps Live's API may not offer (grouping tracks, loading a clip or a VST3) fall back to a manual step if they fail; the summary says which ones did.
- **Note (dev):** `python tests/live/mock_live.py <plan>` checks a plan against a fake Live before a round; `--dry-run` lists the steps.
- **Note (dev):** command port: UDP JSON on 127.0.0.1:47865, `{"id","cmd","args"}` → `{"id","ok","result"|"error"}`; commands in `live/AutoMalign/__init__.py` (`_Commands`).
