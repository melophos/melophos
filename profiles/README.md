# MELOPHOS instrument profiles

An instrument profile describes which notes an instrument can play and how its lights are laid out. The hub parses a profile the Studio sends it with the same limits as [`schema.json`](schema.json) and its built-in default is [`piano-88.json`](piano-88.json). The tests of the firmware, the server and the Studio read these files to check their own mapping and limits against them. The simulator plays notes from whichever profile it is given with `--profile`. The Studio does not load these files yet: it carries a copy of `piano-88`.

> [!NOTE]
> This is a read-only copy published from [melophos/melophos](https://github.com/melophos/melophos). Open issues and pull requests there.

## Profiles

| File | Instrument | Light layout |
| --- | --- | --- |
| [`piano-88.json`](piano-88.json) | 88-key keyboard, A0 to C8 | One LED per key (octave bars) |
| [`piano-88-strip-144.json`](piano-88-strip-144.json) | 88-key keyboard, A0 to C8 | 144 LED/m strip |
| [`piano-76.json`](piano-76.json) | 76-key keyboard, E1 to G7 | One LED per key |
| [`piano-61.json`](piano-61.json) | 61-key keyboard, C2 to C7 | One LED per key |
| [`guitar-6-standard.json`](guitar-6-standard.json) | Six-string guitar, standard tuning, 22 frets | Grid, one LED per string and fret |

## Format

Every profile validates against [`schema.json`](schema.json) (JSON Schema 2020-12).

| Field | Applies to | Meaning |
| --- | --- | --- |
| `$schema` | all | Optional. Where the schema is, for an editor: 1 to 80 characters with the same rule as `name` |
| `id` | all | Lowercase letters and digits joined by single dashes, up to 32 characters, also the file name |
| `name` | all | 1 to 64 printable ASCII characters without `"` or `\` (the hub reads no JSON escapes and keeps 64 bytes) |
| `type` | all | `keyboard` or `fretboard` |
| `notes.lowest`, `notes.highest` | keyboard | MIDI note numbers of the lowest and highest keys (middle C is 60) |
| `geometry.white_key_mm` | keyboard | Width of one white key, used to place LEDs on a strip |
| `strings` | fretboard | Open-string MIDI notes, lowest string first |
| `frets` | fretboard | Number of frets |
| `leds.layout` | all | `per-key` (one LED per key), `strip` (fixed-density strip) or `grid` (strings by frets) |
| `leds.density_per_m` | strip | LEDs per metre of the strip |
| `leds.offset` | all | LEDs to skip before the first key or fret, 0 to 32 |
| `leds.reversed` | all | `true` when the data line enters from the high end |
| `leds.serpentine` | grid | `true` when every second string's row runs the other way |
| `room_lights.ddp` | all | `true` to have the hub send this profile's notes to the room controller over DDP, once the hub has the controller's address. Off when left out. See [firmware/docs/room-lights.md](../firmware/docs/room-lights.md) |

A keyboard uses `per-key` or `strip` and never has `strings`, `frets` or `serpentine`. A fretboard uses `grid` and never has `notes` or `geometry`. The grid starts after the offset at fret 1 of the lowest string, runs along that string to the last fret and then along the next string. An open string has no LED.

## Adding a profile

1. Copy the closest existing profile and give it a new `id` and file name.
2. Check the key range against the instrument's manual. Most 88-key instruments run from MIDI 21 to 108.
3. Validate it:

   ```bash
   python -m jsonschema --instance your-profile.json schema.json
   ```

   Then run `python check_profiles.py` to check every profile, that each `id` is its file name and that each file in [`invalid/`](invalid/) fails for the reason given in [`invalid/expected.tsv`](invalid/expected.tsv).

4. Open a pull request against `melophos/melophos`.

## Limits

The schema bounds everything the hub has to allocate or index: ids up to 32 characters, names up to 64, white keys 5 to 50 mm, strip density 10 to 300 LEDs per metre, offsets 0 to 32, up to 8 strings and up to 36 frets. The hub applies the same numbers. It keeps `white_key_mm` to 0.01 mm and `density_per_m` to 0.1 LEDs per metre.

The files in [`invalid/`](invalid/) are profiles that must be refused, at least one for each rule. [`invalid/expected.tsv`](invalid/expected.tsv) gives every schema error each file must cause and the message the hub must give for it. `check_profiles.py` and the firmware's `test_profile` both read it. `check_profiles.py` refuses `NaN`, `Infinity` and a file that is not UTF-8 as not JSON. Python's reader would otherwise take `NaN`, which the hub refuses.

The schema and the hub refuse the same files apart from the rules below, which only the hub applies. Their files pass the schema on purpose (`FIRMWARE_ONLY` in `check_profiles.py`).

Three could be written in the schema only by listing every allowed combination of values. That would make the schema many times its size and its error would name a combination instead of the rule, so we keep them in the hub with its own sentence:

- a keyboard that needs more LEDs than the hub's 180
- a grid of more than 150 LEDs (strings times frets, plus the offset)
- `notes.lowest` above `notes.highest`

The rest cannot be written in a schema at all. A schema sees the document after a JSON reader has decoded it, while the hub reads the text itself:

- the same key twice in one object, at any depth, because a reader keeps only the last
- any escape in a string, such as `\u0050`
- a number with an exponent, such as `2.35e1`
- a number with more than 6 decimal places
- a file over 1024 bytes

`name-escape` holds `\"`. The schema refuses it for the quote the escape stands for and the hub refuses it for the escape itself, as it refuses every escape.

The hub can store a fretboard profile but cannot light a fret bar yet, so it refuses to make one the active profile and says so.

## Licence

GNU Affero General Public License v3.0 or later, see [LICENSE](LICENSE).
