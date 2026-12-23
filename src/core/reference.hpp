// Опорная кривая: копия картинки, с которой сравнивают живой сигнал. Помнит свой масштаб,
// поэтому на другой развёртке и другом пределе стоит на своих вольтах и миллисекундах.
#pragma once
#include <cstdint>

#include "core/view.hpp"

namespace dso {

struct Reference {
    Column col[kWaveW];
    bool on = false;
    int32_t uv = 1;                         // микровольт на код
    int ground = 128;                       // код нуля
    int tb = 0, trigX = 0;                  // развёртка и столбец триггера
    bool take(const View& v);               // false: на экране нет кривой
    // Столбец x экрана с развёрткой tb и триггером в столбце trigX.
    bool column(int x, int64_t stepQ16, int trigX, Column& c) const;
    int64_t step(int tbNow) const { return (kTimebaseNs[tbNow] << 16) / kTimebaseNs[tb]; }   // её столбцов на столбец экрана
};

}  // namespace dso
