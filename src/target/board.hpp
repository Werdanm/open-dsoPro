// То, что есть только на плате: запуск и самопроверка.
#pragma once
#include <cstdint>

namespace board {
void init();                                   // всё, кроме тактов
bool clockOk();                                // кварц запустился, 120 МГц
bool calibrationFound();                       // калибровка стока прочитана из SPI-флеш
void delayUs(uint32_t us);
// Прогнать 4 буфера на заданной скорости и вернуть число потерянных отсчётов.
constexpr uint32_t kDmaDead = 99999;           // DMA вообще не работает
uint32_t dmaTest(uint32_t period, bool lcdLoad);
// Проверить чтение АЦП процессором на 20 МГц и выбрать момент чтения. false: не вышло.
bool cpu20Init();
uint32_t cpu20CyclesX100();                    // тактов на выборку × 100, должно быть 600
uint32_t searchCostX10(uint32_t period);       // то же без упаковки
uint32_t scanCostX10(uint32_t period);         // тактов поиска на отсчёт ×10, пока работает DMA
}
