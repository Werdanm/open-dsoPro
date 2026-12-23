// Граница между ядром и железом. Реализации: target/hal_gd32.cpp и sim/sim_hal.cpp.
#pragma once
#include <cstdint>

namespace hal {

constexpr uint32_t kCpuHz = 120'000'000;   // 20 МГц × 6, как в стоке
constexpr uint32_t kCyclesPerUs = kCpuHz / 1'000'000;

// Одна общая память, которую режимы делят по-разному:
//   быстрые развёртки            кольцо DMA 16384 × 2 байта
//   быстрые с люминофором        кольцо 4096 × 2 + карта яркости 30000 байт
//   медленные                    кольцо 4096 × 2 + хранилище 24576 байт
constexpr uint32_t kRingSize = 16384;      // самое большое кольцо, отсчётов
constexpr uint32_t kSmallRing = 4096;
constexpr uint32_t kCpuPeriod = 6;         // 20 МГц: DMA не успевает, порт читает процессор
constexpr uint32_t kCpuRing = 8192;        // больше процессор за раз не читает
constexpr uint32_t kStoreBytes = 24576;
constexpr uint32_t kArenaBytes = kSmallRing * 2 + 30000;

// DMA пишет сюда сырые копии порта GPIOC.
extern uint16_t ring[kArenaBytes / 2];
inline uint8_t* store() { return reinterpret_cast<uint8_t*>(ring + kSmallRing); }
inline uint32_t* storeWords() { return reinterpret_cast<uint32_t*>(ring + kSmallRing); }

uint64_t now();                            // такты CPU с момента старта

// --- Выборка. period: тактов CPU между отсчётами.
// burst: таймеры остановятся сами, когда кольцо заполнится один раз.
// size: отсчётов в кольце, степень двойки.
// При period == kCpuPeriod и burst вызов вернётся, только когда кольцо заполнено: читает сам процессор.
void samplerStart(uint32_t period, bool burst, uint32_t size);
void samplerStop();
bool samplerRunning();
uint64_t samplerWritten();                 // сколько отсчётов уже лежит в памяти
uint32_t samplerLost();                    // после остановки: запрошено минус перенесено

// --- Аналоговая часть
void setGain(int gain);                    // 0..4, от грубого к чувствительному
void setGroundCode(int code);              // какой код АЦП соответствует нулю вольт
void setAcCoupling(bool ac);

// --- Экран 320×240, RGB565
void blit(int x, int y, int w, int h, const uint16_t* px);
void fill(int x, int y, int w, int h, uint16_t color);

int batteryLevel();                        // 0..4 деления; -1 = пока не измеряется
bool charging();
void selfTest();                           // экран проверки железа, возврат по OK

uint16_t keys();                           // бит (код-1) = 1, пока кнопка нажата

// Внешняя SPI-флеш, только чтение: код микросхемы (JEDEC) и содержимое.
uint32_t flashId();
void flashRead(uint32_t addr, uint8_t* to, uint32_t n);

// Учёт времени расчётов. На плате время идёт само, симулятор прибавляет такты.
#ifdef __arm__
inline void spent(uint32_t) {}
inline void idle() {}                     // ждём ПК
#else
void spent(uint32_t cycles);
void idle();
#endif

}  // namespace hal
