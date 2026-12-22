// the single-note detector on synthetic samples only, at 44.1 and 48 kHz: pure tones, a weak fundamental under
// its harmonics, plucked strings at two pickups, the ends of the range and tones past them, plucked notes in white
// noise, silence, a DC offset and the gate's edge, refused rates and a note change read at two hops. Each test
// prints what it measured (pio test -v shows it). Real guitar input, the jack's analogue front end and a
// hexaphonic pickup are not covered.
#include <unity.h>

#include <math.h>
#include <stdio.h>

#include <vector>

#include "pitch.h"

using namespace melophos;

namespace {

const uint32_t kRates[2] = {44100, 48000};
// the open strings, the 12th fret of the high E, two off-grid pitches and the top of the range
const float kTones[] = {82.41f, 110.0f, 146.83f, 196.0f, 246.94f, 329.63f, 440.0f, 659.26f, 1000.0f, 1318.51f, 91.3f};
const double kPi = 3.14159265358979323846;

uint32_t rng = 0x9e3779b9u;
float noise() {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return (float)((double)rng / 4294967295.0 * 2.0 - 1.0);
}

// a band-limited sawtooth: harmonic k at 1/k, the fundamental scaled by `fundamental`, nothing past 0.45 of
// the rate so no partial folds back
std::vector<float> tone(uint32_t rate, float hz, size_t n, float fundamental, int harmonics, double phase) {
    std::vector<float> out(n);
    for (size_t i = 0; i < n; i++) {
        double t = (double)i / rate;
        double v = 0;
        for (int k = 1; k <= harmonics; k++) {
            if (hz * k > 0.45 * rate) {
                break;
            }
            double amp = (k == 1 ? fundamental : 1.0) / k;
            v += amp * sin(2 * kPi * hz * k * t + phase * k);
        }
        out[i] = (float)(0.4 * v);
    }
    return out;
}

// any set of harmonics: harmonic k at amps[k - 1], with the same limit as tone()
std::vector<float> partials(uint32_t rate, double hz, size_t n, const std::vector<double> &amps, double phase) {
    std::vector<float> out(n);
    for (size_t i = 0; i < n; i++) {
        double t = (double)i / rate;
        double v = 0;
        for (size_t k = 1; k <= amps.size(); k++) {
            if (hz * k > 0.45 * rate) {
                break;
            }
            v += amps[k - 1] * sin(2 * kPi * hz * k * t + phase * k);
        }
        out[i] = (float)v;
    }
    return out;
}

// a plucked string seen by a pickup that senses the string's velocity: plucked at `pluck` of its length with the
// pickup at `pickup`, so harmonic k is at sin(k pi pluck) sin(k pi pickup) / k. The default is a bridge pickup
std::vector<double> pluckedString(double pluck = 0.18, double pickup = 0.06) {
    std::vector<double> amps(60);
    for (size_t k = 1; k <= amps.size(); k++) {
        amps[k - 1] = sin(k * kPi * pluck) * sin(k * kPi * pickup) / k;
    }
    return amps;
}

// sets a signal's RMS about its own mean, then adds a DC offset
void setLevel(std::vector<float> &s, double rms, double dc) {
    double mean = 0;
    for (float x : s) {
        mean += x;
    }
    mean /= (double)s.size();
    double square = 0;
    for (float x : s) {
        square += (x - mean) * (x - mean);
    }
    double scale = rms / sqrt(square / (double)s.size());
    for (float &x : s) {
        x = (float)((x - mean) * scale + dc);
    }
}

float centsOff(float got, float want) { return 1200.0f * log2f(got / want); }

void report(const char *what, uint32_t rate, const PitchDetector &d, float worst) {
    char line[160];
    snprintf(line, sizeof line, "%s at %u Hz: window %u samples (%.1f ms), worst error %.3f cents", what, (unsigned)rate,
             (unsigned)d.windowSamples(), 1000.0 * d.windowSamples() / rate, worst);
    TEST_MESSAGE(line);
}

}  // namespace

void setUp() {}
void tearDown() {}

void test_pure_tones_across_the_guitar_range() {
    // the period comes from a parabola through the raw difference function, as in the paper. Through the
    // normalised one it was biased by up to 0.44 cents on these tones
    for (uint32_t rate : kRates) {
        PitchDetector d(rate);
        float worst = 0;
        for (float hz : kTones) {
            for (double phase : {0.0, 1.3, 2.9}) {
                std::vector<float> s = tone(rate, hz, d.windowSamples(), 1.0f, 1, phase);
                PitchDetector::Result r = d.detect(s.data(), s.size());
                TEST_ASSERT_TRUE_MESSAGE(r.voiced, "a pure tone is voiced");
                float off = fabsf(centsOff(r.hz, hz));
                if (off > worst) {
                    worst = off;
                }
                TEST_ASSERT_TRUE_MESSAGE(off < 0.1f, "within a tenth of a cent");
                // a pure tone repeats exactly, so the dip it is read from goes almost to zero
                TEST_ASSERT_TRUE_MESSAGE(r.aperiodicity >= 0.0f && r.aperiodicity < 0.01f, "a pure tone's aperiodicity under 0.01");
            }
        }
        report("pure tones 82 to 1319 Hz", rate, d, worst);
    }
}

void test_a_sawtooth_with_a_weak_fundamental_keeps_its_octave() {
    // the fundamental at a quarter of a sawtooth's (the second harmonic twice as strong), a tenth and missing
    // altogether: the waveform still repeats once a period, which is what YIN looks for
    const float levels[3] = {0.25f, 0.1f, 0.0f};
    for (float level : levels) {
        for (uint32_t rate : kRates) {
            PitchDetector d(rate);
            float worst = 0;
            for (float hz : kTones) {
                std::vector<float> s = tone(rate, hz, d.windowSamples(), level, 30, 0.7);
                PitchDetector::Result r = d.detect(s.data(), s.size());
                TEST_ASSERT_TRUE_MESSAGE(r.voiced, "a harmonic tone is voiced");
                float off = fabsf(centsOff(r.hz, hz));
                if (off > worst) {
                    worst = off;
                }
                TEST_ASSERT_TRUE_MESSAGE(off < 10.0f, "the right octave, within 10 cents");
            }
            char what[64];
            snprintf(what, sizeof what, "sawtooth, fundamental at %.2f", level);
            report(what, rate, d, worst);
        }
    }
}

void test_plucked_strings_at_both_pickups_keep_their_octave() {
    // a string seen by a pickup has a second harmonic at most twice its fundamental (2 cos(pi pluck) cos(pi
    // pickup) times as strong), far from where a lone second harmonic flips the reading an octave up. Bridge and
    // neck pickups, plucked from near the bridge to a third of the way along
    for (uint32_t rate : kRates) {
        PitchDetector d(rate);
        for (double pickup : {0.06, 0.25}) {
            for (double pluck : {0.09, 0.14, 0.2, 0.25, 0.31}) {
                const std::vector<double> amps = pluckedString(pluck, pickup);
                for (float hz : kTones) {
                    for (double phase : {0.0, 1.3}) {
                        std::vector<float> s = partials(rate, hz, d.windowSamples(), amps, phase);
                        setLevel(s, 0.1, 0.0);
                        PitchDetector::Result r = d.detect(s.data(), s.size());
                        TEST_ASSERT_TRUE_MESSAGE(r.voiced, "a plucked string is voiced");
                        TEST_ASSERT_EQUAL_INT_MESSAGE(midiNoteOf(hz, nullptr), r.note, "a plucked string reads its own note");
                    }
                }
            }
        }
        // where the octave error begins for a fundamental under a lone second harmonic: the largest share, in
        // steps of 0.01, that read an octave up
        int firstUp = 0;
        for (int hundredths = 50; hundredths >= 10 && firstUp == 0; hundredths--) {
            for (float hz : {82.41f, 110.0f, 196.0f, 329.63f, 440.0f, 659.26f}) {
                for (double phase : {0.0, 0.7, 1.9}) {
                    std::vector<float> s = partials(rate, hz, d.windowSamples(), {hundredths * 0.004, 0.4}, phase);
                    if (d.detect(s.data(), s.size()).note == midiNoteOf(hz, nullptr) + 12) {
                        firstUp = hundredths;
                    }
                }
            }
        }
        char line[128];
        snprintf(line, sizeof line, "second harmonic only at %u Hz: an octave up once the fundamental is %.2f of it or less",
                 (unsigned)rate, firstUp / 100.0);
        TEST_MESSAGE(line);
        // the threshold sets where this flip falls: 0.29 at 0.15, 0.23 at 0.1. A higher threshold moves it up
        // toward the spectra of real strings
        TEST_ASSERT_TRUE_MESSAGE(firstUp <= 30, "a lone second harmonic flips an octave up only at 0.30 or less");
    }
}

void test_the_ends_of_the_range_read() {
    // 80 Hz is the longest period (a whole 600 samples at 48 kHz) and 1 500 Hz the shortest. The search reaches
    // one lag past the longest period, so a dip there can be seen to bottom out
    for (uint32_t rate : kRates) {
        PitchDetector d(rate);
        float worst = 0;
        for (float hz : {80.0f, 1500.0f}) {
            for (double phase : {0.0, 1.3, 2.9}) {
                std::vector<float> pure = tone(rate, hz, d.windowSamples(), 1.0f, 1, phase);
                PitchDetector::Result r = d.detect(pure.data(), pure.size());
                TEST_ASSERT_TRUE_MESSAGE(r.voiced, "a pure tone at an end of the range is voiced");
                float off = fabsf(centsOff(r.hz, hz));
                worst = off > worst ? off : worst;
                TEST_ASSERT_TRUE_MESSAGE(off < 0.1f, "a pure tone at an end of the range within a tenth of a cent");
                std::vector<float> saw = tone(rate, hz, d.windowSamples(), 1.0f, 30, phase);
                r = d.detect(saw.data(), saw.size());
                TEST_ASSERT_TRUE_MESSAGE(r.voiced, "a sawtooth at an end of the range is voiced");
                TEST_ASSERT_TRUE_MESSAGE(fabsf(centsOff(r.hz, hz)) < 10.0f, "a sawtooth at an end within 10 cents");
            }
        }
        report("pure tones at 80 and 1 500 Hz", rate, d, worst);
        // the limit is checked on whole lags, so a tone up to half a lag past 1 500 Hz still reads true
        std::vector<float> past = tone(rate, 1520.0f, d.windowSamples(), 1.0f, 1, 0.0);
        PitchDetector::Result r = d.detect(past.data(), past.size());
        TEST_ASSERT_TRUE_MESSAGE(r.voiced && fabsf(centsOff(r.hz, 1520.0f)) < 5.0f, "1 520 Hz reads within 5 cents");
    }
}

void test_tones_outside_the_range_are_not_notes() {
    // under 80 Hz, 78 Hz and the D2 of a dropped low string; over 1 500 Hz, 1 550, 1 600 and 2 000 Hz. Each once
    // read as a wrong note: D2 as E2, 1 600 Hz as 1 500 Hz, a 1 600 Hz sawtooth as 800 Hz and 2 000 Hz as 1 000 Hz
    const float outside[] = {78.0f, 73.42f, 1550.0f, 1600.0f, 2000.0f};
    for (uint32_t rate : kRates) {
        PitchDetector d(rate);
        for (float hz : outside) {
            for (int harmonics : {1, 30}) {
                for (double phase : {0.0, 1.3, 2.9}) {
                    std::vector<float> s = tone(rate, hz, d.windowSamples(), 1.0f, harmonics, phase);
                    TEST_ASSERT_FALSE_MESSAGE(d.detect(s.data(), s.size()).voiced, "a tone outside the range is no note");
                }
            }
        }
    }
}

void test_the_nearest_note_and_cents() {
    PitchDetector d(48000);
    std::vector<float> s = tone(48000, 82.41f, d.windowSamples(), 1.0f, 1, 0.0);
    PitchDetector::Result r = d.detect(s.data(), s.size());
    TEST_ASSERT_EQUAL_INT(40, r.note);  // E2
    // a tone 20 cents sharp of A4 and one 20 cents flat of E6 keep their note and report the 20 cents
    const float sharp = 440.0f * powf(2.0f, 20.0f / 1200.0f), flat = 1318.51f * powf(2.0f, -20.0f / 1200.0f);
    s = tone(48000, sharp, d.windowSamples(), 1.0f, 1, 0.0);
    r = d.detect(s.data(), s.size());
    TEST_ASSERT_EQUAL_INT(69, r.note);
    TEST_ASSERT_TRUE_MESSAGE(fabsf(r.cents - 20.0f) < 0.5f, "20 cents sharp reads +20 cents");
    s = tone(48000, flat, d.windowSamples(), 1.0f, 1, 0.0);
    r = d.detect(s.data(), s.size());
    TEST_ASSERT_EQUAL_INT(88, r.note);
    TEST_ASSERT_TRUE_MESSAGE(fabsf(r.cents + 20.0f) < 0.5f, "20 cents flat reads -20 cents");
    float cents = 0;
    TEST_ASSERT_EQUAL_INT(69, midiNoteOf(440.0f, &cents));
    TEST_ASSERT_TRUE(fabsf(cents) < 0.01f);
    TEST_ASSERT_EQUAL_INT(88, midiNoteOf(1318.51f, &cents));  // E6
    TEST_ASSERT_EQUAL_INT(-1, midiNoteOf(0.0f, &cents));
    TEST_ASSERT_TRUE(fabsf(hzOfMidiNote(40) - 82.4069f) < 0.001f);
}

void test_noise_is_not_a_note() {
    for (uint32_t rate : kRates) {
        PitchDetector d(rate);
        int voiced = 0;
        const int windows = 500;
        std::vector<float> s(d.windowSamples());
        for (int w = 0; w < windows; w++) {
            for (float &x : s) {
                x = 0.3f * noise();
            }
            voiced += d.detect(s.data(), s.size()).voiced ? 1 : 0;
        }
        char line[96];
        snprintf(line, sizeof line, "white noise at %u Hz: %d of %d windows voiced", (unsigned)rate, voiced, windows);
        TEST_MESSAGE(line);
        TEST_ASSERT_EQUAL_INT(0, voiced);
    }
}

void test_plucked_notes_in_white_noise() {
    // a plucked note with white noise 15 dB under it reads right in every window. With noise 12 or 10 dB under,
    // no window reads a wrong note. Each dip is judged by the bottom of the parabola through it, as in the paper:
    // judged on whole lags, a high note's narrow dip looked shallower than the wide dips at multiples of its
    // period, so E6 read lower notes. At the paper's threshold of 0.1, B5 and E6 read wrong notes with noise 10 dB
    // under. Noise 8 dB under is only printed
    PitchDetector d(48000);
    const std::vector<double> amps = pluckedString();
    for (float hz : {82.41f, 329.63f, 987.77f, 1318.51f}) {
        char line[200];
        int used = snprintf(line, sizeof line, "%.2f Hz at 48000 Hz in white noise, right/wrong/none of 40:", hz);
        if (used < 0 || used >= (int)(sizeof line)) {
            used = used < 0 ? 0 : (int)(sizeof line) - 1;
        }
        for (int snr : {15, 12, 10, 8}) {
            int right = 0, wrong = 0, none = 0;
            for (int w = 0; w < 40; w++) {
                std::vector<float> s = partials(48000, hz, d.windowSamples(), amps, 0.37 * w);
                setLevel(s, 0.1, 0.0);
                const float spread = (float)(0.1 / pow(10.0, snr / 20.0) * sqrt(3.0));  // noise() has RMS 1 / sqrt(3)
                for (float &x : s) {
                    x += spread * noise();
                }
                PitchDetector::Result r = d.detect(s.data(), s.size());
                if (!r.voiced) {
                    none++;
                } else if (r.note == midiNoteOf(hz, nullptr)) {
                    right++;
                    // the noise keeps the dip off zero: aperiodicity reports it, within the threshold
                    TEST_ASSERT_TRUE_MESSAGE(r.aperiodicity > 0.01f && r.aperiodicity < PitchDetector::kThreshold,
                                             "a noisy note's aperiodicity is over 0.01 and under the threshold");
                } else {
                    wrong++;
                }
            }
            // snprintf gives the length it wanted, not what it wrote, so a full line stops growing at its last byte
            int wrote = snprintf(line + used, sizeof line - used, " %d dB %d/%d/%d", snr, right, wrong, none);
            if (wrote > 0) {
                used += wrote < (int)(sizeof line) - used ? wrote : (int)(sizeof line) - 1 - used;
            }
            if (snr == 15) {
                TEST_ASSERT_EQUAL_INT_MESSAGE(40, right, "every window right with noise 15 dB under the note");
            }
            if (snr >= 10) {
                TEST_ASSERT_EQUAL_INT_MESSAGE(0, wrong, "no wrong note with noise 10 dB or more under the note");
            }
        }
        TEST_MESSAGE(line);
    }
}

void test_silence_and_a_whisper_are_not_notes() {
    for (uint32_t rate : kRates) {
        PitchDetector d(rate);
        std::vector<float> s(d.windowSamples(), 0.0f);
        TEST_ASSERT_FALSE(d.detect(s.data(), s.size()).voiced);
        for (float &x : s) {
            x = 0.001f * noise();  // about -65 dBFS
        }
        TEST_ASSERT_FALSE(d.detect(s.data(), s.size()).voiced);
        // a periodic hum far under the gate (about -70 dBFS) is silence, though YIN alone would read it
        std::vector<float> hum = tone(rate, 110.0f, d.windowSamples(), 1.0f, 1, 0.0);
        for (float &x : hum) {
            x *= 0.0012f;
        }
        TEST_ASSERT_FALSE(d.detect(hum.data(), hum.size()).voiced);
        // a quiet tone just above the gate still reads
        std::vector<float> quiet = tone(rate, 196.0f, d.windowSamples(), 1.0f, 1, 0.0);
        for (float &x : quiet) {
            x *= 0.025f;  // RMS about 0.007
        }
        TEST_ASSERT_TRUE(d.detect(quiet.data(), quiet.size()).voiced);
    }
}

void test_a_dc_offset_does_not_open_the_silence_gate() {
    // YIN ignores a DC offset, so the gate measures the level about the window's mean. With the offset counted,
    // a hum far under the gate read as a note once the input sat a little off zero
    for (uint32_t rate : kRates) {
        PitchDetector d(rate);
        for (double dc : {0.003, 0.01, 0.05, -0.02}) {
            // the 110 Hz hum of the silence test, about -70 dBFS
            std::vector<float> hum = partials(rate, 110.0, d.windowSamples(), {1.0}, 0.0);
            setLevel(hum, 0.00034, dc);
            TEST_ASSERT_FALSE_MESSAGE(d.detect(hum.data(), hum.size()).voiced, "a hum on a DC offset is silence");
            // a 50 Hz mains buzz led by its 100 Hz harmonic, about -70 dBFS
            std::vector<float> buzz = partials(rate, 50.0, d.windowSamples(), {0.2, 1.0, 0.1, 0.5, 0.05, 0.3}, 0.3);
            setLevel(buzz, 0.0003, dc);
            TEST_ASSERT_FALSE_MESSAGE(d.detect(buzz.data(), buzz.size()).voiced, "a buzz on a DC offset is silence");
            // a note on the same offset still reads
            std::vector<float> note = tone(rate, 329.63f, d.windowSamples(), 0.5f, 20, 0.4);
            for (float &x : note) {
                x += (float)dc;
            }
            PitchDetector::Result r = d.detect(note.data(), note.size());
            TEST_ASSERT_TRUE_MESSAGE(r.voiced, "a note on a DC offset is voiced");
            TEST_ASSERT_EQUAL_INT(64, r.note);  // E4
            TEST_ASSERT_TRUE_MESSAGE(fabsf(centsOff(r.hz, 329.63f)) < 5.0f, "a note on a DC offset within 5 cents");
        }
        // the gate's edge on an offset: the level is measured about the mean over every sample of the window, so
        // a hum just under the gate is silence and one just over it reads
        std::vector<float> under = partials(rate, 110.0, d.windowSamples(), {1.0}, 0.3);
        setLevel(under, 0.0029, 0.05);
        TEST_ASSERT_FALSE_MESSAGE(d.detect(under.data(), under.size()).voiced, "RMS 0.0029 on an offset is silence");
        std::vector<float> over = partials(rate, 110.0, d.windowSamples(), {1.0}, 0.3);
        setLevel(over, 0.0031, 0.05);
        PitchDetector::Result r = d.detect(over.data(), over.size());
        TEST_ASSERT_TRUE_MESSAGE(r.voiced, "RMS 0.0031 on an offset reads");
        TEST_ASSERT_EQUAL_INT(45, r.note);  // A2
    }
}

void test_short_input_and_unsupported_rates_are_refused() {
    PitchDetector d(44100);
    std::vector<float> s = tone(44100, 440.0f, d.windowSamples(), 1.0f, 1, 0.0);
    TEST_ASSERT_FALSE(d.detect(s.data(), s.size() - 1).voiced);
    TEST_ASSERT_FALSE(d.detect(nullptr, s.size()).voiced);
    // every rate from 44 100 to 48 000 Hz is accepted: both ends and one between them
    TEST_ASSERT_EQUAL_UINT32(44100, d.sampleRate());
    TEST_ASSERT_EQUAL_UINT32(46000, PitchDetector(46000).sampleRate());
    TEST_ASSERT_EQUAL_UINT32(48000, PitchDetector(48000).sampleRate());
    // a rate outside 44 100 to 48 000 Hz is refused, just outside or far from it
    for (uint32_t rate : {44099u, 48001u, 32000u, 8000u, 4000u, 96000u}) {
        PitchDetector refused(rate);
        TEST_ASSERT_EQUAL_UINT32(0, refused.sampleRate());
        std::vector<float> t = tone(rate, 440.0f, 4096, 1.0f, 1, 0.0);
        TEST_ASSERT_FALSE(refused.detect(t.data(), t.size()).voiced);
    }
}

namespace {

// A2 then E4 with the change after `change` samples, read by windows `hop` samples apart. Checks every window
// and returns how many samples after the change the first window to read E4 ends
long followChange(uint32_t rate, size_t change, size_t hop, float *worst) {
    PitchDetector d(rate);
    const float from = 110.0f, to = 329.63f;
    std::vector<float> s = tone(rate, from, change, 0.5f, 20, 0.0);
    std::vector<float> b = tone(rate, to, rate / 4, 0.5f, 20, 0.4);
    s.insert(s.end(), b.begin(), b.end());
    long firstNew = -1;
    for (size_t start = 0; start + d.windowSamples() <= s.size(); start += hop) {
        PitchDetector::Result r = d.detect(s.data() + start, d.windowSamples());
        size_t end = start + d.windowSamples();
        if (end <= change) {
            TEST_ASSERT_TRUE(r.voiced);
            TEST_ASSERT_EQUAL_INT(45, r.note);  // only the old note before the change
        } else if (start >= change) {
            TEST_ASSERT_TRUE(r.voiced);
            TEST_ASSERT_EQUAL_INT(64, r.note);  // only the new note once the window is past it
            float off = fabsf(centsOff(r.hz, to));
            *worst = off > *worst ? off : *worst;
        } else {
            // a window across the change may read either note or neither, never a third one
            TEST_ASSERT_TRUE(!r.voiced || r.note == 45 || r.note == 64);
        }
        if (firstNew < 0 && r.voiced && r.note == 64) {
            firstNew = (long)end;
        }
    }
    TEST_ASSERT_TRUE(firstNew > 0);
    return firstNew - (long)change;
}

}  // namespace

void test_a_note_change_is_followed_within_one_window() {
    // a 64-sample hop is a host test setting that times the change finely: 750 windows a second at 48 kHz.
    // docs/audio-pitch.md gives the work in each window
    for (uint32_t rate : kRates) {
        PitchDetector d(rate);
        float worst = 0;
        long late = followChange(rate, rate / 4, 64, &worst);
        char line[160];
        snprintf(line, sizeof line, "A2 to E4 at %u Hz, hop 64: new note read %ld samples (%.1f ms) after the change, window %u, worst %.3f cents",
                 (unsigned)rate, late, 1000.0 * late / rate, (unsigned)d.windowSamples(), worst);
        TEST_MESSAGE(line);
        TEST_ASSERT_TRUE(late <= (long)d.windowSamples());
    }
}

void test_a_note_change_with_a_hop_of_one_window() {
    // windows end to end, each sample read once: the longest hop that skips none. The change falls at eight
    // points across a window, since where it lands decides how long the first clean window takes
    for (uint32_t rate : kRates) {
        PitchDetector d(rate);
        const size_t hop = d.windowSamples();
        long fastest = -1, slowest = -1;
        float worst = 0;
        for (size_t k = 0; k < 8; k++) {
            long late = followChange(rate, rate / 4 + k * hop / 8, hop, &worst);
            fastest = fastest < 0 || late < fastest ? late : fastest;
            slowest = late > slowest ? late : slowest;
            TEST_ASSERT_TRUE(late < (long)(2 * hop));  // the first window wholly after the change reads it
        }
        char line[160];
        snprintf(line, sizeof line, "A2 to E4 at %u Hz, hop %u: new note read %ld to %ld samples (%.1f to %.1f ms) after the change",
                 (unsigned)rate, (unsigned)hop, fastest, slowest, 1000.0 * fastest / rate, 1000.0 * slowest / rate);
        TEST_MESSAGE(line);
    }
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_pure_tones_across_the_guitar_range);
    RUN_TEST(test_a_sawtooth_with_a_weak_fundamental_keeps_its_octave);
    RUN_TEST(test_plucked_strings_at_both_pickups_keep_their_octave);
    RUN_TEST(test_the_ends_of_the_range_read);
    RUN_TEST(test_tones_outside_the_range_are_not_notes);
    RUN_TEST(test_the_nearest_note_and_cents);
    RUN_TEST(test_noise_is_not_a_note);
    RUN_TEST(test_plucked_notes_in_white_noise);
    RUN_TEST(test_silence_and_a_whisper_are_not_notes);
    RUN_TEST(test_a_dc_offset_does_not_open_the_silence_gate);
    RUN_TEST(test_short_input_and_unsupported_rates_are_refused);
    RUN_TEST(test_a_note_change_is_followed_within_one_window);
    RUN_TEST(test_a_note_change_with_a_hop_of_one_window);
    return UNITY_END();
}
