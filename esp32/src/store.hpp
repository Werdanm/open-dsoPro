// Прошивка осциллографа внутри ESP32. Одна вшита при сборке, вторую в раздел scope кладёт страница.
// Плата в содержимое не вникает: версию и контрольную сумму проверяет страница.
// Здесь отметка в начале раздела: её пишут последней, поэтому оборванная загрузка просто не считается. Проверяется на ПК.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace store {

constexpr size_t kSector = 4096, kLeast = 2048, kMost = 256 * 1024;   // стирается секторами; больше flash осциллографа не бывает

inline uint32_t crc32(const uint8_t* d, size_t n) {
    uint32_t c = ~0u;
    while (n--) { c ^= *d++; for (int i = 0; i < 8; ++i) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0); }
    return ~c;
}

struct Mark {
    char magic[8];
    uint32_t size;
    uint32_t over;                                            // сумма вшитой прошивки, поверх которой загружали
    uint32_t check;
};
inline Mark mark(size_t size, uint32_t over) {
    Mark m{{'d', 's', 'o', 'S', 't', 'o', 'r', '1'}, uint32_t(size), over, 0};
    m.check = crc32(reinterpret_cast<const uint8_t*>(&m), offsetof(Mark, check));
    return m;
}
/** Сколько байт отдавать из раздела. 0: там ничего годного, или с тех пор перепрошили саму плату, и вшитая прошивка новее. */
inline size_t usable(const Mark& m, uint32_t builtIn) {
    if (m.size < kLeast || m.size > kMost) return 0;
    const Mark good = mark(m.size, builtIn);
    return std::memcmp(&good, &m, sizeof m) ? 0 : m.size;
}

}  // namespace store
