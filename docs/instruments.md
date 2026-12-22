# Instruments

Every instrument is described by a profile in [`profiles/`](../profiles/). The profile says which notes the instrument plays and how its lights are laid out. The format is documented in [profiles/README.md](../profiles/README.md).

## Keyboards

### Octave LED bars (recommended)

Each octave bar is designed to carry 12 LEDs placed at real key spacing, with black-key LEDs set back to line up with the black keys. The bars are designed to daisy-chain end to end through edge connectors, with short end bars for the keys left over at each end of a 61, 76 or 88 key keyboard. No bar has been made yet. The profile uses `"layout": "per-key"` and every key gets exactly one LED.

### LED strip

A plain WS2812B strip is designed to work too, through a profile that picks the nearest light for each key. It has not been tried on a real keyboard. The profile uses `"layout": "strip"` with the strip's `density_per_m`. The hub computes each key's centre from the white-key width to pick the nearest LED. At 144 LEDs per metre an 88-key keyboard needs 176 LEDs, which is a 2 m strip cut after the 176th LED.

### Lining the lights up

1. Set `offset` so the lowest key's LED is lit when that key is pressed.
2. Play the highest key. If its light is off by one or two LEDs, adjust `white_key_mm` in steps of 0.1 mm until both ends line up.
3. If the lights run the wrong way, set `reversed` to `true`.

> [!TIP]
> Most full-size keyboards have a white key pitch between 23.3 mm and 23.6 mm. Measure across seven white keys (one octave) and divide by seven for the most accurate value.

## Guitars

A fretboard profile lists the open-string notes and the number of frets. The fret bar is designed as a grid with one LED per string per fret. After `offset` LEDs the grid runs along the lowest string from fret 1 to the last fret, then along the next string. `serpentine` is `true` when every second string runs the other way, which is how most flexible grids are wired. `reversed` mirrors the whole grid for a data line that enters at the far end. A grid holds at most 150 LEDs, offset included.

A note appears at several places on a guitar neck. The hub's fret mapper (`firmware/lib/fretmap`) finds every string and fret where a note can be played and the LED for each. An open string has no LED, because the grid starts at fret 1, so the open-string position of a note lights nothing.

No fret bar has been built and the hub cannot light one yet. It stores a fretboard profile but refuses to make it the active profile, with a message that says why. A hub that finds a fretboard active at start-up lights the keys with the built-in 88-key profile and says so on serial.

## Adding an instrument

See [CONTRIBUTING.md](../CONTRIBUTING.md) and [profiles/README.md](../profiles/README.md). A new profile is one JSON file, which makes it a small first contribution.
