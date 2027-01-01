// Запись -> 300 столбцов (минимум и максимум) -> поле графика.
// Копия столбцов отвязывает экран от записи: рисовать можно, пока идёт следующий захват.
#pragma once
#include <cstdint>

#include "core/acquisition.hpp"
#include "core/paint.hpp"
#include "core/phosphor.hpp"
#include "core/scales.hpp"

namespace dso {

struct Column { uint16_t lo, hi; };         // коды АЦП × 16; lo > hi = данных нет

// Столбцы всего поля, по 3 байта вместо 4: код × 16 не больше 255 × 16 = 4080 и входит в 12 бит.
// Таких наборов в памяти всегда два, экранный и опорный. Читается как обычный Column, записывать через set().
struct Columns {
    struct Packed {
        uint8_t b[3];
        operator Column() const { return {uint16_t(b[0] | (b[1] & 15) << 8), uint16_t(b[1] >> 4 | b[2] << 4)}; }
    };
    Packed at[kWaveW];
    Column operator[](int64_t x) const { return at[x]; }
    void set(int x, Column c) { at[x] = {{uint8_t(c.lo), uint8_t(c.lo >> 8 | c.hi << 4), uint8_t(c.hi >> 4)}}; }
    const Packed* begin() const { return at; }
    const Packed* end() const { return at + kWaveW; }
};
static_assert(sizeof(Columns) == 3 * kWaveW);

// Наименьшая и наибольшая выборка на участке from...to (позиции в записи, Q16). lo > hi = участок вне записи.
Column extent(const Record& r, int64_t from, int64_t to);

struct View {
    Columns col;
    int dot = 0;                            // 0: столбцы соединены; иначе отдельные точки, 2 = крупные
    void clear() { for (int x = 0; x < kWaveW; ++x) col.set(x, {1, 0}); }
    // feed: лента продолжает писаться во время расчёта, её надо успевать разбирать.
    void build(const Record& r, const Horizontal& h, Acquisition* feed = nullptr);
};

struct Measurement {
    bool valid = false;
    uint8_t min = 0, max = 0;               // коды АЦП
    uint16_t minQ4 = 0, maxQ4 = 0;          // они же × 16: в HD точнее
    uint32_t meanQ8 = 0;
    uint32_t meanQ16 = 0;                   // оно же точнее, для Rms: там ошибка среднего умножается на два кода нуля, около 256
    uint64_t meanSqQ8 = 0;                  // среднее квадратов кодов
    bool periodic = false;
    bool noDuty = false;                    // выборок на период хватает на частоту, но не на заполнение
    bool doubtful = false;                  // не хватает и на частоту: показываем её со знаком вопроса
    uint64_t freqMilliHz = 0;
    uint64_t periodPs = 0;                  // для показа: на медленной ленте целых миллигерц мало
    uint16_t dutyPermille = 0;
};
Measurement measure(const Record& r, int64_t from, int64_t to, Acquisition* feed = nullptr,
                    bool frequency = true);               // точки [from, to)
uint32_t isqrt(uint64_t v);

// Геометрия: поле 300×200 внутри рамки, по бокам дорожки для меток нуля и уровня.
constexpr int kFieldX = 10, kFieldY = 20;
constexpr int kPlotY = kFieldY - 1, kPlotH = kWaveH + 2;     // вместе с рамкой

enum class Grid : uint8_t { Full, Axes, Off };

struct Reference;
struct Box {                                // столбцы экрана [x0, x1) и строки поля [y0, y1); x0 == x1 = пусто
    int16_t x0 = 0, x1 = 0;
    uint8_t y0 = 0, y1 = 0;
    void add(const Box& b);
};
struct Scene : Vertical {
    const Theme* theme = &kDark;
    const View* view = nullptr;
    const Phosphor* map = nullptr;          // люминофор, накопленный за много захватов
    const Record* dwell = nullptr;          // или посчитанный по одной записи
    Horizontal time;                        // её масштаб
    const Reference* ref = nullptr;         // опорная кривая под лучом
    Vertical refScale;
    int64_t refStep = 65536;
    Grid grid = Grid::Full;
    int seenTop = 0, seenBottom = kWaveH;   // строки, до которых достаёт АЦП; остальные затемнены
    int levelY = kWaveH / 2;
    int trigX = kWaveW / 2;
    static constexpr int kNoWidth = -32768;
    int widthX = kNoWidth;                  // граница ширины импульса: столбец левее trigX, может быть и за полем
    bool widthActive = false;               // её двигают
    bool dimmed = false;                    // в записи потеряны отсчёты
    bool levelActive = false, positionActive = false;
    bool cursors = false;
    int cursorX[2]{}, cursorY[2]{}, cursorActive = 0;
    const TextItem* text = nullptr;
    int texts = 0;
    int corners = 0;                        // столько последних из них меняются отдельно от остального: им полный кадр не нужен
    Box patch;                              // при only вывести ещё и эти строки
    const Popup* popup = nullptr;
};
// Где на экране сейчас луч. От кадра к кадру меняется только он, поэтому обычно хватает вывести строки, где он был и где стал:
// это в несколько раз быстрее целого столбца, а пока рисуется быстрая развёртка, захват стоит.
struct Painted {
    uint8_t top[kWaveW], bottom[kWaveW];    // строки поля включительно; top > bottom = луча нет
};
// Отпечаток всего, кроме луча: сетка, метки, надписи, курсоры, опорная кривая. Другой отпечаток = нужен полный кадр.
// Новое поле в Scene, которое меняет картинку вне луча, надо добавить и сюда. Проверяет тест partialFrameIsWhole. Нулём не бывает.
uint32_t stillPart(const Scene& s, int end);
// То же о последних надписях, corners, и о плашке small, и место, которое они занимают.
uint32_t cornerPart(const Scene& s, Box& place);
// Столбцы экрана [from, to), 0..319. only: вывести лишь patch и строки луча, прежние (из was) и новые; остальное на экране уже верно.
// was = nullptr: рисуем не на экран, запоминать нечего.
void drawField(const Scene& s, int from, int to, Painted* was = nullptr, bool only = false);

}  // namespace dso
