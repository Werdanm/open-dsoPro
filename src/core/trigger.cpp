#include "core/trigger.hpp"

#include <algorithm>

#include "core/adc_code.hpp"
#include "core/hal.hpp"

namespace dso {
namespace {

constexpr uint32_t kHit = 0x80008000;      // бит итога в обеих половинах

// Условия поиска. Для каждой из двух выборок ставят бит 15 её половины, если она подходит.
// Переноса между половинами не бывает: ключ меньше 0x8000.
struct AtLeast {
    uint32_t k;
    explicit AtLeast(uint8_t c) : k(bothHalves(0x8000 - codeKey(c))) {}
    uint32_t operator()(uint32_t v) const { return v + k; }
};
struct AtMost {
    uint32_t k;
    explicit AtMost(uint8_t c) : k(bothHalves(0x8000 + codeKey(c))) {}
    uint32_t operator()(uint32_t v) const { return k - v; }
};
struct Outside {
    AtMost lo;
    AtLeast hi;
    uint32_t operator()(uint32_t v) const { return lo(v) | hi(v); }
};

// Горячий цикл: по две выборки за раз. Когда сигнал часто пересекает уровень, нужное место рядом,
// поэтому первые выборки проверяются по одной паре, и только потом одна проверка идёт на восемь.
template <class Test>
inline uint32_t findFirst(const uint16_t* p, uint32_t i, uint32_t n, Test test) {
    const auto one = [&](uint32_t k) { return (test(pairKeys(p[k])) & 0x8000'0000) != 0; };
    if (i < n && (reinterpret_cast<uintptr_t>(p + i) & 2)) {            // слово читаем только с чётного места
        if (one(i)) return i;
        ++i;
    }
    const uint32_t* w = reinterpret_cast<const uint32_t*>(p + i);
    const uint32_t* const end = w + (n - i) / 2;
    const uint32_t* stop = end - w > 4 ? w + 4 : end;
    uint32_t h;
    for (;;) {
        for (; w != stop; ++w) {
            h = test(pairKeys(*w)) & kHit;
            if (h) return uint32_t(reinterpret_cast<const uint16_t*>(w) - p) + (h >> 31 ? 0 : 1);
        }
        if (w == end) break;
        while (end - w >= 4) {
            const uint32_t a = w[0], b = w[1], c = w[2], d = w[3];
            if ((test(pairKeys(a)) | test(pairKeys(b)) | test(pairKeys(c)) | test(pairKeys(d))) & kHit) break;
            w += 4;
        }
        stop = end;                                               // хвост или восьмёрка, где нашлось
    }
    i = uint32_t(reinterpret_cast<const uint16_t*>(w) - p);
    return i < n && !one(i) ? n : i;
}

}  // namespace

void Scanner::configure(const TriggerConfig& c) {
    cfg_ = c;
    cfg_.level = std::clamp<uint8_t>(c.level, 2, 253);
    thresholds();
    pulse_ = 0;
    edges_ = 0;
    reset();
}

// У края шкалы урезаем порог, а не двигаем уровень: он должен остаться там, где его поставили.
void Scanner::thresholds() {
    // Гистерезис не меньше 1, иначе один отсчёт на уровне дал бы два фронта сразу.
    cfg_.hyst = std::clamp<uint8_t>(cfg_.hyst, 1, 60);
    lo_ = uint8_t(std::max(1, cfg_.level - cfg_.hyst));
    hi_ = uint8_t(std::min(254, cfg_.level + cfg_.hyst));
}

void Scanner::reset() {
    state_ = State::Between;
    haveEdge_ = false;
}

bool Scanner::onEdge(bool rising, uint64_t at, uint64_t minIndex) {
    hal::searched(kEdgeCost);
    ++edges_;
    const bool pair = haveEdge_ && lastRising_ != rising;
    // Начала импульса не видели, но он и без него длиннее: для «длиннее» этого достаточно.
    const bool open = !haveEdge_ && cfg_.cond == WidthCond::Longer;
    const uint64_t width = at - (open ? seen_ : lastEdge_);
    haveEdge_ = true;
    lastRising_ = rising;
    lastEdge_ = at;
    if (pair && rising == (cfg_.type == TrigType::PulseLow)) pulse_ = width;
    if (at < minIndex) return false;
    switch (cfg_.type) {
        case TrigType::Rise: return rising;
        case TrigType::Fall: return !rising;
        case TrigType::Both: return true;
        case TrigType::PulseHigh:
        case TrigType::PulseLow:
            // Импульс заканчивается фронтом, обратным его началу.
            if ((!pair && !open) || rising != (cfg_.type == TrigType::PulseLow)) return false;
            return cfg_.cond == WidthCond::Shorter ? width < cfg_.width : width > cfg_.width;
    }
    return false;
}

bool Scanner::scan(const uint16_t* p, uint32_t n, uint64_t base, uint64_t minIndex,
                   uint64_t& trigAt) {
    const uint8_t lo = lo_, hi = hi_, level = cfg_.level;
    uint32_t i = 0;
    while (i < n) {
        switch (state_) {
            case State::Between: {  // ждём, пока сигнал уверенно уйдёт от уровня
                uint8_t c = decode(p[i]);
                if (c > lo && c < hi) {           // на крутом фронте хватает одной выборки
                    i = findFirst(p, i + 1, n, Outside{AtMost(lo), AtLeast(hi)});
                    if (i == n) break;
                    c = decode(p[i]);
                }
                state_ = c <= lo ? State::Low : State::High;
                if (!haveEdge_) seen_ = base + i;
                // Сигнал пересёк уровень и вернулся, не дойдя до дальнего порога. Для ширины это законченный импульс:
                // иначе следующий фронт остался бы без пары, и длинная пауза после низкой вершины пропала бы.
                // Только для «длиннее»: для «короче» такими вершинами был бы и шум на пологом фронте.
                if (cfg_.type >= TrigType::PulseHigh && cfg_.cond == WidthCond::Longer && haveEdge_ && lastRising_ == (c <= lo) &&
                    onEdge(c > lo, base + i, minIndex)) { trigAt = base + i; return true; }
                break;
            }
            case State::Low:
                i = findFirst(p, i, n, AtLeast(level));
                if (i < n) {
                    state_ = State::Between;
                    if (onEdge(true, base + i, minIndex)) { trigAt = base + i; return true; }
                }
                break;
            case State::High:
                i = findFirst(p, i, n, AtMost(level));
                if (i < n) {
                    state_ = State::Between;
                    if (onEdge(false, base + i, minIndex)) { trigAt = base + i; return true; }
                }
                break;
        }
    }
    return false;
}

}  // namespace dso
