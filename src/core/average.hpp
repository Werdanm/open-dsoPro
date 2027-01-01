// Усреднение кадров: точки, стоящие на одном расстоянии от триггера, усредняются по многим захватам.
// Повторяющийся сигнал остаётся, а шум и всё, что с триггером не связано, слабеет в корень из числа кадров.
//
// На медленной развёртке в столбце десятки выборок, а точек две: по ним одним быстрый сигнал пропал бы или
// притворился медленным. Поэтому усредняем ещё наименьшее и наибольшее значение столбца. Насколько
// шум раздвигает их сам, видно по тому, как они прыгают от кадра к кадру: у сигнала границы стоят на месте.
// Где размах заметно больше, там внутри столбца есть сигнал, и рисуется полоса, а не линия.
#pragma once
#include <cstdint>

#include "core/view.hpp"

namespace dso {

constexpr uint8_t kAverages[] = {0, 4, 16, 64};           // кадров; 0 = выключено

class Average {
public:
    static constexpr int kPoints = 2 * kWaveW;            // по две на столбец
    static constexpr uint32_t kBytes = (kPoints + 2 * kWaveW) * 2;   // точки и границы столбцов
    void clear() { frames_ = noise_ = usual_ = judged_ = odd_ = apart_ = 0; }
    int frames() const { return frames_; }                // сколько накоплено, не больше most
    // Первые most кадров это честное среднее, дальше старые постепенно забываются.
    void add(const Record& r, const Horizontal& h, int most);
    // В Dots кривая не соединяется: в столбце стоит среднее только тех выборок, что в него попали.
    void show(View& v, Curve curve);
    // Напряжения по усреднённой кривой; v из show(). fast: волна короче двух столбцов.
    void measure(Measurement& m, const View& v, bool fast) const;

private:
    bool changed(uint32_t moved, uint32_t compared);
    bool leftBehind(uint32_t moved, uint32_t near, uint32_t compared);
    // Хвост общей памяти: его занимает только карта люминофора, а с ней усреднение не работает.
    static uint16_t* point() { return hal::ring + (hal::kArenaBytes - kBytes) / 2; }   // коды × 256
    static uint16_t* edges() { return point() + kPoints; }   // нижняя и верхняя граница столбца, тоже × 256
    int frames_ = 0;
    int noise_ = 0;                                       // среднее отклонение границы от своего среднего, код × 256
    int usual_ = 0;                                       // на сколько захват обычно расходится с накопленным, код × 256
    int judged_ = 0, odd_ = 0;                            // захватов сравнили; счёт тех, что разошлись намного сильнее
    int apart_ = 0;                                       // насколько новые выборки ближе друг к другу, чем к среднему, накоплено, код × 256
    int doubt_ = 0, calm_ = 0;                            // во сколько раз (степень двойки) порог apart_ поднят; захватов с последней смены doubt_
    int samples_ = 0;                                     // выборок в столбце; 0 = не больше двух, границы не нужны
    bool dots_ = false;                                   // копим сами выборки, а не точки кривой между ними
    bool sparse_ = false;                                 // выборок меньше, чем столбцов
    int bands_ = 0;                                       // столбцов, где нарисована полоса
};
static_assert(Average::kBytes <= hal::kArenaBytes - hal::kRingSize * 2 &&
              Average::kBytes <= hal::kArenaBytes - hal::kSmallRing * 2 - hal::kStoreBytes);

}  // namespace dso
