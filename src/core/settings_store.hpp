// Настройки во внешней SPI-флеш, в секторе настроек стока 0x136000.
//
// Сток держит в начале сектора 5 байт, мы их не меняем. Наши записи по 64 байта идут следом
// и дописываются одна за другой: действует последняя целая. Стирать сектор приходится, только
// когда 63 места кончились. Сток при изменении своих настроек стирает сектор, и наши пропадут.
//
// Запись не ждёт микросхему: команда уходит за десятки микросекунд, итог сверяем позже.
#pragma once
#include <cstdint>

#include "core/acquisition.hpp"
#include "core/menu.hpp"

namespace dso {

struct Saved {                              // всё, что переживает выключение
    Settings set;
    int tb = 11, range = 3;                 // 1 мс/дел, 1 В/дел
    TrigMode mode = TrigMode::Auto;
    bool ac = false, x10 = false;
    int groundPx = 0, trigX = kWaveW / 2;
    int32_t levelUv = 0;
};

class SettingsStore {
public:
    static constexpr uint32_t kSlot = 64, kSlots = hal::kSettingsSize / kSlot;
    bool load(Saved& s);                    // false: наших настроек нет, s не изменён
    void begin(const Saved& s);             // с чем прибор включился: это сохранять не нужно
    void offer(const Saved& s);             // показать нынешние; запись через 2 с после последней перемены
    // В секторе незнакомые данные: чужие или обрывок прерванного стирания. Сами его не трогаем.
    bool disabled() const { return disabled_; }
    void unlock();                          // пользователь разрешил стереть
    bool takeFailure() { const bool f = failed_; failed_ = false; return f; }   // не записалось, сообщить один раз
    void flush();                           // не ждать двух секунд
    bool working() const { return state_ != State::Idle || (pending_ && !disabled_); }
    bool due() const;                       // пора занять флеш
    void step();                            // один короткий шаг; звать, когда шина не нужна DMA

private:
    enum class State : uint8_t { Idle, Erasing, Writing };
    void program();

    State state_ = State::Idle;
    bool pending_ = false, disabled_ = false, failed_ = false;
    bool wipe_ = false;                     // начало сектора тоже негодное, стоку его не возвращаем
    uint8_t fails_ = 0;
    uint32_t next_ = 1, wrote_ = 0;         // свободное место и место последней записи
    uint64_t changedAt_ = 0, startedAt_ = 0;
    uint8_t now_[kSlot] = {};
    uint8_t image_[kSlot] = {};             // что записано последним; пока стирается сектор, здесь его начало с байтами стока
};

}  // namespace dso
