#include "core/trigger.hpp"

#include <algorithm>

#include "core/adc_code.hpp"

namespace dso {
namespace {

// Горячий цикл: одно сравнение на отсчёт, развёрнут по 8.
template <class Pred>
inline uint32_t findFirst(const uint16_t* p, uint32_t i, uint32_t n, Pred hit) {
    while (i + 8 <= n) {
        if (hit(decode(p[i]))) return i;
        if (hit(decode(p[i + 1]))) return i + 1;
        if (hit(decode(p[i + 2]))) return i + 2;
        if (hit(decode(p[i + 3]))) return i + 3;
        if (hit(decode(p[i + 4]))) return i + 4;
        if (hit(decode(p[i + 5]))) return i + 5;
        if (hit(decode(p[i + 6]))) return i + 6;
        if (hit(decode(p[i + 7]))) return i + 7;
        i += 8;
    }
    while (i < n && !hit(decode(p[i]))) ++i;
    return i;
}

}  // namespace

void Scanner::configure(const TriggerConfig& c) {
    cfg_ = c;
    // Гистерезис не меньше 1, иначе один отсчёт на уровне дал бы два фронта сразу.
    cfg_.hyst = std::clamp<uint8_t>(c.hyst, 1, 60);
    cfg_.level = uint8_t(std::clamp<int>(c.level, cfg_.hyst + 1, 254 - cfg_.hyst));
    lo_ = uint8_t(cfg_.level - cfg_.hyst);
    hi_ = uint8_t(cfg_.level + cfg_.hyst);
    reset();
}

void Scanner::reset() {
    state_ = State::Between;
    haveEdge_ = false;
}

bool Scanner::onEdge(bool rising, uint64_t at, uint64_t minIndex) {
    const bool pair = haveEdge_ && lastRising_ != rising;
    const uint64_t width = at - lastEdge_;
    haveEdge_ = true;
    lastRising_ = rising;
    lastEdge_ = at;
    if (at < minIndex) return false;
    switch (cfg_.type) {
        case TrigType::Rise: return rising;
        case TrigType::Fall: return !rising;
        case TrigType::Both: return true;
        case TrigType::PulseHigh:
        case TrigType::PulseLow:
            // Импульс заканчивается фронтом, обратным его началу.
            if (!pair || rising != (cfg_.type == TrigType::PulseLow)) return false;
            return cfg_.cond == WidthCond::Shorter ? width < cfg_.width : width > cfg_.width;
    }
    return false;
}

bool Scanner::scan(const uint16_t* p, uint32_t n, uint64_t base, uint64_t minIndex,
                   uint64_t& trigAt) {
    const uint8_t lo = lo_, hi = hi_, level = cfg_.level;
    const uint32_t below = lo + 1u, span = hi - below;
    uint32_t i = 0;
    while (i < n) {
        switch (state_) {
            case State::Between:  // ждём, пока сигнал уверенно уйдёт от уровня
                i = findFirst(p, i, n, [=](uint8_t c) { return c - below >= span; });   // <= lo или >= hi
                if (i < n) state_ = decode(p[i]) <= lo ? State::Low : State::High;
                break;
            case State::Low:
                i = findFirst(p, i, n, [=](uint8_t c) { return c >= level; });
                if (i < n) {
                    state_ = State::Between;
                    if (onEdge(true, base + i, minIndex)) { trigAt = base + i; return true; }
                }
                break;
            case State::High:
                i = findFirst(p, i, n, [=](uint8_t c) { return c <= level; });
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
