// Захват: предзапись, поиск триггера, добор хвоста, проверка целостности.
//
// Raw     быстрые развёртки: DMA один раз заполняет кольцо, затем оно просматривается.
// Raw+live  DMA пишет в то же кольцо без остановки, процессор ищет следом. Упаковки нет:
//         запись и так лежит в кольце, после триггера его надо только вовремя остановить.
// другие  DMA без остановки пишет в маленькое кольцо, процессор идёт следом: ищет триггер
//         и складывает точки в плотное хранилище. Ни один отсчёт не пропускается.
#pragma once
#include <cstdint>

#include "core/record.hpp"
#include "core/trigger.hpp"

namespace dso {

enum class TrigMode : uint8_t { Auto, Normal, Single };

struct CaptureConfig {
    uint32_t period = 120;        // тактов CPU на выборку АЦП
    Store store = Store::Raw;
    uint32_t decim = 1;           // выборок на точку: Peak и HD сворачивают их, Packed берёт одну
    uint32_t ring = hal::kRingSize;   // размер кольца для Raw
    bool live = false;            // Raw без пауз на поиск
    uint32_t pre = 1000;          // точек до триггера
    uint32_t post = 1000;         // и после
    TrigMode mode = TrigMode::Auto;
    uint32_t holdoffCycles = 0;   // минимум от прошлого триггера до следующего
    bool roll = false;            // без триггера, бесконечная лента
    TriggerConfig trigger;        // длительность в выборках АЦП
};

class Acquisition {
public:
    enum class State : uint8_t { Idle, Search, Tail, Done, Roll };
    struct Stats {
        uint32_t records = 0;
        uint32_t scanGaps = 0;    // процессор не успел за потоком, часть выборок не просмотрена
        uint32_t lateStops = 0;   // то же после триггера: захват повторён
        uint32_t lostRecords = 0; // записи с потерями DMA
    };

    // Сколько тактов на выборку стоят поиск и упаковка. Измеряется при старте.
    void setScanCost(uint32_t cycles) { scanCost_ = cycles; }

    void start(const CaptureConfig& c);
    // Цена поиска и упаковки одной выборки, такты × 10, при работающем DMA.
    uint32_t benchmark(Store store, uint32_t period);
    uint32_t benchmarkSearch(uint32_t period);   // то же, но один поиск
    void stop();
    State poll();
    State state() const { return state_; }
    const Record& record() const { return rec_; }
    const Stats& stats() const { return stats_; }

    // Какую долю времени прибор действительно ищет событие. Остальное уходит на просмотр
    // уже снятого куска и на экран, и событие в этот момент будет пропущено.
    // -1: пока не известно. 100: поток с последнего запуска не прерывался ни разу.
    void resetWatch() { watchFresh_ = true; }
    int watchPercent() const;
    Record rollView() const { return stored(cfg_.pre + cfg_.post); }   // последние точки ленты
    Record rollStop();            // остановить ленту и отдать всё, что накоплено

    static constexpr uint32_t kWarmup = 8;      // конвейер АЦП: первые отсчёты старые

private:
    void restartHardware();
    void resync(uint64_t at);
    void pollBurst();
    void pollStream();
    bool scanRange(uint64_t from, uint64_t to);
    bool stream() const { return cfg_.store != Store::Raw || cfg_.live; }
    Record ringRecord(uint64_t written) const;
    void finishStream(bool triggered);
    void append(const uint16_t* p, uint32_t n);
    void hit();
    Record stored(uint32_t most) const;
    void finish(bool triggered, Record r, uint64_t origin);
    bool timedOut() const;

    CaptureConfig cfg_;
    Scanner scanner_;
    State state_ = State::Idle;
    uint32_t ringSize_ = hal::kRingSize;
    uint32_t scanCost_ = 18;
    uint64_t armedAt_ = 0, hwStart_ = 0, lastTrigTime_ = 0;
    bool haveLastTrig_ = false;
    uint64_t pos_ = 0;            // следующая необработанная выборка
    uint64_t base_ = 0;           // выборка, с которой начата нулевая точка хранилища
    uint64_t minTrig_ = 0, trigAt_ = 0;
    int32_t trigFracQ16_ = 0;     // поправка к trigAt_, от -1 до 0
    uint64_t points_ = 0;         // точек записано с base_
    uint32_t head_ = 0;           // место следующей точки
    uint32_t cellN_ = 0, cellSum_ = 0;
    uint8_t cellLo_ = 255, cellHi_ = 0;
    Record rec_;
    Stats stats_;
    bool watchFresh_ = true;
    uint32_t watchBreaks_ = 0;    // перерывов в потоке
    uint64_t watchFrom_ = 0, watched_ = 0;
};

}  // namespace dso
