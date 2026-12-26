// Шкалы времени и напряжения.
#pragma once
#include <cstdint>

#include "core/record.hpp"

namespace dso {

// Поле графика 300×200: 10×8 клеток по 30×25 пикселей.
constexpr int kWaveW = 300, kWaveH = 200;
constexpr int kDivX = 30, kDivY = 25, kDivsX = 10;

constexpr int64_t kTimebaseNs[] = {
    250,        500,        1'000,       2'000,       5'000,       10'000,     20'000,
    50'000,     100'000,    200'000,     500'000,     1'000'000,   2'000'000,  5'000'000,
    10'000'000, 20'000'000, 50'000'000,  100'000'000, 200'000'000, 500'000'000,
    1'000'000'000, 2'000'000'000, 5'000'000'000, 10'000'000'000, 20'000'000'000, 50'000'000'000};
constexpr int kTimebases = int(sizeof kTimebaseNs / sizeof kTimebaseNs[0]);
// 100 нс/дел появилась позже остальных. Номера развёрток записаны в настройках и в файлах, поэтому сдвигать их нельзя.
constexpr int kFastest = -1;
constexpr int64_t timebaseNs(int tb) { return tb < 0 ? 100 : kTimebaseNs[tb]; }
// Медленнее только лента: в Normal и Single экран оставался бы пустым минутами.
constexpr int kSlowestTriggered = 19;          // 500 мс/дел

struct RangeInfo {
    int32_t uvPerDiv;
    int32_t uvPerDivX10;   // та же ступень со щупом X10, напряжение на его кончике
    int8_t gain;           // одна из пяти аппаратных ступеней
};
// Ступень выбрана так, чтобы весь экран (8 клеток) помещался в диапазон АЦП, а на код
// приходилось около пикселя. Только на 10 В/дел АЦП видит меньше экрана: ±23 В.
constexpr RangeInfo kRanges[] = {
    {10'000'000, 200'000'000, 0}, {5'000'000, 100'000'000, 0}, {2'000'000, 50'000'000, 1},
    {1'000'000, 20'000'000, 2},   {500'000, 10'000'000, 3},    {200'000, 5'000'000, 3},
    {100'000, 2'000'000, 4},      {50'000, 1'000'000, 4}};
constexpr int kRangeCount = int(sizeof kRanges / sizeof kRanges[0]);

// ПРОВЕРИТЬ НА ПЛАТЕ известным напряжением. Микровольт на код = делитель × gain_const / 1000 / px.
// gain_const взят из стока. 40 пикселей на клетку оттуда же: Vpp там равен px × (В/дел) / 40.
constexpr int kStockPxPerDiv = 40;
constexpr int32_t kUvPerCode[5] = {
    int32_t(10'000'000LL * 0x2DB / 1000 / kStockPxPerDiv),
    int32_t(5'000'000LL * 0x2E0 / 1000 / kStockPxPerDiv),
    int32_t(2'000'000LL * 0x2F8 / 1000 / kStockPxPerDiv),
    int32_t(1'000'000LL * 0x2E4 / 1000 / kStockPxPerDiv),
    int32_t(200'000LL * 0x353 / 1000 / kStockPxPerDiv)};

// Щуп X10 делит здесь не на 10, а примерно на 23,5. Его 9 МОм рассчитаны на вход 1 МОм,
// а у этого прибора, судя по коэффициентам стока, около 400 кОм: (9000 + 400) / 400 = 23,5.
// Сток включает для 200, 100, 50 и 20 В/дел те же ступени, что для 10, 5, 2 и 1 В/дел,
// но со своими gain_const. Их и берём, отношение по ступеням 23,0...24,0.
// Пятую ступень сток в X10 не использует, её коэффициент получен из среднего отношения.
constexpr int32_t kUvPerCodeX10[5] = {
    int32_t(200'000'000LL * 0x34A / 1000 / kStockPxPerDiv),
    int32_t(100'000'000LL * 0x35D / 1000 / kStockPxPerDiv),
    int32_t(50'000'000LL * 0x2D0 / 1000 / kStockPxPerDiv),
    int32_t(20'000'000LL * 0x377 / 1000 / kStockPxPerDiv),
    int32_t(kUvPerCode[4] * 23'523LL / 1000)};

// Auto: обычные выборки, а где они обманули бы, прибор сам берёт Peak. Normal: выборки всегда.
// Номера записаны в настройках: ноль раньше был единственным обычным режимом, он и стал Auto.
enum class Acquire : uint8_t { Auto, Peak, Hd, Normal };

// Выбор частоты выборки под развёртку: как можно быстрее, но чтобы экран влез в память.
struct PlanLimits {
    uint32_t minPeriod = 12;       // самая быстрая проверенная выборка через DMA
    uint32_t packFrom = 48;        // с этого периода процессор успевает упаковывать на ходу
    Acquire acquire = Acquire::Auto;
    bool afterglow = false;        // копить яркость за много захватов
    bool cpu20 = false;            // можно читать АЦП процессором на 20 МГц: быстрее, но с паузами
    bool catchAll = false;         // искать без пауз всюду, где это возможно и не выбраны 20 МГц
    uint32_t livePeriod = 0;       // с этого периода поиск успевает за DMA без упаковки, 0 = не успевает
    bool steady = false;           // и в Auto писать без остановки, где поиск успевает: точка триггера стоит в памяти на месте
    bool tape = false;             // лента: точка там шире периода многих сигналов, поэтому обычный режим хранит размах точки
};
struct SamplePlan {
    uint32_t period;               // тактов на выборку АЦП
    uint32_t decim;                // выборок на точку записи
    Store store;
    bool live;                     // Raw с поиском во время захвата
    bool map;                      // послесвечение копится в карте, кольцо маленькое
    uint64_t sppQ16;               // точек на пиксель, Q16
};
uint64_t windowCycles(int tb);          // тактов CPU на ширину экрана
SamplePlan planTimebase(int tb, const PlanLimits& lim);

// Число с приставкой СИ: si(buf, 1234, -6, "V") -> "1.23mV". Возвращает конец строки.
// fixed: всегда три цифры, чтобы показания не меняли ширину.
char* si(char* out, int64_t value, int exp10, const char* unit, bool fixed = false);
char* put(char* out, const char* s);

}  // namespace dso
