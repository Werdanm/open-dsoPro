#include "core/average.hpp"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace dso {
namespace {
constexpr uint16_t kNone = 0xFFFF;                        // столько не бывает: 255 × 256 = 65280
constexpr int kStale = 255;                               // захватов без единой выборки в столбце, после которых точка стирается

// Новое значение в среднее из frames кадров, с округлением.
void blendIn(uint16_t& mean, int v, int frames) {
    if (mean == kNone) { mean = uint16_t(v); return; }
    const int d = v - mean, half = d < 0 ? -frames / 2 : frames / 2;
    mean = uint16_t(mean + (d + half) / frames);
}
}

// Сигнал на входе сменился. Без этого прежний исчезал бы долго: в Dots столбец обновляется раз в 15...20 захватов, и точки
// ползли бы к новому сигналу секундами. Сравниваем с обычным расхождением, а не с порогом: на данных UART захваты не похожи
// друг на друга всегда, и начинать из-за этого заново незачем. По той же причине мало нескольких захватов: на импульсах разной ширины
// и на шумном синусе непохожих бывает и восемь подряд. Порог и число 12 подобраны по записи 280 тысяч
// захватов, ещё когда непохожие считались подряд.
// Непохожий идёт в обычное расхождение вполовину: иначе порог рос бы вслед за новым сигналом, а совсем без него ложно
// срабатывали бы импульсы, среди которых каждый третий или десятый другой ширины. А похожий снимает один балл, а не весь счёт:
// где на период две выборки, как на 7 МГц, новый сигнал местами совпадает со старым, и двенадцати подряд можно не дождаться.
bool Average::changed(uint32_t moved, uint32_t compared) {
    if (!compared) return false;
    const int off = int(moved / compared);
    if (judged_ >= 16 && off > 2 * usual_ + 2 * 256) {
        usual_ += (off - usual_) / (judged_ * 2);
        return ++odd_ >= 12;
    }
    odd_ = std::max(odd_ - 1, 0);
    judged_ = std::min(judged_ + 1, 64);
    usual_ += (off - usual_) / judged_;
    return false;
}

// Смена, которую changed() не видит: на 7 МГц захваты и так далеки от среднего, и после перехода на 5 МГц расхождение растёт меньше чем
// вдвое. Зато у прежнего сигнала, как бы он ни шумел, соседние выборки столбца не ближе друг к другу, чем к среднему, а новый сигнал
// повторяет сам себя вдали от старого среднего. Копим разность с запасом в полтора раза и 3 кода; один захват добавляет не больше 8 кодов.
// Пачки разных импульсов по очереди выглядят так же, поэтому после каждого сброса порог удваивается, а через 1000 захватов снижается.
bool Average::leftBehind(uint32_t moved, uint32_t near, uint32_t compared) {
    if (!compared) return false;
    apart_ = std::max(apart_ + std::min(int(moved / compared) - int(near / compared) * 3 / 2 - 3 * 256, 8 * 256), 0);
    calm_ = doubt_ ? calm_ + 1 : 0;
    if (calm_ >= 1000) { --doubt_; calm_ = 0; }
    if (apart_ < (128 * 256) << doubt_) return false;
    doubt_ = std::min(doubt_ + 1, 3);
    calm_ = 0;
    return true;
}

void Average::add(const Record& r, const Horizontal& h, int most) {
    sparse_ = h.sppQ16 < 65536;
    const bool dots = sparse_ && h.curve == Curve::Dots;
    if (dots != dots_) { dots_ = dots; clear(); }
    frames_ = std::min(frames_ + 1, most);
    samples_ = h.sppQ16 > 2 * 65536 ? int(h.sppQ16 >> 16) : 0;
    hal::spent(kPoints * 160 + uint32_t(samples_ * 15 + 70) * kWaveW);
    const bool smooth = h.curve == Curve::Splines && h.sppQ16 < 65536;
    const int64_t last = int64_t(r.length) - 1;
    uint16_t* const p = point();
    if (dots) {
        // Каждый захват попадает между прежними выборками, поэтому столбцы заполняются постепенно, и счёт у каждого свой.
        // Границы столбцов здесь не нужны, в их памяти он и лежит, а рядом последняя выборка столбца (старший байт)
        // и счёт захватов, которые в него не попали (младший): на 7 МГц
        // выборки ложатся не во все столбцы, и если смену сигнала не заметили, прежние точки там остались бы навсегда.
        uint16_t* const count = edges();
        // Сравниваем только с устоявшимися столбцами. На 7 МГц часть столбцов пуста, новый сигнал их заполняет, и там
        // он сравнивался бы сам с собой. Захват, который попал в основном в такие, ни о чём не говорит.
        uint32_t moved = 0, near = 0, compared = 0, hits = 0;
        int top = 0;
        for (int x = 0; x < kWaveW && frames_ > 1; ++x) if (count[2 * x] != kNone) top = std::max<int>(top, count[2 * x]);
        for (int x = 0; x < kWaveW; ++x) {
            if (frames_ == 1) { p[2 * x] = count[2 * x] = kNone; count[2 * x + 1] = 0; }
            const int64_t a = r.trigQ16 + int64_t(x - h.trigX) * int64_t(h.sppQ16), i = (a + 0xFFFF) >> 16;
            if (i >= 0 && i <= last && i << 16 < a + int64_t(h.sppQ16)) {
                const int seen = count[2 * x] == kNone ? 1 : std::min(count[2 * x] + 1, most), v = r.q4(uint32_t(i)) * 16;
                ++hits;
                if (seen > 1 && seen * 4 >= top) {
                    moved += uint32_t(std::abs(v - p[2 * x]));
                    near += uint32_t(std::abs(v - (count[2 * x + 1] & 0xFF00)));
                    ++compared;
                }
                blendIn(p[2 * x], v, seen);
                count[2 * x] = uint16_t(seen);
                count[2 * x + 1] = uint16_t(v & 0xFF00);
            } else if (p[2 * x] != kNone && (++count[2 * x + 1] & 0xFF) == kStale) {
                p[2 * x] = count[2 * x] = kNone;
                count[2 * x + 1] = 0;
            }
            p[2 * x + 1] = p[2 * x];
        }
        if (compared * 2 < hits) return;
        const bool odd = changed(moved, compared), left = leftBehind(moved, near, compared);
        if (odd || left) { clear(); add(r, h, most); }
        return;
    }
    uint32_t moved = 0, compared = 0;
    for (int i = 0; i < kPoints; ++i) {
        const int64_t at = r.trigQ16 + int64_t(i - 2 * h.trigX) * int64_t(h.sppQ16) / 2;
        const bool inside = at >= 0 && (at + 0xFFFF) >> 16 <= last;
        if (frames_ == 1) p[i] = kNone;
        if (!inside) continue;
        const int v = (smooth ? curveAt(r, at) : lineAt(r, at)) * 16;
        if (!samples_ && p[i] != kNone) { moved += uint32_t(std::abs(v - p[i])); ++compared; }
        blendIn(p[i], v, frames_);
    }
    uint16_t* const e = edges();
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
    if (samples_ && compared) noise_ += (int(moved / compared) - noise_) / std::max(frames_ - 1, 1);
    if (changed(moved, compared)) { clear(); add(r, h, most); }
}

void Average::show(View& v, Curve curve) {
    const uint16_t* p = point();
    const uint16_t* const e = edges();
    const bool dots = sparse_ && curve == Curve::Dots;
    int log2 = 0;
    while (samples_ >> (log2 + 1)) ++log2;
    const int sigma = noise_ * (12 + 3 * log2) / 10;      // крайняя из многих выборок прыгает слабее, чем каждая из них
    const int spread = sigma * (6 + 7 * log2) / 20;       // настолько шум в среднем уводит крайнюю из samples_ выборок
    bands_ = 0;
    v.dot = dots;
    for (int x = 0; x < kWaveW; ++x, p += 2) {
        auto [lo, hi] = std::minmax<int>({p[0], p[1]});
        if (const int from = e[2 * x], to = e[2 * x + 1]; !dots_ && hi != kNone && from != kNone) {
            if (to - from > 8 * sigma + 2 * 256) {
                // Поправка на шум невелика: ошибиться в ней и занизить сам сигнал хуже, чем оставить немного шума.
                const int trim = std::min(spread, (to - from) / 20);
                lo = std::min(lo, from + trim);
                hi = std::max(hi, to - trim);
                ++bands_;
            }
        }
        if (dots && !dots_ && hi != kNone) lo = hi = (lo + hi) / 2;
        v.col.set(x, hi == kNone ? Column{1, 0} : Column{uint16_t((lo + 8) >> 4), uint16_t((hi + 8) >> 4)});
    }
    if (dots) {                                           // пока столбцов с точками мало, рисуем их крупными, как без усреднения
        const auto filled = std::count_if(v.col.begin(), v.col.end(), [](Column c) { return c.lo <= c.hi; });
        v.dot = filled * 4 <= kWaveW ? 2 : 1;
        return;
    }
    if (!dots_) return;
    for (int x = 0, was = -1; x < kWaveW; ++x) {          // точки сменили на линию: пустые столбцы между ними заполняем по прямой
        if (v.col[x].lo > v.col[x].hi) continue;
        for (int i = was + 1; was >= 0 && i < x; ++i) {
            const int q = v.col[was].lo + (v.col[x].lo - v.col[was].lo) * (i - was) / (x - was);
            v.col.set(i, {uint16_t(q), uint16_t(q)});
        }
        was = x;
    }
}

void Average::measure(Measurement& m, const View& v, bool fast) const {
    // Полос быстрая волна может и не дать: при трёх выборках на период границы столбцов прыгают из-за биений, и это похоже на шум.
    // Кривая там сплющена, и верны только числа захвата.
    if (fast && bands_ <= kWaveW / 10) return;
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
    m.meanQ16 = uint32_t((uint64_t(sum) << 8) / n);
    m.meanSqQ8 = sq / n / 256;
}

}  // namespace dso
