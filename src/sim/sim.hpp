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
extern double noiseCodes;           // шум, среднеквадратичный, в кодах АЦП
extern double offsetCodes;          // сдвиг нуля входа, коды АЦП
extern uint32_t loseEvery;          // терять каждый N-й запрос DMA (0 = не терять)

extern uint32_t offScreen;          // сколько раз рисовали мимо экрана
extern std::function<void()> onIdle; // прибор ждёт ПК
bool savePng(const std::string& path);

}  // namespace sim
