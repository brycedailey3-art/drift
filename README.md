# Drift v2 by j5002

One-knob VST3 effect (Windows 64-bit). One huge knob.

- Left = dry signal.
- Turn right = more effect: a filter envelope on each note, plus vibrato
  and flutter. All three grow with the knob.
- Latency: about 8 ms (delay line only).

## Step sequencer (new in v2)

16 steps, one bar, one 16th note per step, synced to host tempo.
Higher step = more knob = more effect. The big knob follows the steps
live as they play. Drag up/down in a column to set a step; drag across
columns to draw several steps. Drag the big knob while SEQ is on to
flatten all 16 steps to one value. Turn SEQ off to drive the effect
with the manual knob, as in v1. RATE sets how long each step lasts:
1/4, 1/8, 1/16 (default) or 1/32 of a note. STEPS sets how many steps
play and show in the grid: 8 or 16 (default). Steps 8-15 stay stored
but inactive in 8-step mode.

## Install

1. Close Studio One.
2. Delete the old `Drift v1.vst3` folder first (the installer also
   removes any old `Drift v*.vst3` for you).
3. Unzip `drift-v2.zip`.
4. Double-click `Install Drift.bat`.
5. Click Yes on the admin prompt.
6. Open Studio One and rescan plugins.

`Install Drift.bat` removes any old `Drift v*.vst3` from
`C:\Program Files\Common Files\VST3\` and copies the new one there.
If Studio One is open it warns you; it never force-closes anything.

Fallback (only if the .bat fails): copy `Drift v2.vst3` by hand into
`C:\Program Files\Common Files\VST3\`, then rescan in Studio One.
