# Race Callouts

A Swofty addon for F1 25 (`crew8006.race-callouts`).

Shows messages in the race HUD: halfway, final lap, weather changes, safety car, virtual safety car, formation lap, green, yellow and red flags, fastest lap and personal best, close fights and teammate swaps.

## Files

- `race_callouts.cpp` — the addon source.
- `swofty.json` — the addon manifest.
- `CHANGELOG.md` — release notes for 1.1.0.

## Build

Needs the Swofty SDK headers in `native\include`. From the addon folder:

```
cl /nologo /LD /O2 /EHsc /std:c++latest /Zc:preprocessor /I"native\include" /Fe:"native\race_callouts.dll" "race_callouts.cpp"
```

## Licence

All rights reserved. Copyright (c) 2026 Crew8006.
