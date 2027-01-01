// Обновление прошивки самой ESP32 со страницы, по Wi-Fi или по USB. Новая пишется на второе место во flash, старая остаётся.
// После перезапуска новая на пробе: пока с платой никто не связался, загрузчик помнит старую и вернётся к ней после сбоя,
// а через kTrialMs её вернёт main.cpp. Здесь приём файла кусками и проверка, что он наш. Проверяется на ПК.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "dap.hpp"

namespace ota {

constexpr size_t kPiece = 4096, kLeast = 64 * 1024, kMost = 0x1C0000;   // kMost: размер места в partitions.csv
constexpr uint32_t kTrialMs = 180'000;                       // сеть находится за 10-30 с, остальное запас на открытие страницы
constexpr size_t kPassportAt = 0x120;                        // сразу за описанием ESP-IDF, место задаёт раздел .rodata_custom_desc
struct Passport { char magic[8]; char version[8]; };
constexpr char kMagic[] = "dsoEsp32";                        // ищет и страница: web/src/board.ts

/** Начало файла: образ для ESP32-C3, и собран из этого проекта. */
inline bool ours(const uint8_t* d, size_t n) {
    return n >= kPassportAt + sizeof(Passport) && d[0] == 0xE9 && dap::u16(d + 12) == 5 && !std::memcmp(d + kPassportAt, kMagic, 8);
}

/** Flash: open() начать заново, write(), close() проверить всё записанное и запускать его. Отказ любого шага: работает прежняя прошивка. */
template <class Flash> class Receiver {
public:
    explicit Receiver(Flash& f) : flash(f) {}
    enum Result { Taken, Foreign, Failed, Ready };            // Ready: пришло целиком, пора перезапускаться
    Result put(uint32_t& ticket, size_t total, size_t at, const uint8_t* d, size_t n) {
        if (!at) {                                            // новая загрузка, прежней дальше отказ
            if (total < kLeast || total > kMost || !ours(d, n)) return Foreign;
            if (!++turn) ++turn;
            ticket = turn;
            size = total;
            done = 0;
            good = flash.open();
        }
        if (!ticket || ticket != turn || !good || total != size || at != done || n != (size - done < kPiece ? size - done : kPiece) || !n) return Failed;
        good = flash.write(d, n);
        done += n;
        if (!good) return Failed;
        if (done < size) return Taken;
        good = false;                                         // второй раз не завершать
        return flash.close() ? Ready : Failed;
    }

private:
    Flash& flash;
    size_t size = 0, done = 0;
    uint32_t turn = 0;
    bool good = false;
};

}  // namespace ota
