#include "core/phosphor.hpp"

#include <algorithm>
#include <bit>
#include <cstring>

namespace dso {
namespace {
constexpr int kWeight = 1024;               // вклад одного отрезка между точками

// Время луча по строкам в виде разностей: отрезок любой длины стоит два сложения.
struct Dwell {
    int32_t diff[kWaveH + 1] = {};
    int total = 0, top = kWaveH, bottom = -1;

    void segment(int a, int b) {
        if (a > b) std::swap(a, b);
        total += kWeight;
        if (b < 0 || a >= kWaveH) return;
        const int w = std::max(1, kWeight / (b - a + 1));
        a = std::max(a, 0);
        b = std::min(b, kWaveH - 1);
        diff[a] += w;
        diff[b + 1] -= w;
        top = std::min(top, a);
        bottom = std::max(bottom, b);
    }
};

bool collect(Dwell& d, const Record& r, const Horizontal& h, const Vertical& v, int x) {
    const int64_t a = r.trigQ16 + int64_t(x - h.trigX) * int64_t(h.sppQ16);
    const int64_t b = a + int64_t(h.sppQ16), last = int64_t(r.length) - 1;
    if (h.sppQ16 < 65536 && h.curve == Curve::Dots) {    // столбец без выборки остаётся пустым
        const int64_t i = (a + 0xFFFF) >> 16;
        if (i < 0 || i > last || i << 16 >= b) return false;
        int lo, hi;
        r.span(uint32_t(i), lo, hi);
        d.segment((v.rowQ4(hi) + 8) >> 4, (v.rowQ4(lo) + 8) >> 4);
        return true;
    }
    if (a < 0 || (b >> 16) >= last) return false;
    auto row = [&](int q4) { return (v.rowQ4(q4) + 8) >> 4; };
    if (h.sppQ16 < 65536) {
        hal::spent(150);
        if (h.curve == Curve::Lines) {
            const int64_t i = (a >> 16) + 1;             // излом внутри столбца
            const int from = row(lineAt(r, a)), to = row(lineAt(r, b));
            if (i << 16 < b) {
                const int mid = row(r.q4(uint32_t(i)));
                d.segment(from, mid);
                d.segment(mid, to);
            } else {
                d.segment(from, to);
            }
            return true;
        }
        d.segment(row(curveAt(r, a)), row(curveAt(r, b)));
        return true;
    }
    const uint32_t i0 = uint32_t(a >> 16), i1 = std::max(uint32_t(b >> 16), i0 + 1);
    hal::spent((i1 - i0) * 45);
    if (r.store == Store::Peak) {
        int lo, hi, nextLo, nextHi;
        r.span(i0, lo, hi);
        for (uint32_t i = i0; i < i1; ++i) {
            r.span(i + 1, nextLo, nextHi);
            d.segment(row(std::min(lo, nextHi)), row(std::max(hi, nextLo)));   // без щелей между парами
            lo = nextLo;
            hi = nextHi;
        }
    } else {
        int prev = row(r.q4(i0));
        for (uint32_t i = i0; i < i1; ++i) {
            const int next = row(r.q4(i + 1));
            d.segment(prev, next);
            prev = next;
        }
    }
    return true;
}

constexpr uint32_t nonzero(uint32_t w) { return (w | w >> 1 | w >> 2 | w >> 3) & 0x11111111u; }
}  // namespace

int curveAt(const Record& r, int64_t pos) {              // Катмулл-Ром по четырём точкам
    const int64_t last = int64_t(r.length) - 1;
    const int64_t i = std::clamp<int64_t>(pos >> 16, 0, last);
    const int f = int(pos & 0xFFFF) >> 4;
    const int p0 = r.q4(uint32_t(std::max<int64_t>(i - 1, 0))), p1 = r.q4(uint32_t(i));
    const int p2 = r.q4(uint32_t(std::min(i + 1, last))), p3 = r.q4(uint32_t(std::min(i + 2, last)));
    int k = 3 * (p1 - p2) + p3 - p0;                     // схема Горнера, f в долях 1/4096
    k = ((k * f) >> 12) + 2 * p0 - 5 * p1 + 4 * p2 - p3;
    k = ((k * f) >> 12) + p2 - p0;
    return std::clamp(p1 + ((k * f) >> 13), 0, 255 * 16);
}

int lineAt(const Record& r, int64_t pos) {
    const int64_t last = int64_t(r.length) - 1;
    const int64_t i = std::clamp<int64_t>(pos >> 16, 0, last);
    const int p = r.q4(uint32_t(i)), q = r.q4(uint32_t(std::min(i + 1, last)));
    return p + (((q - p) * (int(pos & 0xFFFF) >> 4)) >> 12);
}

bool dwellColumn(const Record& r, const Horizontal& h, const Vertical& v, int x, uint8_t alpha[kWaveH], Rows* rows) {
    Dwell d;
    if (!collect(d, r, h, v, x)) return false;
    if (rows) *rows = {d.top, d.bottom};
    std::memset(alpha, 0, kWaveH);
    // Яркость растёт как корень из доли времени и насыщается, когда луч провёл здесь 1/8 столбца.
    const uint32_t gain = (8u << 20) / uint32_t(d.total);
    int32_t sum = 0;
    uint32_t a = 0;
    for (int y = d.top; y <= d.bottom; ++y) {
        sum += d.diff[y];
        if (!sum) continue;
        const uint32_t sq = (uint32_t(sum) * gain) >> 10;
        while (a < 32 && (a + 1) * (a + 1) <= sq) ++a;
        while (a && a * a > sq) --a;
        alpha[y] = uint8_t(std::max<uint32_t>(a, 4));             // фронт бледный, но видимый
    }
    return true;
}

void Phosphor::clear() {
    std::memset(hal::store(), 0, kBytes);
    max_ = 0;
}

// Наверху места больше нет: опускаем всё, что выше первого прохода. Для логарифма это деление счёта пополам,
// отношения сохраняются, а виденное хоть раз остаётся видимым.
void Phosphor::lower() {
    uint32_t* w = hal::storeWords();
    hal::spent(kBytes / 4 * 16);
    constexpr uint32_t kAdd = (15 - kOnce) * 0x01010101u, kBit = 0x10101010u;   // бит 4 байта встаёт, если уровень больше kOnce
    for (uint32_t i = 0; i < kBytes / 4; ++i) {
        const uint32_t even = w[i] & 0x0F0F0F0Fu, odd = w[i] >> 4 & 0x0F0F0F0Fu;
        w[i] -= ((even + kAdd) & kBit) >> 4 | ((odd + kAdd) & kBit);
    }
    max_ = std::max(max_ - 1, int(kOnce));
}

// Самый высокий уровень карты. Просто отнять единицу после круга нельзя: добавленное посреди него потускнело не везде.
int Phosphor::brightest() const {
    const uint32_t* w = hal::storeWords();
    hal::spent(kBytes / 4 * 14);
    int m = 0;
    for (uint32_t i = 0; i < kBytes / 4; ++i) {
        const uint32_t even = w[i] & 0x0F0F0F0Fu, odd = w[i] >> 4 & 0x0F0F0F0Fu;
        // Бит 7 байта встаёт, если уровень больше m.
        while (((even + (0x7Fu - uint32_t(m)) * 0x01010101u) | (odd + (0x7Fu - uint32_t(m)) * 0x01010101u)) & 0x80808080u) ++m;
    }
    return m;
}

void Phosphor::fade(int steps) {
    // В слове 8 пикселей, а мест 16: на каждом шаге тускнеет один пиксель в половине слов, в каких, решает номер слова.
    uint32_t mask[kFadeSteps] = {};
    bool round = false;
    for (int s = 0; s < std::min(steps, kFadeSteps); ++s) {
        for (int i = 0; i < kFadeSteps; ++i)
            if (const int at = (i + phase_) % kFadeSteps; at < 8) mask[i] |= 1u << at * 4;
        if (++phase_ == kFadeSteps) { phase_ = 0; round = true; }
    }
    uint32_t* w = hal::storeWords();
    hal::spent(kBytes / 4 * 16);
    for (uint32_t i = 0, mix = 0; i < kBytes / 4; ++i, mix += 0x9E3779B1u) w[i] -= nonzero(w[i]) & mask[mix >> 28];
    if (round) max_ = brightest();
}

void Phosphor::add(const Record& r, const Horizontal& h, const Vertical& v) {
    if (max_ >= 15) lower();
    int top = max_;
    for (int x = 0; x < kWaveW; ++x) {
        Dwell d;
        if (!collect(d, r, h, v, x)) continue;
        random_ ^= random_ << 13; random_ ^= random_ >> 17; random_ ^= random_ << 5;
        uint32_t noise = random_;
        const int whole = std::countl_zero(uint32_t(d.total));
        uint8_t* col = hal::store() + x * (kWaveH / 2);
        int32_t sum = 0;
        hal::spent(uint32_t(std::max(0, d.bottom - d.top + 1)) * 14 + 60);
        for (int y = d.top; y <= d.bottom; ++y) {
            sum += d.diff[y];
            if (!sum) continue;
            noise = noise * 1664525u + 1013904223u;
            uint8_t& b = col[y / 2];
            const int shift = y & 1 ? 4 : 0, old = b >> shift & 15;
            int now = old;
            if (old < kOnce) {
                now = kOnce;                             // одного прохода достаточно, чтобы остался след
            } else if (old < 15) {
                // Доля времени входит кубическим корнем: фронт в сотню строк бледнее полки, но разные фронты ещё различимы.
                const int rare = old - kOnce + (std::countl_zero(uint32_t(sum)) - whole) / 3;
                if (rare <= 0 || !(noise >> (32 - rare))) ++now;
            }
            b = uint8_t(b + ((now - old) << shift));
            top = std::max(top, now);
        }
    }
    max_ = top;
}

// С обоих краёв по слову: в нём восемь строк.
Rows Phosphor::lit(int x) const {
    constexpr int kWords = kWaveH / 8;
    const uint32_t* const w = hal::storeWords() + x * kWords;
    int a = 0, b = kWords;
    while (a < b && !w[a]) ++a;
    while (b > a && !w[b - 1]) --b;
    return {a * 8, b * 8 - 1};
}

void Phosphor::alphas(uint8_t table[16]) const {
    // Самый верхний уровень набирают единицы пикселей, полную яркость даём на уровень раньше.
    const int top = std::max(int(kOnce), max_ - 1);
    const auto lit = [top](int level) { return std::clamp(32 - (top - level) * 21 / std::max(4, top - kOnce), 11, 32); };
    table[0] = 0;
    for (int i = 1; i < 16; ++i) table[i] = uint8_t(i >= kOnce ? lit(i) : std::max(2, lit(kOnce) * i / kOnce));
}

}  // namespace dso
