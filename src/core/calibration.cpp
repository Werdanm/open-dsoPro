#include "core/calibration.hpp"

#include <algorithm>
#include <cstring>

#include "core/crc.hpp"
#include "core/hal.hpp"
#include "core/scales.hpp"

namespace dso {
namespace {
constexpr uint32_t kOurs = 16, kSize = 52, kCrcAt = kSize - 4;
constexpr uint8_t kMagic[4] = {'D', 'S', 'O', 1};         // последний байт: версия формата

void putBe(uint8_t*& p, uint32_t v, int bytes) { while (bytes--) *p++ = uint8_t(v >> (8 * bytes)); }
uint32_t getBe(const uint8_t*& p, int bytes) {
    uint32_t v = 0;
    while (bytes--) v = v << 8 | *p++;
    return v;
}
uint32_t crc(const uint8_t* d) { return crc32(d + kOurs, kCrcAt - kOurs, crc32(d, 6)); }
bool ours(const uint8_t* d) {
    const uint8_t* p = d + kCrcAt;
    return std::memcmp(d + kOurs, kMagic, 4) == 0 && getBe(p, 4) == crc(d);
}
}  // namespace

// После шести байт стока и нашего блока сектор должен быть пуст.
bool calibrationForeign() {
    uint8_t d[64];
    for (uint32_t at = 0; at < hal::kCalibrationSize; at += sizeof d) {
        hal::flashRead(hal::kCalibrationAt + at, d, sizeof d);
        uint32_t from = 0;
        if (at == 0) from = std::memcmp(d + kOurs, kMagic, 3) == 0 ? kSize : 10;
        for (uint32_t i = from; i < sizeof d; ++i) if (d[i] != 0xFF) return true;
    }
    return false;
}

Calibration loadCalibration() {
    uint8_t d[kSize];
    hal::flashRead(hal::kCalibrationAt, d, kSize);
    Calibration c;
    const uint8_t* p = d;
    const uint32_t offset = getBe(p, 2), scale = getBe(p, 4);
    if (plausible(offset, scale)) { c.offset = uint16_t(offset); c.scale = scale; c.line = true; }
    if (!ours(d)) return c;
    p = d + kOurs + 4;
    for (int8_t& t : c.trim) t = int8_t(getBe(p, 1));
    const uint32_t base = getBe(p, 1);
    for (int16_t& v : c.volts) v = int16_t(std::clamp<int>(int16_t(getBe(p, 2)), -kVoltsLimit, kVoltsLimit));
    int probe = int16_t(getBe(p, 2));
    // Ноль значит «не подстраивали»: тому нужно новое деление, а не прежнее.
    if (base == 0xFF && probe) probe = ((1000 + probe) * 22 + kProbeX10 / 2) / kProbeX10 - 1000;
    c.probe = int16_t(std::clamp(probe, -kVoltsLimit, kVoltsLimit));
    c.stockOffset = uint16_t(getBe(p, 2));
    c.stockScale = getBe(p, 4);
    return c;
}

bool saveCalibration(Calibration& c, bool force) {
    uint8_t d[kSize], back[kSize];
    if (!force && calibrationForeign()) return false;
    hal::flashRead(hal::kCalibrationAt, d, kSize);
    if (!ours(d)) {                                        // первая запись: запомнить числа стока
        const uint8_t* q = d;
        const uint32_t offset = getBe(q, 2), scale = getBe(q, 4);
        // Числа негодные: возможно, прошлая попытка уже стёрла сектор. Тогда верны те, что в памяти.
        if (plausible(offset, scale)) { c.stockOffset = uint16_t(offset); c.stockScale = scale; }
    }
    std::memset(d, 0xFF, kSize);
    uint8_t* p = d;
    if (c.line) { putBe(p, c.offset, 2); putBe(p, c.scale, 4); }
    p = d + kOurs;
    std::memcpy(p, kMagic, 4);
    p += 4;
    for (const int8_t t : c.trim) putBe(p, uint8_t(t), 1);
    putBe(p, uint32_t(kProbeX10), 1);
    for (const int16_t v : c.volts) putBe(p, uint16_t(v), 2);
    putBe(p, uint16_t(c.probe), 2);
    putBe(p, c.stockOffset, 2);
    putBe(p, c.stockScale, 4);
    p = d + kCrcAt;
    putBe(p, crc(d), 4);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!hal::writeCalibration(d, kSize)) return false;
        hal::flashRead(hal::kCalibrationAt, back, kSize);
        if (std::memcmp(d, back, kSize) == 0) return true;
    }
    return false;
}

}  // namespace dso
