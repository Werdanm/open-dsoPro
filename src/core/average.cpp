#include "core/average.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace dso {
namespace {
constexpr uint16_t kNone = 0xFFFF;                        // столько не бывает: 255 × 256 = 65280

// Новое значение в среднее из frames кадров, с округлением.
void blendIn(uint16_t& mean, int v, int frames) {
    if (mean == kNone) { mean = uint16_t(v); return; }
    const int d = v - mean, half = d < 0 ? -frames / 2 : frames / 2;
    mean = uint16_t(mean + (d + half) / frames);
}
}

void Average::add(const Record& r, const Horizontal& h, int most) {
    frames_ = std::min(frames_ + 1, most);
    samples_ = h.sppQ16 > 2 * 65536 ? int(h.sppQ16 >> 16) : 0;
    hal::spent(kPoints * 160 + uint32_t(samples_ * 15 + 70) * kWaveW);
    const bool smooth = h.curve == Curve::Splines && h.sppQ16 < 65536;
    const int64_t last = int64_t(r.length) - 1;
    uint16_t* const p = point();
    for (int i = 0; i < kPoints; ++i) {
        const int64_t at = r.trigQ16 + int64_t(i - 2 * h.trigX) * int64_t(h.sppQ16) / 2;
        const bool inside = at >= 0 && (at + 0xFFFF) >> 16 <= last;
        if (frames_ == 1) p[i] = kNone;
        if (!inside) continue;
        const int v = (smooth ? curveAt(r, at) : lineAt(r, at)) * 16;
        blendIn(p[i], v, frames_);
    }
    uint16_t* const e = edges();
    uint32_t moved = 0, compared = 0;
    for (int x = 0; x < kWaveW; ++x) {
        if (frames_ == 1) e[2 * x] = e[2 * x + 1] = kNone;
        if (!samples_) continue;
        const int64_t a = r.trigQ16 + int64_t(x - h.trigX) * int64_t(h.sppQ16);
        const Column c = extent(r, a, a + int64_t(h.sppQ16));
        if (c.lo > c.hi) continue;
        for (const auto [i, q] : {std::pair{2 * x, c.lo * 16}, std::pair{2 * x + 1, c.hi * 16}}) {
            if (e[i] != kNone) { moved += uint32_t(std::abs(q - e[i])); ++compared; }
            blendIn(e[i], q, frames_);
        }
    }
    // Первый кадр сравнить не с чем, второй даёт первую оценку.
    if (compared) noise_ += (int(moved / compared) - noise_) / std::max(frames_ - 1, 1);
}

void Average::show(View& v) {
    const uint16_t* p = point();
    const uint16_t* const e = edges();
    int log2 = 0;
    while (samples_ >> (log2 + 1)) ++log2;
    const int sigma = noise_ * (12 + 3 * log2) / 10;      // крайняя из многих выборок прыгает слабее, чем каждая из них
    const int spread = sigma * (6 + 7 * log2) / 20;       // настолько шум в среднем уводит крайнюю из samples_ выборок
    bands_ = 0;
    v.dot = 0;                                            // средние точки не выборки, поэтому всегда линия
    for (int x = 0; x < kWaveW; ++x, p += 2) {
        auto [lo, hi] = std::minmax<int>({p[0], p[1]});
        if (const int from = e[2 * x], to = e[2 * x + 1]; hi != kNone && from != kNone) {
            if (to - from > 8 * sigma + 2 * 256) {
                // Поправка на шум невелика: ошибиться в ней и занизить сам сигнал хуже, чем оставить немного шума.
                const int trim = std::min(spread, (to - from) / 20);
                lo = std::min(lo, from + trim);
                hi = std::max(hi, to - trim);
                ++bands_;
            }
        }
        v.col[x] = hi == kNone ? Column{1, 0} : Column{uint16_t((lo + 8) >> 4), uint16_t((hi + 8) >> 4)};
    }
}

void Average::measure(Measurement& m, const View& v) const {
    uint32_t lo = kNone, hi = 0, sum = 0, n = 0;
    uint64_t sq = 0;
    for (const Column c : v.col) if (c.lo <= c.hi) {
        lo = std::min<uint32_t>(lo, c.lo);
        hi = std::max<uint32_t>(hi, c.hi);
    }
    for (int i = 0; i < kPoints; ++i) {
        const uint32_t q = point()[i];
        if (q == kNone) continue;
        sum += q;
        sq += uint64_t(q) * q;
        ++n;
    }
    if (!n || lo > hi || !m.valid) return;
    m.minQ4 = uint16_t(lo);                               // min и max в целых кодах остаются от захвата: по ним виден зашкал
    m.maxQ4 = uint16_t(hi);
    if (bands_ > kWaveW / 10) return;                     // точек на быстрый сигнал мало: среднее и Rms по всем выборкам захвата
    m.meanQ8 = sum / n;
    m.meanSqQ8 = sq / n / 256;
}

}  // namespace dso
