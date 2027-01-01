// Обмен со страницей по USB: порт ESP32-C3 виден компьютеру как COM. Только разбор байтов, проверяется на ПК.
// В порту нет границ сообщений, и в него же пишут диагностику, поэтому всё идёт кадрами:
//   A5 5A, длина(2), тело, CRC32 тела(4). Первый байт тела говорит, что это. Всё, что не кадр, это текст.
// Вторая половина в web/src/usb.ts.
#pragma once
#include <cstddef>
#include <cstdint>

#include "dap.hpp"

namespace usb {

constexpr uint8_t kMagic[2] = {0xA5, 0x5A};
constexpr size_t kAround = 8, kMost = dap::kPacket + 1;      // сколько байт вокруг тела; команда или ответ отладчика и байт вида
enum Kind : uint8_t {
    kHello = 1,                                              // страница здоровается. Ответ: 1 и 0 = прибор ваш, 1 = занят
    kCommand = 2,                                            // команда отладчика, в ответе её ответ
    kAlive = 3,                                              // страница жива, без ответа: о закрытой вкладке порт сам не сообщает
    kBye = 4,                                                // страница уходит, без ответа
    kGone = 5,                                               // от платы: сеанса нет, прибор отпущен
    // Прошивка осциллографа, которую хранит плата, кусками по kPiece. По Wi-Fi то же самое делает /firmware.bin.
    kGet = 6,                                                // откуда(4). Ответ: сжата ли gzip(1), сколько всего(4), откуда(4), байты
    kPut = 7,                                                // сколько всего(4), откуда(4), байты; с нуля это новая загрузка. Ответ: 0 или 1 и почему нет
    kNet = 8,                                                // команда о Wi-Fi текстом, net.hpp. Ответ: 0 или 1 (отказ) и текст
    kBoard = 9,                                              // прошивка самой платы, как kPut. После последнего куска плата перезапустится
};
constexpr size_t kPiece = 4096;                              // сектор flash: стирать её можно только секторами
static_assert(kPiece + 10 <= kMost);
using Crc = uint32_t (*)(const uint8_t*, size_t);

/** skip: сколько байт впереди не кадр. total = 0: целого кадра после них ещё нет. */
struct Letter { size_t skip = 0, total = 0; const uint8_t* body = nullptr; size_t size = 0; };

inline Letter letter(const uint8_t* d, size_t n, Crc crc) {
    Letter l;
    for (;; ++l.skip) {
        while (l.skip < n && !(d[l.skip] == kMagic[0] && (l.skip + 1 == n || d[l.skip + 1] == kMagic[1]))) ++l.skip;
        const uint8_t* p = d + l.skip;
        const size_t left = n - l.skip;
        if (left < 4) return l;
        const size_t size = dap::u16(p + 2);
        if (!size || size > kMost) continue;                  // похоже на начало, но не оно
        if (left < size + kAround) return l;
        if (crc(p + 4, size) != dap::u32(p + 4 + size)) continue;
        l.total = size + kAround;
        l.body = p + 4;
        l.size = size;
        return l;
    }
}

/** Обернуть тело, уже лежащее в out + 4. Возвращает длину кадра. */
inline size_t wrap(uint8_t* out, size_t size, Crc crc) {
    out[0] = kMagic[0];
    out[1] = kMagic[1];
    out[2] = uint8_t(size);
    out[3] = uint8_t(size >> 8);
    dap::put32(out + 4 + size, crc(out + 4, size));
    return size + kAround;
}

}  // namespace usb
