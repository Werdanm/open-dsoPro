// Готовая запись. Прячет, в каком виде точки лежат в памяти.
#pragma once
#include <cstdint>

#include "core/adc_code.hpp"
#include "core/hal.hpp"

namespace dso {

enum class Store : uint8_t {
    Raw,        // копии порта прямо в кольце DMA, 2 байта на точку
    Packed,     // коды АЦП, 1 байт
    Peak,       // пары «минимум, максимум», 2 байта
    Hd          // среднее × 16, 2 байта
};
constexpr uint32_t storeCapacity(Store s) {
    return s == Store::Raw ? hal::kRingSize : s == Store::Packed ? hal::kStoreBytes : hal::kStoreBytes / 2;
}

struct Record {
    uint64_t first = 0;           // номер первой точки с начала захвата
    uint32_t length = 0;
    uint32_t period = 0;          // тактов CPU на точку
    uint32_t basePeriod = 0;      // и на выборку АЦП: в Peak и HD точка собрана из многих
    int64_t trigQ16 = 0;          // точка триггера относительно first, дробная, Q16
    bool triggered = false;
    uint32_t lost = 0;            // отсчётов потерял DMA; не 0 = время в записи неверно
    Store store = Store::Raw;
    uint32_t start = 0, capacity = hal::kRingSize;   // где в кольце лежит первая точка

    uint32_t decim() const { return basePeriod ? period / basePeriod : 1; }
    // Код АЦП × 16.
    int q4(uint32_t i) const {
        const uint32_t k = at(i);
        switch (store) {
            case Store::Raw: return decode(hal::ring[k]) * 16;
            case Store::Packed: return hal::store()[k] * 16;
            case Store::Peak: return (hal::store()[2 * k] + hal::store()[2 * k + 1]) * 8;
            case Store::Hd: break;
        }
        return hal::ring[hal::kSmallRing + k];
    }
    void span(uint32_t i, int& lo, int& hi) const {
        if (store != Store::Peak) { lo = hi = q4(i); return; }
        const uint8_t* p = hal::store() + 2 * at(i);
        lo = p[0] * 16;
        hi = p[1] * 16;
    }

private:
    uint32_t at(uint32_t i) const {
        const uint32_t k = start + i;
        return k >= capacity ? k - capacity : k;
    }
};

}  // namespace dso
