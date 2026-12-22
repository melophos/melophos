#include "pitch.h"

#include <math.h>

namespace melophos {

namespace {

// step 2 of the paper, the difference function: d(tau) = sum over the window of (x[j] - x[j + tau])^2
float difference(const float *samples, size_t window, size_t tau) {
    float sum = 0.0f;
    for (size_t j = 0; j < window; j++) {
        float delta = samples[j] - samples[j + tau];
        sum += delta * delta;
    }
    return sum;
}

// the bottom of the parabola through a local minimum of d' and its two neighbours. Its denominator is over
// zero at a local minimum
float dipDepth(const float *normalised, size_t tau) {
    float a = normalised[tau - 1], b = normalised[tau], c = normalised[tau + 1];
    float shift = 0.5f * (a - c) / (a - 2.0f * b + c);
    return b - 0.25f * (a - c) * shift;
}

}  // namespace

PitchDetector::PitchDetector(uint32_t sampleRate) : rate_(sampleRate) {
    if (sampleRate < kMinRate || sampleRate > kMaxRate) {
        rate_ = 0;  // detect() refuses every window
        return;
    }
    minLag_ = (size_t)floorf((float)sampleRate / kMaxHz);
    // one lag past the longest period, so a dip there can be seen to bottom out rather than still be falling
    maxLag_ = (size_t)ceilf((float)sampleRate / kMinHz) + 1;
}

PitchDetector::Result PitchDetector::detect(const float *samples, size_t count) {
    Result none{false, 0.0f, -1, 0.0f, 1.0f};
    if (rate_ == 0 || samples == nullptr || count < windowSamples()) {
        return none;
    }
    const size_t window = maxLag_;  // the integration window: the longest lag
    const size_t n = windowSamples();

    // the gate measures the level about the window's mean, since YIN ignores a DC offset: with the offset
    // counted, a hum far under the gate read as a note once the input sat a little off zero
    float mean = 0.0f;
    for (size_t i = 0; i < n; i++) {
        mean += samples[i];
    }
    mean /= (float)n;
    float energy = 0.0f;
    for (size_t i = 0; i < n; i++) {
        float centred = samples[i] - mean;
        energy += centred * centred;
    }
    if (sqrtf(energy / (float)n) < kSilenceRms) {
        return none;
    }

    // step 2 at every lag. The last index read is 2 * maxLag_ - 1
    diff_[0] = 0.0f;
    for (size_t tau = 1; tau <= maxLag_; tau++) {
        diff_[tau] = difference(samples, window, tau);
    }
    // step 3: the cumulative mean normalised difference d'(tau) = d(tau) * tau / sum of d(1..tau), 1 at tau 0.
    // It removes the dip at lag zero and the slow fall of d with growing lag, so the threshold means the same
    // at every lag
    float running = 0.0f;
    diff_[0] = 1.0f;
    for (size_t tau = 1; tau <= maxLag_; tau++) {
        running += diff_[tau];
        diff_[tau] = running > 0.0f ? diff_[tau] * (float)tau / running : 1.0f;
    }

    // steps 4 and 5: the first dip under the threshold. Taking the first, not the deepest, is what keeps a lag
    // of two periods from winning. As in the paper, each local minimum is judged by the bottom of the parabola
    // through it: judged on whole lags, a high note's narrow dip looks shallower than the wide dips at multiples
    // of its period. In noise those won. The search starts at lag 2, under the range, so a tone over kMaxHz
    // finds its own dip rather than one at a multiple of its period
    size_t best = 0;
    float depth = 1.0f;
    for (size_t tau = 2; tau < maxLag_; tau++) {
        if (diff_[tau] <= diff_[tau - 1] && diff_[tau] < diff_[tau + 1]) {
            depth = dipDepth(diff_, tau);
            if (depth < kThreshold) {
                best = tau;
                break;
            }
        }
    }
    if (best == 0) {
        // no clear period: noise, the attack of a note or a chord such as a major third. A fourth or a fifth
        // whose notes share a period in range finds a dip there, so it reads as its root one or two octaves down
        return none;
    }
    // a dip under the shortest lag is a tone over kMaxHz. A tone under kMinHz has no dip in the search at all,
    // since its difference is still falling at the last lag
    if (best < minLag_) {
        return none;
    }

    // step 5 goes on to take the period from a parabola through the raw difference function at that dip, since
    // one through d' is slightly biased. d is worked out again at the three lags because d' has replaced it
    float a = difference(samples, window, best - 1);
    float b = difference(samples, window, best);
    float c = difference(samples, window, best + 1);
    float period = (float)best;
    float denom = a - 2.0f * b + c;
    if (denom > 0.0f) {
        float shift = 0.5f * (a - c) / denom;
        if (shift > -1.0f && shift < 1.0f) {
            period += shift;
        }
    }
    Result r;
    r.voiced = true;
    r.hz = (float)rate_ / period;
    r.note = midiNoteOf(r.hz, &r.cents);
    r.aperiodicity = depth > 0.0f ? depth : 0.0f;
    return r;
}

float hzOfMidiNote(int note) { return 440.0f * powf(2.0f, (float)(note - 69) / 12.0f); }

int midiNoteOf(float hz, float *cents) {
    if (!(hz > 0.0f)) {
        if (cents != nullptr) {
            *cents = 0.0f;
        }
        return -1;
    }
    float exact = 69.0f + 12.0f * log2f(hz / 440.0f);
    int note = (int)lroundf(exact);
    if (cents != nullptr) {
        *cents = (exact - (float)note) * 100.0f;
    }
    return note;
}

}  // namespace melophos
