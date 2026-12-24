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

// Две выборки сразу, для поиска триггера. Собирать код АЦП не нужно: достаточно числа, которое растёт
// вместе с кодом. Перевёрнутые биты порта почти в нужном порядке, остаётся поменять местами две группы.
// Ключ занимает биты 6..14 своей половины слова, бит 15 свободен: в нём окажется итог сравнения.
constexpr uint32_t codeKey(uint8_t c) { return uint32_t(c >> 1) << 8 | uint32_t(c & 1) << 6; }
constexpr uint32_t bothHalves(uint32_t x) { return x << 16 | x; }
inline uint32_t reverseBits(uint32_t x) {
#ifdef __arm__
    asm("rbit %0, %1" : "=r"(x) : "r"(x));
#else
    x = (x >> 1 & 0x55555555) | (x & 0x55555555) << 1;
    x = (x >> 2 & 0x33333333) | (x & 0x33333333) << 2;
    x = (x >> 4 & 0x0F0F0F0F) | (x & 0x0F0F0F0F) << 4;
    x = x >> 24 | (x >> 8 & 0xFF00) | (x & 0xFF00) << 8 | x << 24;
#endif
    return x;
}
// Первая выборка попадает в старшую половину. Чужие ножки, и PC4 тоже, отбрасываются.
inline uint32_t pairKeys(uint32_t two) {
    const uint32_t r = reverseBits(two);
    return (r >> 4 & 0x0F400F40) + ((r & 0x00070007) << 12);
}

}  // namespace dso
