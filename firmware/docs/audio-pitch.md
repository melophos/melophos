# Guitar notes from audio

The pitch detector in [`lib/pitch`](../lib/pitch) reads one guitar note at a time from audio samples. It covers E2 (82.4 Hz) to E6 (1 319 Hz) with margin: 80 Hz to 1 500 Hz. A tone outside that range reads as no note. At the low end a sine or sawtooth read in every window from 79.82 Hz up at 44.1 kHz and from 79.94 Hz up at 46 and 48 kHz. At the top the limit is checked on whole lags, so no window read from 1 547.2 Hz at 44.1 kHz, 1 559.2 Hz at 46 kHz and 1 523.7 Hz at 48 kHz. It takes audio at any rate from 44.1 to 48 kHz and refuses any other rate.

Status: the detector is tested on synthetic samples on the host. It compiles on its own with the ESP32-S3 toolchain (see [Compile check](#compile-check)), but the board build does not include it yet. Nothing reads the jack and nothing calls the detector. Real guitar input, the jack's analogue front end and a hexaphonic pickup have not been tried. Awaits a board.

## Method

The detector is YIN (de Cheveigné and Kawahara, "YIN, a fundamental frequency estimator for speech and music", 2002). It follows steps 2 to 5 of the paper. For every lag it works out how much the window differs from a copy of itself shifted by that lag. It divides each difference by the running mean of the differences so the threshold means the same at every lag. It then takes the first dip that falls under a threshold of 0.15, judging each dip by the bottom of a parabola through it. The paper uses 0.1. The period comes from a parabola through the raw differences at that dip, which places it between samples.

YIN looks for the period, not the loudest partial. A tone whose fundamental is weaker than its harmonics still reads at the right octave while it has odd partials, as a plucked string does. A tone of only a fundamental and a stronger second harmonic reads an octave up once the fundamental is 0.29 of the harmonic or less (0.23 at the paper's 0.1). A string seen by a pickup that senses its velocity has a second harmonic at most twice its fundamental, so it stays clear of that: bridge and neck pickup models plucked from 0.09 to 0.31 of the string read their own note in the tests.

The threshold of 0.15 is a choice against the paper's 0.1, measured outside the test suite on a plucked string model at 48 kHz:

- What it gains: with white noise 5 to 20 dB under the note (12 544 windows, E2 to E6) it read 93 wrong notes and 2 423 windows with no note, against 104 and 4 249 at 0.1. A note decaying over a 50 Hz buzz at -60 dBFS, read end to end for 4 s, gave 7 wrong windows against 34. In the test below, noise 10 dB under B5 and E6 reads no wrong note. At 0.1 B5 read 32 wrong notes in 40 windows and E6 read 40.
- What it costs: the octave margin above (0.29 against 0.23). The wrong notes in white noise come with noise 7 to 8 dB under the note rather than 9 to 10 dB. A note decaying over a louder buzz at -45 dBFS gave 367 wrong windows against 256.

It needs one period of the lowest note to compare plus one more to slide over, so the window is short. A spectrum would need several periods for the same resolution. The longest lag is one past the period of 80 Hz, so a dip there can be seen to bottom out.

| Rate | Window | Length | Longest lag | Work a window |
| --- | --- | --- | --- | --- |
| 44.1 kHz | 1 106 samples | 25.1 ms | 553 | 307 468 pairs |
| 48 kHz | 1 202 samples | 25.0 ms | 601 | 363 004 pairs |

A pair is one lag at one sample: a subtract and a multiply-add. The difference function takes the longest lag squared (553 lags of 553 samples at 44.1 kHz), then three lags are worked out again for the period. A window with no note skips those three. Silence takes no pairs, since the gate stops it first. The counts come from a copy of the code that counted every pair.

It uses single precision float throughout, since the ESP32-S3 has a single precision FPU and no double precision one. A window whose RMS about its own mean is under 0.003 of full scale (about -50 dBFS) counts as silence. The level is measured about the mean because YIN ignores a DC offset: counted with the offset, a hum far under the gate read as a note once the input sat a little off zero.

### Cost on the chip

Compiled for the ESP32-S3 with `-Os`, the inner loop is 8 instructions a pair: two loads, a subtract, a multiply-add, two address steps and the loop's test and jump. At 48 kHz that is about 2.9 million instructions a window, so at least about 2.9 million cycles. At 240 MHz that is at least about 12 ms, half of a 25 ms window. Any stall adds to it. This is an estimate only: nothing has been timed on the chip and only a board can confirm it.

The tests read windows 64 samples apart. That hop is a host test setting that times a note change finely. At 48 kHz it is 750 windows a second, far more than the estimate above allows on the chip. Read end to end instead (a hop of one window, each sample read once, about 40 windows a second), the new note was first read 1 003 to 1 971 samples (22.7 to 44.7 ms) after the change at 44.1 kHz. At 48 kHz it was 1 072 to 2 124 samples (22.3 to 44.2 ms). The spread depends on where in a window the change falls.

## Where it differs from the paper

Both parabolas follow the paper. These differ:

- It searches only 80 Hz to 1 500 Hz. The search starts at lag 2: a dip under the shortest lag of the range is a tone over 1 500 Hz, which reads as no note rather than as a wrong note at a multiple of its period. A tone under 80 Hz has no dip in the search, since its difference is still falling at the longest lag, so it reads as no note too. The limit is checked on whole lags, so 1 520 Hz still reads true at both rates while 1 550 Hz is refused.
- The threshold is 0.15, not the paper's 0.1 (see [Method](#method)).
- When no dip falls under the threshold, the paper takes the deepest dip of all. The detector reads no note instead.
- It stops at step 5. Step 6, which looks again around each estimate for a better one nearby, is not done.
- The silence gate is an addition.

## Measured on synthetic samples

From `pio test -e native -f test_pitch -v`. The tones are 82.41, 91.3, 110, 146.83, 196, 246.94, 329.63, 440, 659.26, 1 000 and 1 318.51 Hz. Errors are against the frequency generated.

| Test | 44.1 kHz | 48 kHz |
| --- | --- | --- |
| Pure tones, three starting phases each: worst error | 0.025 cents | 0.020 cents |
| Pure tones at 80 and 1 500 Hz: worst error | 0.056 cents | 0.044 cents |
| Sawtooth with the fundamental at a quarter (the second harmonic twice as strong): worst error | 1.325 cents | 1.713 cents |
| The same with the fundamental at a tenth | 1.332 cents | 1.721 cents |
| The same with no fundamental at all | 1.332 cents | 1.721 cents |
| A fundamental and its second harmonic only: reads an octave up once the fundamental is this share of the harmonic or less | 0.29 | 0.29 |
| White noise at 0.3 of full scale: windows read as a note | 0 of 500 | 0 of 500 |
| A2 to E4, windows 64 samples apart: the new note first read after the change | 961 samples (21.8 ms) | 1 042 samples (21.7 ms) |
| A2 to E4, windows end to end with the change at eight points across a window: the new note first read after the change | 1 003 to 1 971 samples (22.7 to 44.7 ms) | 1 072 to 2 124 samples (22.3 to 44.2 ms) |

Tones at 78 Hz, 73.42 Hz (D2), 1 550 Hz, 1 600 Hz and 2 000 Hz, pure and as a sawtooth, read as no note. In the note change tests every window wholly before the change reads A2 and every window wholly after it reads E4. A window across the change reads one of the two or nothing.

A plucked string seen by a bridge pickup, at 48 kHz with white noise added. Each cell counts 40 windows as right, wrong and no note:

| Note | Noise 15 dB under | 12 dB under | 10 dB under | 8 dB under |
| --- | --- | --- | --- | --- |
| E2 (82.41 Hz) | 40/0/0 | 40/0/0 | 40/0/0 | 38/0/2 |
| E4 (329.63 Hz) | 40/0/0 | 40/0/0 | 40/0/0 | 32/7/1 |
| B5 (987.77 Hz) | 40/0/0 | 40/0/0 | 40/0/0 | 25/15/0 |
| E6 (1 318.51 Hz) | 40/0/0 | 40/0/0 | 40/0/0 | 1/39/0 |

With noise 10 dB or more under the note no window read a wrong note. Closer to the note's level, the noise lifts the dips at every multiple of the period close to the threshold, so the first dip under it can be the wrong one: with noise 8 dB under, E6 read a wrong note in 39 of 40 windows, B5 in 15 and E4 in 7.

Silence and white noise at about -65 dBFS read as no note. A 110 Hz hum at about -70 dBFS is periodic enough for YIN, so the silence gate is what keeps it from reading as A2. A quiet tone at RMS 0.007 still reads. With a DC offset of 0.003, 0.01, 0.05 or -0.02 added, that hum and a 50 Hz buzz at the same level still read as no note. An E4 on the same offsets reads within 5 cents. On an offset of 0.05 a 110 Hz hum with RMS 0.0029 reads as no note and one with RMS 0.0031 reads A2.

## Known limits

These were measured on synthetic samples outside the test suite, with the same code. Each names the signal used: other signals of the same kind read differently.

- Mains buzz is held off by the silence gate alone. A buzz led by its second harmonic can read as a note once it passes the gate at about -50 dBFS. A 50 Hz buzz with partials at 0.2, 1, 0.1, 0.5, 0.05 and 0.3 read G2 or G#2 in every window from -50 dBFS up. The same shape at 60 Hz read A#2 or B2. With other buzz shapes and random phases, one phase set in six read F#2 (50 Hz) or A#2 (60 Hz) and the rest read no note. A pure 50 or 60 Hz hum is under the range and read as no note at every level tried.
- Chords are not handled. Two plucked notes a fourth or a fifth apart can read as the root one or two octaves down when their shared period is in range: B3 with E4 read E2, A3 with E4 read A2, G3 with D4 read G2 and E4 with B4 read E3. A major third can read too: E4 with G#4 read E2 in 5 of 6 windows with one string model and no note with another. D3 with A3, whose shared period is under 80 Hz, read as no note.
- Heavy clipping can read a note low. A bridge pickup model of E6, hard clipped after 10 or 30 times too much gain, read E5. E4 clipped after 30 times read E3 at 48 kHz. A second string model, with decay and stiffness, read no wrong note under the same clipping, only more windows with no note. Gain staging needs the real jack.
- A sudden DC step inside a window can open the gate, which removes only the window's mean. A step of 0.05 part way through a window with a 50 Hz buzz at RMS 0.0005 read A#5 once at 44.1 kHz. A steady offset, a drift of 0.05 across the window and an 8 Hz rumble of 0.02 read as no note.

## Compile check

From `firmware/`, with the ESP32-S3 toolchain PlatformIO installs (xtensa-esp32s3-elf-g++ 8.4.0). It exits 0 with 1 140 bytes of code. The disassembly shows the 8-instruction loop in `difference`:

```sh
~/.platformio/packages/toolchain-xtensa-esp32s3/bin/xtensa-esp32s3-elf-g++ -std=gnu++11 -Os -mlongcalls \
  -fexceptions -fno-rtti -Wall -Wextra -Werror -Wdouble-promotion -c lib/pitch/pitch.cpp -o /tmp/pitch.o
~/.platformio/packages/toolchain-xtensa-esp32s3/bin/xtensa-esp32s3-elf-objdump -d -C /tmp/pitch.o
```

## Not done

- Real guitar input: a plucked string's attack, its decay and the slight sharpness of the first moments.
- The jack's analogue front end, its gain staging and the audio codec's own filtering.
- Chords and the hexaphonic pickup (one coil per string) from issue #37. A fourth or a fifth can read as its root one or two octaves down.
- Including the detector in the board build, running it on the ESP32-S3 and timing it there.
- Speed-ups, none tried yet: stopping once a dip under the threshold has bottomed out instead of working out every lag first, the difference function by FFT and 16-bit fixed point in place of float.
