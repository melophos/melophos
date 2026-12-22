#pragma once

#include <stddef.h>
#include <stdint.h>

namespace melophos {

// one note at a time from the instrument jack, for a guitar: E2 (82.4 Hz) to E6 (1 319 Hz) with margin.
//
// The method is YIN (de Cheveigne and Kawahara, "YIN, a fundamental frequency estimator for speech and
// music", JASA 111(4), 2002): the difference function, its cumulative mean normalisation, an absolute
// threshold and the paper's parabolic interpolation, which judges each dip by the bottom of a parabola and
// takes the period from the raw difference function. It was chosen because it finds the period, not the
// strongest partial, so a tone whose fundamental is weaker than its harmonics still reads at the right octave
// while it has odd partials, as a plucked string does. A tone of only a weak fundamental and a strong second
// harmonic reads an octave up. It needs only one period of the lowest note plus one more, a 25 ms window,
// where a spectrum would need several periods for the same resolution. Single precision float throughout:
// the ESP32-S3 has a single precision FPU and no double precision one. docs/audio-pitch.md lists where it
// differs from the paper.
//
// Awaits a board: tested only on synthetic samples. Real guitar input, the jack's analogue front end and a
// hexaphonic pickup have not been tried.
class PitchDetector {
   public:
    static constexpr float kMinHz = 80.0f;    // under E2, so a flat low E still lands
    static constexpr float kMaxHz = 1500.0f;  // over E6
    // the rates the tests cover, both ends accepted. A codec on the board runs one of the two
    static constexpr uint32_t kMinRate = 44100;
    static constexpr uint32_t kMaxRate = 48000;
    // diff_ holds lags 0 to kMaxLag. The longest lag searched is a period of kMinHz at the rate, rounded up,
    // plus one past it. Truncating then adding two always covers that
    static constexpr size_t kMaxLag = (size_t)(kMaxRate / kMinHz) + 2;
    static_assert((float)(kMaxLag - 1) >= (float)kMaxRate / kMinHz, "diff_ must reach one lag past a period of kMinHz");

    // the YIN threshold: a dip of the normalised difference whose bottom is under this is a period. Over the
    // paper's 0.1 because a plucked string read fewer wrong notes in noise and over mains buzz. Its cost is a lone
    // second harmonic: a fundamental weaker than about a third of it reads an octave up. A string seen by a
    // pickup has a second harmonic at most twice its fundamental, so it stays clear of that
    static constexpr float kThreshold = 0.15f;
    // RMS about the window's mean under this (full scale 1.0) is silence: about -50 dBFS
    static constexpr float kSilenceRms = 0.003f;

    struct Result {
        bool voiced;       // false for silence, noise, a tone outside the range or a rate that is not supported
        float hz;          // the fundamental, 0 when not voiced
        int note;          // the nearest MIDI note, -1 when not voiced
        float cents;       // hz against that note's equal-tempered pitch, -50 to +50
        float aperiodicity;  // the depth of the chosen dip: 0 is a pure tone, the threshold is the most
    };

    // 44 100 to 48 000 Hz. Any other rate is refused by detect()
    explicit PitchDetector(uint32_t sampleRate);
    // how many samples detect() reads: two of the longest lag (lag plus integration window)
    size_t windowSamples() const { return 2 * maxLag_; }
    uint32_t sampleRate() const { return rate_; }
    // samples in -1.0 to 1.0. Reads exactly windowSamples(); fewer is refused as not voiced
    Result detect(const float *samples, size_t count);

   private:
    uint32_t rate_;
    size_t minLag_ = 0;
    size_t maxLag_ = 0;
    float diff_[kMaxLag + 1];
};

// the nearest MIDI note of a frequency and the error in cents against it
int midiNoteOf(float hz, float *cents);
float hzOfMidiNote(int note);

}  // namespace melophos
