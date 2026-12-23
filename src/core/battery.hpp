// Заряд по коду внутреннего АЦП. Шкала взята из стока: у него 20 делений по 5%, пороги почти
// точно ложатся на три отрезка. Делитель на плате неизвестен, поэтому в вольты не пересчитываем.
// Проценты считаются по напряжению, а оно зависит и от нагрузки: точность 5...10%, не лучше.
#pragma once

namespace dso {

constexpr int kNoBattery = -1;

constexpr int batteryPercent(int code) {
    if (code < 1800 || code > 3000) return kNoBattery;    // на батарею не похоже: другая плата или обрыв
    struct Knot { int code, percent; };
    constexpr Knot knots[] = {{2216, 0}, {2246, 30}, {2296, 55}, {2341, 100}};
    if (code <= knots[0].code) return 0;
    for (int i = 1; i < 4; ++i) {
        const Knot a = knots[i - 1], b = knots[i];
        if (code <= b.code) return a.percent + (code - a.code) * (b.percent - a.percent) / (b.code - a.code);
    }
    return 100;
}

}  // namespace dso
