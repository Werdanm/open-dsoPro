// Люминофор: яркость пикселя = сколько времени луч в нём провёл.
//
// Trace: Phosphor. Яркость считается по одной записи во время рисования, отдельной памяти не нужно.
// Trace: Persistence. Яркость копится за много захватов в карте 300×200 по 4 бита. Счёт там логарифмический: на уровень выше
// пиксель поднимается с вероятностью вдвое меньшей, чем на предыдущий. Прямой счёт в 4 бита показал бы одинаково бледными
// всё, что бывает реже одного раза из 15, а любой крутой фронт, где луч в каждой строке лишь мгновение, всегда.
#pragma once
#include <algorithm>
#include <cstdint>

#include "core/record.hpp"
#include "core/scales.hpp"

namespace dso {

struct Vertical {                           // код АЦП -> строка поля
    int32_t pxPerCodeQ12 = 4096;
    int ground = 128;                       // код нуля вольт
    int groundY = kWaveH / 2;               // и его строка
    int rowQ4(int codeQ4) const {
        return groundY * 16 - int((int64_t(codeQ4 - ground * 16) * pxPerCodeQ12) >> 12);
    }
};

// Чем заполнить промежутки, когда точек записи меньше, чем пикселей. Dots: ничем, видны только сами выборки.
// На медленных развёртках точек больше, чем столбцов, и вид линии ничего не меняет.
enum class Curve : uint8_t { Splines, Lines, Dots };

struct Horizontal { uint64_t sppQ16 = 65536; int trigX = kWaveW / 2; Curve curve = Curve::Splines; };

// Плавная кривая через соседние точки, позиция Q16, результат код × 16.
int curveAt(const Record& r, int64_t posQ16);
int lineAt(const Record& r, int64_t posQ16);              // то же по прямой между соседними точками

// Прозрачность луча 0..32 для столбца x по одной записи. false: данных нет.
// rows: строки, вне которых луча точно нет.
struct Rows {
    int top = kWaveH, bottom = -1;           // обе включительно; top > bottom = пусто
    bool empty() const { return top > bottom; }
    void add(Rows r) { top = std::min(top, r.top); bottom = std::max(bottom, r.bottom); }
};
bool dwellColumn(const Record& r, const Horizontal& h, const Vertical& v, int x, uint8_t alpha[kWaveH], Rows* rows = nullptr);

class Phosphor {
public:
    static constexpr uint32_t kBytes = kWaveW * kWaveH / 2;
    static constexpr int kOnce = 4;         // уровень после первого же прохода; ниже только угасание
    void clear();
    bool empty() const { return max_ == 0; }
    void add(const Record& r, const Horizontal& h, const Vertical& v);
    // Минус один уровень, но не всем сразу: за 16 шагов каждому пикселю по разу, вразброс. Иначе бледные следы,
    // у которых уровень последний, пропадали бы с экрана разом. steps: сколько шагов сделать сейчас.
    static constexpr int kFadeSteps = 16;
    void fade(int steps);
    int level(int x, int row) const {
        const uint8_t b = hal::store()[x * (kWaveH / 2) + row / 2];
        return row & 1 ? b >> 4 : b & 15;
    }
    Rows lit(int x) const;                  // строки столбца, где карта не пуста
    void alphas(uint8_t table[16]) const;   // уровень -> прозрачность, самый яркий всегда 32

private:
    void lower();
    int brightest() const;
    int max_ = 0, phase_ = 0;
    uint32_t random_ = 1;
};
static_assert(Phosphor::kBytes <= hal::kArenaBytes - hal::kSmallRing * 2);

}  // namespace dso
