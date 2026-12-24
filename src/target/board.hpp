// То, что есть только на плате: запуск и самопроверка.
#pragma once
#include <cstdint>

namespace remote { struct Crash; }

namespace board {
// Шаги запуска: по последнему видно, где прибор завис. Названия повторены в tools/scope.py.
enum class Stage : uint32_t { Pins = 1, Lcd, DmaTest, Cpu20, Benchmark, SelfTest, App, Running };
void stage(Stage s);
uint32_t stackFree();                          // сколько байт стека ни разу не понадобилось
void checkStack();                             // стек исчерпан: остановиться с отчётом
void showCrash(const remote::Crash& c);        // последнее, что рисует прошивка
void init();                                   // всё, кроме тактов
bool clockOk();                                // кварц запустился, 120 МГц
void delayUs(uint32_t us);
// Прогнать 4 буфера на заданной скорости и вернуть число потерянных отсчётов.
constexpr uint32_t kDmaDead = 99999;           // DMA вообще не работает
uint32_t dmaTest(uint32_t period, bool lcdLoad);
// Когда читать АЦП внутри такта. bad[p]: сколько неверных выборок при чтении на p тактов позже фронта, p = 1...11.
// Сигнал не нужен: ноль проходит через середину шкалы, где меняются сразу все восемь бит. Возвращает false,
// если середина не встретилась. Общий вход лучше замкнуть.
constexpr uint32_t kPhases = 12;
// period: 12 или hal::kFastDmaPeriod, во втором случае p = 1...7.
bool phaseTest(uint32_t period, uint16_t bad[kPhases]);
uint32_t readPhase();                          // нынешний выбор
// Можно ли на 15 МГц читать АЦП вовремя, и в какой момент. Сигнал не нужен. false: не вышло.
bool fastReadInit();
uint32_t fastReadPhase();                      // выбранный момент, 0 = не нашёлся
// Проверить чтение АЦП процессором на 20 МГц и выбрать момент чтения. false: не вышло.
bool cpu20Init();
uint32_t cpu20CyclesX100();                    // тактов на выборку × 100, должно быть 600
uint32_t searchCostX10(uint32_t period);       // то же без упаковки
uint32_t scanCostX10(uint32_t period);         // тактов поиска на отсчёт ×10, пока работает DMA
}
