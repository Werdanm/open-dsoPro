// Программный триггер с гистерезисом. Состояние сохраняется между вызовами scan(),
// поэтому поток можно подавать кусками любого размера.
#pragma once
#include <cstdint>

namespace dso {

enum class TrigType : uint8_t { Rise, Fall, Both, PulseHigh, PulseLow };
enum class WidthCond : uint8_t { Shorter, Longer };

struct TriggerConfig {
    TrigType type = TrigType::Rise;
    uint8_t level = 128;
    uint8_t hyst = 4;                       // кодов АЦП в каждую сторону от уровня
    WidthCond cond = WidthCond::Shorter;    // только для импульсов
    uint32_t width = 100;                   // в отсчётах
};

class Scanner {
public:
    void configure(const TriggerConfig& c);
    void reset();                           // после разрыва потока
    // base: абсолютный номер p[0]. События раньше minIndex учитываются, но не срабатывают.
    bool scan(const uint16_t* p, uint32_t n, uint64_t base, uint64_t minIndex, uint64_t& trigAt);
    const TriggerConfig& config() const { return cfg_; }
    // Сигнал уверенно по одну сторону от уровня: с такой выборки поиск можно начинать, не зная прошлого.
    bool clear(uint8_t code) const { return code <= lo_ || code >= hi_; }
    uint32_t edges() const { return edges_; }   // разобрано фронтов с запуска
    static constexpr uint32_t kEdgeCost = 200;   // тактов на фронт сверх просмотра выборок: посчитано по машинному коду прошивки
    // Ослабить гистерезис на ходу, не теряя уже увиденного.
    void relax(uint8_t hyst) { cfg_.hyst = hyst; thresholds(); }
    // Ширина последнего импульса нужной полярности, подошёл он или нет. 0: импульсов ещё не было.
    uint64_t lastPulse() const { return pulse_; }

private:
    enum class State : uint8_t { Between, Low, High };
    void thresholds();
    bool onEdge(bool rising, uint64_t at, uint64_t minIndex);

    TriggerConfig cfg_;
    uint8_t lo_ = 124, hi_ = 132;
    State state_ = State::Between;
    bool haveEdge_ = false, lastRising_ = false;
    uint64_t lastEdge_ = 0, pulse_ = 0;
    uint64_t seen_ = 0;                     // пока фронтов не было: с какой выборки виден нынешний уровень
    uint32_t edges_ = 0;
};

}  // namespace dso
