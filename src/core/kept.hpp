// Прошлое событие в Normal. Новое ожидание сразу пишет поверх записи, и после STOP от редкого события осталась бы одна картинка.
// Поэтому перед ожиданием окно экрана копируется в хвост общей памяти, которого не касаются ни кольцо, ни хранилище.
// После STOP оно возвращается в хранилище обычной записью: её можно листать, мерить и сохранять.
//
// Окно до 5424 точек хранится без потерь, вокруг короткого берётся запас до 3000. Длинное сжимается: по несколько точек
// в пару «минимум, максимум», как в Peak, а точки HD усредняются. С усреднением кадров места 3024 байта.
// С послесвечением хвост занят картой яркости, и хранить негде.
#pragma once
#include <cstdint>

#include "core/average.hpp"
#include "core/record.hpp"

namespace dso {

class Kept {
public:
    static constexpr uint32_t kBytes = hal::kArenaBytes - hal::kRingSize * 2;
    static constexpr uint32_t kBesideAverage = kBytes - Average::kBytes;
    static constexpr uint32_t kDeep = 3000;               // больше без нужды не копируем: всё это время прибор не ждёт событие
    void clear() { rec_.length = 0; }
    bool empty() const { return !rec_.length; }
    bool triggered() const { return !empty() && rec_.triggered; }
    // Окно: триггер в столбце trigX, sppQ16 точек на столбец. Сэмплер должен стоять.
    void keep(const Record& r, uint64_t sppQ16, int trigX, bool averaging);
    void averageStarts() { if (wide_) clear(); }          // среднее займёт конец хвоста
    Record peek() const;                                  // читать на месте, пока пишется новая запись
    Record restore();                                     // в хранилище; здесь после этого пусто

private:
    static uint8_t* tail() { return reinterpret_cast<uint8_t*>(hal::ring + hal::kRingSize); }
    Record rec_;
    bool wide_ = false;                                   // занято и место среднего
};
static_assert(hal::kSmallRing * 2 + hal::kStoreBytes <= hal::kRingSize * 2 && Kept::kBytes <= hal::kStoreBytes);

}  // namespace dso
