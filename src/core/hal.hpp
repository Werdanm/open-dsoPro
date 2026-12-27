// Граница между ядром и железом. Реализации: target/hal_gd32.cpp и sim/sim_hal.cpp.
#pragma once
#include <cstdint>

namespace hal {

constexpr uint32_t kCpuHz = 120'000'000;   // 20 МГц × 6, как в стоке
constexpr uint32_t kCyclesPerUs = kCpuHz / 1'000'000;

// Одна общая память, которую режимы делят по-разному:
//   быстрые развёртки            кольцо DMA 16384 × 2 байта
//   быстрые с послесвечением     кольцо 4096 × 2 + карта яркости 30000 байт
//   медленные                    кольцо 4096 × 2 + хранилище 24576 байт
// Без послесвечения в конце свободно 5424 байта: там среднее (average) и прошлое событие в Normal (kept).
constexpr uint32_t kRingSize = 16384;      // самое большое кольцо, отсчётов
constexpr uint32_t kSmallRing = 4096;
constexpr uint32_t kCpuPeriod = 6;         // 20 МГц: DMA не успевает, порт читает процессор
constexpr uint32_t kFastDmaPeriod = 8;     // 15 МГц: предел DMA, включается только после проверки на плате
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
// Ноль вольт сдвигает ЦАП. Сначала его калибровка: код ЦАП = offset + scale × код АЦП / 1000.
void setZeroLine(uint16_t offset, uint32_t scale);
void setGroundCode(int code);              // какой код АЦП соответствует нулю вольт
void setZeroDac(int dac);                  // то же напрямую кодом ЦАП 0..4095, для калибровки
void setAcCoupling(bool ac);

// --- Экран 320×240, RGB565
void blit(int x, int y, int w, int h, const uint16_t* px);
void fill(int x, int y, int w, int h, uint16_t color);

// Если задан, получает всё рисуемое раньше экрана: точки px или заливку color. true = на экран не выводить.
extern bool (*tap)(int x, int y, int w, int h, const uint16_t* px, uint16_t color);

// Код внутреннего АЦП на делителе батареи, 0 = не измерился. Занимает 3,5 мс и отключает выход
// внешнего АЦП, поэтому звать только при остановленном захвате.
int batteryCode();
bool charging();                           // питание подключено; можно спрашивать всегда
void selfTest();                           // экран проверки железа, возврат по OK

uint16_t keys();                           // бит (код-1) = 1, пока кнопка нажата

// Внешняя SPI-флеш: код микросхемы (JEDEC) и содержимое.
uint32_t flashId();
void flashRead(uint32_t addr, uint8_t* to, uint32_t n);
// Прошивка пишет только в секторы калибровки и настроек и в область файлов. Адреса заданы здесь и не передаются,
// чтобы никакая ошибка выше не могла испортить остальные данные стока.
constexpr uint32_t kCalibrationAt = 0x13B000, kCalibrationSize = 4096;
bool writeCalibration(const uint8_t* data, uint32_t n);   // стирает сектор и пишет до 256 байт
// Настройки: команды только запускают работу, конец показывает flashBusy().
constexpr uint32_t kSettingsAt = 0x136000, kSettingsSize = 4096;
bool flashBusy();
void eraseSettings();
void programSettings(uint32_t offset, const uint8_t* data, uint32_t n);   // не дальше одной страницы 256 байт
// Файлы: бывшая область осциллограмм стока. at считается от её начала, за её край записать нельзя.
constexpr uint32_t kFilesAt = 0, kFileSectors = 300, kSector = 4096;
bool eraseFileSector(uint32_t sector);     // оба ждут конца: стирание обычно 45 мс, до 400
bool programFile(uint32_t at, const uint8_t* data, uint32_t n);   // в пределах страницы 256 байт

// Учёт времени расчётов. На плате время идёт само, симулятор прибавляет такты.
#ifdef __arm__
inline void spent(uint32_t) {}
inline void searched(uint32_t) {}
inline void idle() {}                     // ждём ПК
#else
void spent(uint32_t cycles);
void searched(uint32_t cycles);           // поиск триггера и упаковка: их цена меняется отдельно от рисования
void idle();
#endif

}  // namespace hal
