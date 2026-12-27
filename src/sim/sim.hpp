// Управление моделью железа: сигналы на входе, виртуальное время, снимок экрана.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sim {

constexpr int kW = 320, kH = 240;
extern uint16_t screen[kW * kH];
extern uint16_t keysDown;

struct Signal { std::string name, title; std::function<double(double)> volts; };   // t в секундах
const std::vector<Signal>& signals();
bool select(const std::string& name);
void setSignal(std::function<double(double)> f);

void reset();                       // время, буфер, вход в исходное состояние
void advance(uint64_t cycles);
extern double slowerSearch;               // то же для поиска триггера, 0 = как slower
extern double noiseCodes;           // шум, среднеквадратичный, в кодах АЦП
extern double slower;                     // во сколько раз расчёты и рисование дольше обычных: на приборе часть цен выше, чем здесь
extern double offsetCodes;          // сдвиг нуля входа, коды АЦП
extern double gainOffset[5];        // добавка к нему на каждой ступени
extern double gainError[5];         // во сколько раз ступень усиливает сильнее расчётного
extern double dacOffset, dacScale;  // настоящая характеристика ЦАП: код АЦП = (ЦАП - offset) × 1000 / scale
extern uint8_t calSector[4096];     // сектор калибровки во флеш
extern uint8_t setSector[4096];     // и настроек
extern int setErases, setPrograms;
extern uint8_t fileArea[300 * 4096]; // и области осциллограмм
extern int fileErases;
extern int64_t powerFailsAfter;     // столько операций записи и стирания ещё пройдёт, потом ни одной; -1 = без сбоя
extern int calWrites;               // сколько раз его писали
extern bool flashBroken;            // запись не проходит
extern uint32_t loseEvery;          // терять каждый N-й запрос DMA (0 = не терять)

extern int batteryCode;             // код АЦП на делителе батареи
extern bool charging;
extern int batteryReads, batteryBadReads;   // замеров всего и посреди захвата: таких быть не должно
extern uint32_t shortColumns, fieldPixels;   // столбцов поля, выведенных не целиком, и всех его точек
extern uint32_t offScreen;          // сколько раз рисовали мимо экрана
extern std::function<void()> onIdle; // прибор ждёт ПК
bool savePng(const std::string& path);

}  // namespace sim
