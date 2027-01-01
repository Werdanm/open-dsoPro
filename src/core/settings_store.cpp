#include "core/settings_store.hpp"

#include <algorithm>
#include <cstring>

#include "core/average.hpp"
#include "core/crc.hpp"

namespace dso {
namespace {
constexpr uint32_t kSlot = SettingsStore::kSlot, kSlots = SettingsStore::kSlots, kCrcAt = kSlot - 4;
constexpr uint8_t kMagic[4] = {'D', 'S', 'S', 1};         // последний байт: версия формата
constexpr uint64_t kSettle = 2ull * hal::kCpuHz, kEraseTime = hal::kCpuHz / 2;

// Раньше затуханий было три: быстрое (около 2 с), долгое (10 с) и никакого. Прежний байт пишем по-старому.
constexpr uint8_t kOldFades[] = {2, 4, kFadeCount - 1};
// И значений Holdoff было меньше. Прежняя прошивка отвергла бы незнакомый номер со всеми настройками, поэтому ей пишем ближайшее не больше.
constexpr uint8_t kOldHoldoffs[] = {0, 1, 4, 6, 8, 10, 12};
static_assert(kOldHoldoffs[sizeof kOldHoldoffs - 1] == kHoldoffCount - 1);
uint8_t oldHoldoff(uint8_t holdoff) {
    uint8_t i = sizeof kOldHoldoffs - 1;
    while (kOldHoldoffs[i] > holdoff) --i;
    return i;
}
uint8_t oldFade(uint8_t persist) { return persist == kOldFades[2] ? 2 : persist > kOldFades[0]; }

void encode(const Saved& s, uint8_t* d) {
    std::memset(d, 0, kSlot);
    std::memcpy(d, kMagic, 4);
    const Settings& t = s.set;
    const uint8_t flags = uint8_t(t.light | t.phosphor << 1 | t.fast20 << 2 | s.ac << 3 | s.x10 << 4 | int(t.curve) << 5 | t.russian << 7);
    const uint8_t body[] = {
        uint8_t(t.measures), uint8_t(t.measures >> 8), uint8_t(t.type), uint8_t(t.cond), uint8_t(widthIndex(t.widthNs)), t.noise, oldHoldoff(t.holdoff),
        oldFade(t.persist), uint8_t(t.acquire), uint8_t(t.grid), flags, uint8_t(s.tb), uint8_t(s.range), uint8_t(s.mode),
        uint8_t(s.groundPx), uint8_t(s.trigX), uint8_t(s.trigX >> 8),
        uint8_t(s.levelUv), uint8_t(s.levelUv >> 8), uint8_t(s.levelUv >> 16), uint8_t(s.levelUv >> 24),
        t.average, t.pretrigger, uint8_t(int(t.popup == PopupSize::Off) | int(!t.aliasCheck) << 1 | int(t.phosphor && !t.afterglow) << 2 | int(t.whole) << 3 | int(!t.info) << 4 | int(t.popup == PopupSize::Large) << 5),
        uint8_t(t.persist + 1),                          // в записях прежних версий здесь и дальше нули
        uint8_t(t.widthNs), uint8_t(t.widthNs >> 8), uint8_t(t.widthNs >> 16), uint8_t(t.widthNs >> 24),
        uint8_t(t.holdoff + 1)};
    static_assert(sizeof body <= kCrcAt - 4);
    std::memcpy(d + 4, body, sizeof body);
    const uint32_t c = crc32(d, kCrcAt);
    for (int i = 0; i < 4; ++i) d[kCrcAt + i] = uint8_t(c >> (8 * i));
}

bool whole(const uint8_t* d) {
    const uint32_t c = crc32(d, kCrcAt);
    for (int i = 0; i < 4; ++i) if (d[kCrcAt + i] != uint8_t(c >> (8 * i))) return false;
    return std::memcmp(d, kMagic, 4) == 0;
}

// Номера уходят в таблицы без проверок, поэтому негодную запись отвергаем целиком.
bool decode(const uint8_t* d, Saved& out) {
    if (!whole(d)) return false;
    const uint8_t* p = d + 4;
    Saved s;
    Settings& t = s.set;
    t.measures = uint16_t(p[0] | p[1] << 8);
    int shown = 0;
    for (int i = 0; i < 16; ++i) shown += t.measures >> i & 1;
    if (t.measures >> kMeasureCount || shown > kMeasureShown) return false;
    if (p[2] > 4 || p[3] > 1 || p[4] >= kWidthCount || p[5] >= sizeof kNoise || p[6] >= sizeof kOldHoldoffs || p[29] > kHoldoffCount ||
        p[7] >= sizeof kOldFades || p[24] > kFadeCount || p[8] > 3 || p[9] > 2) return false;
    t.type = TrigType(p[2]); t.cond = WidthCond(p[3]); t.widthNs = kWidths[p[4]]; t.noise = p[5]; t.holdoff = p[29] ? uint8_t(p[29] - 1) : kOldHoldoffs[p[6]];
    if (const uint32_t ns = p[25] | p[26] << 8 | p[27] << 16 | uint32_t(p[28]) << 24) {   // 0: прежняя версия, там только номер
        if (ns < kWidthMin || ns > kWidthMax) return false;
        t.widthNs = ns;
    }
    t.persist = p[24] ? uint8_t(p[24] - 1) : kOldFades[p[7]]; t.acquire = Acquire(p[8]); t.grid = Grid(p[9]);
    t.light = p[10] & 1; t.phosphor = p[10] & 2; t.fast20 = p[10] & 4; s.ac = p[10] & 8; s.x10 = p[10] & 16;
    if (p[13] > 2 || (p[10] >> 5 & 3) > 2) return false;
    if (p[21] >= sizeof kAverages || (p[21] && t.phosphor)) return false;
    t.average = p[21];
    if (p[22] > 9) return false;
    if (p[22]) t.pretrigger = p[22];                      // 0: прежняя версия, остаётся обычное значение
    if (p[23] > 63 || (p[23] & 33) == 33) return false;
    // Наоборот: в прежних записях нуль, а плашка и проверка по умолчанию есть.
    t.popup = p[23] & 1 ? PopupSize::Off : p[23] & 32 ? PopupSize::Large : PopupSize::Small;
    t.aliasCheck = !(p[23] & 2);
    t.whole = p[23] & 8;
    t.info = !(p[23] & 16);
    t.afterglow = t.phosphor && !(p[23] & 4);             // раньше люминофор на быстрых развёртках копил всегда
    t.curve = Curve(p[10] >> 5 & 3);
    t.russian = p[10] & 128;
    s.tb = int8_t(p[11]);                                 // 255: 100 нс/дел
    s.range = p[12]; s.mode = TrigMode(p[13]);
    s.groundPx = int8_t(p[14]);
    s.trigX = p[15] | p[16] << 8;
    s.levelUv = int32_t(p[17] | p[18] << 8 | p[19] << 16 | uint32_t(p[20]) << 24);
    if (s.tb < kFastest || s.tb >= kTimebases || (s.mode != TrigMode::Auto && s.tb > kSlowestTriggered) || s.range >= kRangeCount ||
        s.groundPx < -95 || s.groundPx > 95 || s.trigX >= kWaveW) return false;
    out = s;
    return true;
}
bool blank(const uint8_t* d) { return std::all_of(d, d + kSlot, [](uint8_t b) { return b == 0xFF; }); }
}  // namespace

bool SettingsStore::load(Saved& s) {
    bool found = false, foreign = false;
    uint8_t d[kSlot];
    next_ = 1;
    for (uint32_t i = 1; i < kSlots; ++i) {
        hal::flashRead(hal::kSettingsAt + i * kSlot, d, kSlot);
        if (blank(d)) continue;
        next_ = i + 1;
        foreign |= d[0] != kMagic[0];
        found |= decode(d, s);
    }
    disabled_ = foreign && !found;                        // тут не то, что мы знаем: не трогаем
    return found;
}

void SettingsStore::begin(const Saved& s) {
    encode(s, now_);
    std::memcpy(image_, now_, kSlot);
}

void SettingsStore::offer(const Saved& s) {
    uint8_t d[kSlot];
    encode(s, d);
    if (std::memcmp(d, now_, kSlot) == 0) return;
    std::memcpy(now_, d, kSlot);
    changedAt_ = hal::now();
    fails_ = 0;
    pending_ = true;
}

void SettingsStore::unlock() {
    if (!disabled_) return;
    disabled_ = false;
    wipe_ = true;
    next_ = kSlots;                                       // места нет: начнём со стирания
    std::memset(image_, 0, kSlot);                        // записать, даже если настройки не менялись
    pending_ = true;
    changedAt_ = hal::now();
}

void SettingsStore::flush() {
    if (pending_) changedAt_ = hal::now() - kSettle - 1;
}

bool SettingsStore::due() const {
    if (state_ == State::Erasing) return hal::now() - startedAt_ > kEraseTime;
    return state_ == State::Idle && pending_ && !disabled_ && hal::now() - changedAt_ > kSettle;
}

void SettingsStore::program() {
    std::memcpy(image_, now_, kSlot);
    pending_ = false;
    wrote_ = next_++;
    state_ = State::Writing;
}

void SettingsStore::step() {
    if (state_ == State::Idle && !due()) return;
    if (hal::flashBusy()) return;
    switch (state_) {
        case State::Idle:
            if (std::memcmp(now_, image_, kSlot) == 0) { pending_ = false; return; }   // вернули как было
            if (next_ < kSlots) {
                program();
                hal::programSettings(wrote_ * kSlot, image_, kSlot);
            } else {
                // Байты стока вернём на место. Чистые он сам заменит своими заводскими.
                if (wipe_) std::memset(image_, 0xFF, kSlot); else hal::flashRead(hal::kSettingsAt, image_, kSlot);
                wipe_ = false;
                hal::eraseSettings();
                startedAt_ = hal::now();
                state_ = State::Erasing;
            }
            break;
        case State::Erasing: {
            uint8_t two[2 * kSlot];
            std::memcpy(two, image_, kSlot);              // до program(): она кладёт сюда настройки
            next_ = 1;
            program();
            std::memcpy(two + kSlot, image_, kSlot);
            hal::programSettings(0, two, sizeof two);
            break;
        }
        case State::Writing: {
            uint8_t d[kSlot];
            hal::flashRead(hal::kSettingsAt + wrote_ * kSlot, d, kSlot);
            state_ = State::Idle;
            if (std::memcmp(d, image_, kSlot) == 0) break;
            std::memset(image_, 0, kSlot);                // не записалось: ещё две попытки на новом месте
            pending_ = ++fails_ < 3;
            failed_ = !pending_;
            break;
        }
    }
}

}  // namespace dso
