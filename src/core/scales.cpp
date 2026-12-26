#include "core/scales.hpp"

#include <algorithm>

namespace dso {

namespace {
constexpr uint32_t kRawWindow = 12'000;    // точек на экран: остальное кольцо нужно для поиска
constexpr uint32_t kMapWindow = 3'000, kMapSlowest = 24;   // реже 5 млн/с ради карты не снимаем: терялись бы уже заметные импульсы
constexpr uint32_t kCpuWindow = 4'500;
// Поиск без пауз не должен оставить на экране слишком мало точек. Без упаковки это 15 или 10 млн/с,
// и другого способа ничего не пропустить нет. С упаковкой 2,5 млн/с, тут уже лучше 10 млн с паузами.
constexpr uint32_t kLiveWindow = 25, kStreamWindow = 400;
constexpr uint32_t kPackedWindow = 20'000;
// Peak: точка занимает 2 байта. Число нарочно не круглое: точка ровно в полпериода (0,5 мс на 1 кГц) захватывала бы
// то всю волну, то половину, и по экрану ползли бы полосы, которых в сигнале нет.
constexpr uint32_t kCellWindow = 9'091;
// Лента в Acquire: Auto. Здесь хватает выборки реже, чем в Peak: кольцо идёт по кругу дольше, и экран с флеш ей не мешают.
// Периоды тоже не круглые, иначе 1 МГц попадал бы всегда в одно место волны.
constexpr struct { uint64_t window; uint32_t period; } kTape[] = {{300'000'000, 252}, {1'000'000'000, 1092}, {~0ull, 4236}};
// HD усредняет тем сильнее, чем шире точка: десяти на столбец хватает, а шум ниже, чем при тридцати.
constexpr uint32_t kHdWindow = 3'000, kHdFrom = 9'000;
// До 24 тактов АЦП тактируется с частотой выборки, дальше всегда 10 МГц и прореживание,
// поэтому большие периоды кратны 12.
constexpr uint32_t kPeriods[] = {hal::kFastDmaPeriod, 12, 15, 20, 24, 48, 60, 120, 240, 300, 600, 1200, 3000, 6000, 12000, 30000};
}  // namespace

uint64_t windowCycles(int tb) { return uint64_t(timebaseNs(tb)) * kDivsX * hal::kCyclesPerUs / 1000; }

SamplePlan planTimebase(int tb, const PlanLimits& lim) {
    const uint64_t window = windowCycles(tb);
    // Поиск без пауз возможен не на любой скорости.
    const uint32_t streamFrom = lim.livePeriod ? std::max(lim.livePeriod, lim.minPeriod) : lim.packFrom;
    const bool stream = lim.catchAll && window >= uint64_t(streamFrom) * (lim.livePeriod ? kLiveWindow : kStreamWindow);
    SamplePlan p{kPeriods[sizeof kPeriods / sizeof kPeriods[0] - 1], 1, Store::Packed, false, false, 0};
    const bool peak = lim.acquire == Acquire::Peak;
    const uint32_t cells = peak ? kCellWindow : kHdWindow;
    if (lim.tape && lim.acquire == Acquire::Auto) {
        const auto* t = kTape;
        while (window > t->window) ++t;
        p.period = std::max(lim.packFrom, t->period);
        p.decim = uint32_t((window + uint64_t(p.period) * kCellWindow - 1) / (uint64_t(p.period) * kCellWindow));
        p.store = Store::Peak;
    } else if ((peak || lim.acquire == Acquire::Hd) && window > uint64_t(lim.packFrom) * (peak ? kPackedWindow : kHdFrom)) {
        // АЦП работает быстро на любой развёртке, лишние выборки сворачиваются в точку.
        p.period = lim.packFrom;
        p.decim = uint32_t((window + uint64_t(p.period) * cells - 1) / (uint64_t(p.period) * cells));
        p.store = peak ? Store::Peak : Store::Hd;
    } else if (lim.cpu20 && window <= uint64_t(hal::kCpuPeriod) * (lim.afterglow ? kMapWindow : kCpuWindow)) {
        p.period = hal::kCpuPeriod;
        p.store = Store::Raw;
    } else {
        const auto pick = [&](bool map) {
            for (uint32_t t : kPeriods) {
                const bool pack = t >= lim.packFrom;
                if (t < lim.minPeriod || (stream && t < streamFrom) || (map && (pack || t > kMapSlowest))) continue;   // упакованная запись лежит на месте карты
                if (window > uint64_t(t) * (pack ? kPackedWindow : map ? kMapWindow : kRawWindow)) continue;
                p.period = t;
                p.store = pack ? Store::Packed : Store::Raw;
                return true;
            }
            return false;
        };
        // Ради послесвечения выборка реже, чем могла бы: на 50 мкс/дел 6 млн/с вместо 15. Кто его включил, ищет редкое,
        // и накопление ему нужнее частоты. Где не помогает и это, карты нет, и частота обычная.
        if (!lim.afterglow || !pick(true)) pick(false);
        // Реже 4 тыс/с железо не настраиваем: на самой медленной ленте берём каждую N-ю выборку.
        const uint64_t most = uint64_t(p.period) * kPackedWindow;
        if (window > most) p.decim = uint32_t((window + most - 1) / most);
    }
    // Если поиск успевает и на выбранной скорости, паузы не нужны, даже когда точек на экране мало.
    p.live = (lim.catchAll || lim.steady) && lim.livePeriod && p.store == Store::Raw && p.period != hal::kCpuPeriod &&
             p.period >= streamFrom;
    p.map = lim.afterglow && p.store == Store::Raw && window <= uint64_t(p.period) * kMapWindow;
    p.sppQ16 = (window << 16) / kWaveW / (uint64_t(p.period) * p.decim);
    return p;
}

char* put(char* out, const char* s) {
    while (*s) *out++ = *s++;
    *out = 0;
    return out;
}

char* si(char* out, int64_t value, int exp10, const char* unit, bool fixed) {
    if (value < 0) { *out++ = '-'; value = -value; }
    int64_t frac = 0;
    // Приводим к трём значащим цифрам.
    // Округляем один раз: по цифре за шаг 1,23445 превратилось бы в 1,24.
    int64_t div = 1;
    while (value / div >= 1000) { div *= 10; ++exp10; }
    value = (value + div / 2) / div;
    if (value == 1000) { value = 100; ++exp10; }
    if (value == 0) exp10 = 0;
    while (fixed && value > 0 && value < 100) { value *= 10; --exp10; }
    int digits = value >= 100 ? 3 : value >= 10 ? 2 : 1;
    int lead = digits + exp10;                       // позиция запятой
    int group = lead > 0 ? (lead - 1) / 3 : -((3 - lead) / 3);
    if (value == 0) group = 0;
    int decimals = group * 3 - exp10;                // знаков после запятой
    int64_t scale = 1;
    for (; decimals < 0; ++decimals) value *= 10;
    for (int i = 0; i < decimals; ++i) scale *= 10;
    frac = value % scale;
    int64_t whole = value / scale;
    char tmp[8];
    int n = 0;
    do { tmp[n++] = char('0' + whole % 10); whole /= 10; } while (whole && n < 8);
    while (n) *out++ = tmp[--n];
    if (frac || (fixed && scale > 1)) {
        *out++ = '.';
        while (frac || (fixed && scale > 1)) { scale /= 10; *out++ = char('0' + frac / scale); frac %= scale; }
    }
    if (group >= -3 && group <= 3 && group != 0) *out++ = "n\x7Fm kMG"[group + 3];
    return put(out, unit);
}

}  // namespace dso
