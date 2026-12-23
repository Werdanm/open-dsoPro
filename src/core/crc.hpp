// CRC-32 (как в zip), без таблицы: считаем редко и помалу.
#pragma once
#include <cstdint>

namespace dso {
inline uint32_t crc32(const uint8_t* d, uint32_t n, uint32_t seed = 0) {
    uint32_t c = ~seed;
    while (n--) {
        c ^= *d++;
        for (int k = 0; k < 8; ++k) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
    }
    return ~c;
}
}  // namespace dso
