# Drift v1 by j5002

One-knob VST3 effect (Windows 64-bit). One huge knob.

- Left = dry signal.
- Turn right = more effect: a filter envelope on each note, plus vibrato
  and flutter. All three grow with the knob.
- Latency: about 8 ms (delay line only).

## Install

1. Close Studio One.
2. Unzip `drift-v1.zip`.
3. Double-click `Install Drift.bat`.
4. Click Yes on the admin prompt.
5. Open Studio One and rescan plugins.

`Install Drift.bat` removes any old `Drift v*.vst3` from
`C:\Program Files\Common Files\VST3\` and copies the new one there.
If Studio One is open it warns you; it never force-closes anything.

Fallback (only if the .bat fails): copy `Drift v1.vst3` by hand into
`C:\Program Files\Common Files\VST3\`, then rescan in Studio One.
