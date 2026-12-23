// Биты АЦП разбросаны по порту C: D7..D0 = PC13,14,15,0,1,2,3,5.
#pragma once
#include <array>
#include <cstdint>

namespace dso {

constexpr uint8_t decodeSlow(uint16_t x) {
    return uint8_t(((x >> 6) & 0x80) | ((x >> 8) & 0x40) | ((x >> 10) & 0x20) | ((x << 4) & 0x10) |
                   ((x << 2) & 0x08) | (x & 0x04) | ((x >> 2) & 0x02) | ((x >> 5) & 0x01));
}
constexpr uint16_t encodeRaw(uint8_t c) {
    return uint16_t(((c & 0x80) << 6) | ((c & 0x40) << 8) | ((c & 0x20) << 10) | ((c & 0x10) >> 4) |
                    ((c & 0x08) >> 2) | (c & 0x04) | ((c & 0x02) << 2) | ((c & 0x01) << 5));
}

// Если продублировать полуслово, биты 13..21 идут подряд: PC13,14,15,0,1,2,3,4,5.
// Девять бит = индекс в таблице на 512 байт. PC4 (выбор SPI-флеш) таблица игнорирует.
constexpr uint32_t rawIndex(uint16_t raw) {
    return ((raw | (uint32_t(raw) << 16)) >> 13) & 0x1FF;
}
constexpr std::array<uint8_t, 512> makeLut() {
    std::array<uint8_t, 512> t{};
    for (uint32_t i = 0; i < 512; ++i) {
        uint16_t raw = uint16_t(((i & 7) << 13) | ((i >> 3) & 0x3F));
        t[i] = decodeSlow(raw);
    }
    return t;
}
inline constexpr auto kLut = makeLut();
inline uint8_t decode(uint16_t raw) { return kLut[rawIndex(raw)]; }

}  // namespace dso
