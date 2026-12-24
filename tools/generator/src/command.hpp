// Команды генератора и форма сигнала. Общее для ESP32 и симулятора: проверки на ПК и на приборе
// видят один и тот же сигнал.
//
//   off                          0 В
//   square ГЦ ПРОМИЛЛЕ           меандр с заполнением, до 1 МГц
//   sine ГЦ РАЗМАХ ШУМ           синус с ЦАП, 100...5000 Гц; размах и шум в промилле полной шкалы
//   pulses НС МКС СКОЛЬКО НС2 N  импульсы шириной НС раз в МКС, каждый N-й шириной НС2 (N = 0: все одинаковые);
//                                СКОЛЬКО = 0: без конца
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace gen {

enum class Kind : uint8_t { Off, Square, Sine, Pulses };

struct Command {
    Kind kind = Kind::Off;
    uint32_t hz = 0, duty = 0;              // Square
    uint32_t swing = 0, noise = 0;          // Sine
    uint32_t widthNs = 0, periodUs = 0, count = 0, otherNs = 0, every = 0;   // Pulses

    // Номера импульсов с единицы.
    uint32_t width(uint32_t n) const { return every && n % every == 0 ? otherNs : widthNs; }
};

// false: команда не понята или её не выполнить.
inline bool parse(const char* s, Command& c) {
    char name[12] = {}, extra = 0;
    unsigned long v[5] = {};
    const int n = std::sscanf(s, "%11s %lu %lu %lu %lu %lu %c", name, &v[0], &v[1], &v[2], &v[3], &v[4], &extra);
    c = {};
    if (!std::strcmp(name, "off")) return n == 1;
    if (!std::strcmp(name, "square")) {
        c.kind = Kind::Square; c.hz = v[0]; c.duty = v[1];
        return n == 3 && c.hz >= 10 && c.hz <= 1'000'000 && c.duty >= 10 && c.duty <= 990;
    }
    if (!std::strcmp(name, "sine")) {
        c.kind = Kind::Sine; c.hz = v[0]; c.swing = v[1]; c.noise = v[2];
        return n == 4 && c.hz >= 200 && c.hz <= 5000 && c.swing + c.noise <= 1000;
    }
    if (!std::strcmp(name, "pulses")) {
        c.kind = Kind::Pulses; c.widthNs = v[0]; c.periodUs = v[1]; c.count = v[2]; c.otherNs = v[3]; c.every = v[4];
        // Передатчик считает по 100 нс не дольше 3,2 мс, промежуток выдерживает процессор.
        const uint32_t longest = std::max(c.widthNs, c.otherNs);
        return n == 6 && c.widthNs >= 100 && (!c.every || c.otherNs >= 100) && longest <= 3'000'000 &&
               c.periodUs <= 1'000'000 && c.periodUs >= 100 + longest / 1000;
    }
    return false;
}

// Синус лежит в таблице, которую ЦАП крутит по кругу. Повторяющийся шум усреднение не уберёт,
// поэтому в таблице 32 периода и шум в каждом свой.
constexpr int kPeriods = 32, kPerPeriod = 128, kSamples = kPeriods * kPerPeriod;

inline void sineTable(const Command& c, uint8_t* out) {
    uint32_t x = 1;
    for (int i = 0; i < kSamples; ++i) {
        x = x * 1664525u + 1013904223u;
        const float noise = (float(x >> 16) / 65535.0f - 0.5f) * float(c.noise);
        const float v = 500.0f + 0.5f * float(c.swing) * std::sin(6.2831853f * float(i % kPerPeriod) / kPerPeriod) + noise;
        out[i] = uint8_t(std::clamp(v * 0.255f + 0.5f, 0.0f, 255.0f));
    }
}

}  // namespace gen
