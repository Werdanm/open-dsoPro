// Команды генератора и форма сигнала. Общее для ESP32 и симулятора: проверки на ПК и на приборе
// видят один и тот же сигнал.
//
//   off                          0 В
//   square ГЦ ПРОМИЛЛЕ           меандр с заполнением, до 10 МГц. Заполнение 500 точное всегда, другое от 2 МГц
//                                округляется: у ШИМ на период остаётся 8...32 шага
//   pwm ГЦ ОТ ДО МС              меандр, заполнение плавно ходит ОТ...ДО промилле и обратно за МС миллисекунд
//   sine ГЦ РАЗМАХ ШУМ           синус с ЦАП, 100...5000 Гц; размах и шум в промилле полной шкалы
//   pulses НС МКС СКОЛЬКО НС2 N  импульсы шириной НС раз в МКС, каждый N-й шириной НС2 (N = 0: все одинаковые);
//                                СКОЛЬКО = 0: без конца
//   random НС ОТ ДО СКОЛЬКО ЗЕРНО  импульсы шириной НС через случайные промежутки ОТ...ДО мкс;
//                                одно ЗЕРНО всегда даёт одни и те же промежутки
//   dc УРОВЕНЬ                   постоянное напряжение с ЦАП, в промилле полной шкалы
//   wave ФИГУРА ГЦ НИЗ ВЕРХ      фигура с ЦАП, уровни в промилле полной шкалы (примерно 0,1...3,2 В).
//                                Частота повторения фигуры: triangle, saw, stairs 200...5000 Гц,
//                                am, burst, ring, runt, ecg, fm 5...150 Гц.
//                                am4: громкость меняется 4 раза за повтор, по 20 периодов синуса на каждый
//   data МЕСТО BASE64            кусок таблицы с ПК, до 384 байт с байта МЕСТО. Сигнал пока прежний, ответ «ok»
//   table СКОРОСТЬ РАЗМЕР        крутить первые РАЗМЕР байт таблицы на ЦАП, 20000...640000 байт в секунду.
//                                РАЗМЕР 16...4096, степень двойки. Форму считает ПК: tools/demo.py
//   train NxВЫС/НИЗ ...          до 8 групп по кругу: N раз высокий ВЫС нс и низкий НИЗ нс, всего до 500 импульсов
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>

namespace gen {

enum class Kind : uint8_t { Off, Square, Sine, Pulses, Wave, Train, Random, Dc, Pwm, Table };
enum class Shape : uint8_t { Triangle, Saw, Stairs, Am, Burst, Ring, Runt, Ecg, Fm, Am4 };
constexpr char kId[] = "ok dsogen 10";
constexpr const char* kShapes[] = {"triangle", "saw", "stairs", "am", "burst", "ring", "runt", "ecg", "fm", "am4"};

struct Group { uint32_t repeat, highNs, lowNs; };
constexpr int kGroups = 8;
constexpr uint32_t kTrainPulses = 500;      // передатчик повторяет сам только то, что влезло в его память: 512

// Сеть Wi-Fi. Имя и пароль разделяет табуляция: пробелы бывают и там, и там.
struct Network { char name[33] = {}, password[64] = {}; };
inline bool parseNetwork(const char* s, Network& to) {
    const char* const tab = std::strchr(s, '\t');
    if (!tab) return false;
    const size_t name = size_t(tab - s), password = std::strlen(tab + 1);
    if (!name || name >= sizeof to.name || password >= sizeof to.password || (password && password < 8)) return false;
    to = {};
    std::memcpy(to.name, s, name);
    std::memcpy(to.password, tab + 1, password);
    return true;
}

// Случайные промежутки. Тот же расчёт повторяет tools/soak.py, чтобы знать, когда был каждый импульс.
struct Gaps {
    uint32_t x;
    uint32_t next(uint32_t from, uint32_t to) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return from + x % (to - from + 1);
    }
};

struct Command {
    Kind kind = Kind::Off;
    uint32_t hz = 0, duty = 0;              // Square
    uint32_t dutyTo = 0, sweepMs = 0;       // Pwm: заполнение от duty до dutyTo и обратно
    uint32_t swing = 0, noise = 0;          // Sine
    uint32_t widthNs = 0, periodUs = 0, count = 0, otherNs = 0, every = 0;   // Pulses
    uint32_t untilUs = 0, seed = 0;         // Random: промежуток от periodUs до untilUs
    Shape shape = Shape::Triangle;          // Wave, частота в hz
    uint32_t low = 0, high = 0;             // Wave, а у Dc уровень в low
    uint32_t rate = 0, size = 0;            // Table
    Group groups[kGroups] = {};             // Train
    int groupCount = 0;

    // Номера импульсов с единицы.
    uint32_t width(uint32_t n) const { return every && n % every == 0 ? otherNs : widthNs; }
};

inline bool parseTrain(const char* s, Command& c) {
    c.kind = Kind::Train;
    uint32_t total = 0;
    for (int used; *s; s += used) {
        unsigned long n, high, low;
        used = 0;
        if (c.groupCount == kGroups || std::sscanf(s, " %lux%lu/%lu%n", &n, &high, &low, &used) != 3 || !used) return false;
        // Нулевая длительность для передатчика означает конец, длиннее 3,2 мс он не умеет.
        for (unsigned long ns : {high, low}) if (ns < 100 || ns > 3'200'000 || ns % 100) return false;
        if (!n || n > kTrainPulses || (total += uint32_t(n)) > kTrainPulses) return false;
        c.groups[c.groupCount++] = {uint32_t(n), uint32_t(high), uint32_t(low)};
    }
    return c.groupCount > 0;
}

// false: команда не понята или её не выполнить.
inline bool parse(const char* s, Command& c) {
    if (!std::strncmp(s, "train ", 6)) { c = {}; return parseTrain(s + 6, c); }
    char name[12] = {}, extra = 0;
    unsigned long v[5] = {};
    const int n = std::sscanf(s, "%11s %lu %lu %lu %lu %lu %c", name, &v[0], &v[1], &v[2], &v[3], &v[4], &extra);
    c = {};
    if (!std::strcmp(name, "off")) return n == 1;
    if (!std::strcmp(name, "square")) {
        c.kind = Kind::Square; c.hz = v[0]; c.duty = v[1];
        return n == 3 && c.hz >= 10 && c.hz <= 10'000'000 && c.duty >= 10 && c.duty <= 990;
    }
    if (!std::strcmp(name, "pwm")) {
        c.kind = Kind::Pwm; c.hz = v[0]; c.duty = v[1]; c.dutyTo = v[2]; c.sweepMs = v[3];
        return n == 5 && c.hz >= 100 && c.hz <= 100'000 && c.duty >= 10 && c.duty < c.dutyTo && c.dutyTo <= 990 && c.sweepMs >= 100 && c.sweepMs <= 60'000;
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
    if (!std::strcmp(name, "random")) {
        c.kind = Kind::Random; c.widthNs = v[0]; c.periodUs = v[1]; c.untilUs = v[2]; c.count = v[3]; c.seed = v[4];
        return n == 6 && c.widthNs >= 100 && c.widthNs <= 3'000'000 && c.periodUs >= 100 + c.widthNs / 1000 && c.periodUs <= c.untilUs &&
               c.untilUs <= 60'000'000 && c.count >= 1 && c.count <= 10'000 && c.seed;
    }
    if (!std::strcmp(name, "dc")) {
        c.kind = Kind::Dc; c.low = v[0];
        return n == 2 && c.low <= 1000;
    }
    if (!std::strcmp(name, "table")) {
        c.kind = Kind::Table; c.rate = v[0]; c.size = v[1];
        // Границы скорости те же, что у wave: на них ЦАП проверен. Таблицу заполняем целым числом повторов, поэтому степень двойки.
        return n == 3 && c.rate >= 20'000 && c.rate <= 640'000 && c.size >= 16 && c.size <= 4096 && !(c.size & (c.size - 1));
    }
    if (!std::strcmp(name, "wave")) {
        char shape[12] = {};
        c.kind = Kind::Wave;
        if (std::sscanf(s, "%*s %11s %lu %lu %lu %c", shape, &v[0], &v[1], &v[2], &extra) != 4) return false;
        c.hz = v[0]; c.low = v[1]; c.high = v[2];
        for (size_t i = 0; i < std::size(kShapes); ++i) {
            if (std::strcmp(shape, kShapes[i])) continue;
            c.shape = Shape(i);
            // Границы те же, что у синуса: ЦАП проверен на 25,6...640 тыс. отсчётов в секунду (ecg на 5 Гц: 20,5 тыс.).
            const bool simple = c.shape <= Shape::Stairs;
            return c.low <= 1000 && c.high <= 1000 && c.low < c.high &&
                   c.hz >= (simple ? 200u : 5u) && c.hz <= (simple ? 5000u : 150u);
        }
        return false;
    }
    return false;
}

// Разрядов счётчика ШИМ. Частота выходит делением 80 МГц на делитель с шагом 1/256 и на 2^разрядов, делитель меньше 1024.
// Половине периода хватает и одного разряда, а чем больше делитель, тем мельче шаг частоты: на 10 МГц он 10 кГц, на 1 МГц 100 Гц.
// Другому заполнению разрядов надо как можно больше. Тот же расчёт в tools/signals.py: по нему кнопки идут на один шаг делителя.
inline int squareBits(uint32_t hz, uint32_t duty) {
    int bits = 1;
    if (duty == 500) while (bits < 14 && (uint64_t(hz) << bits) * 1023 < 80'000'000u) ++bits;
    else while (bits < 14 && (80'000'000u >> (bits + 1)) >= hz) ++bits;
    return bits;
}

// Сколько шагов счётчика из 2^разрядов вывод держит высоким. Хотя бы один и не все, иначе вместо меандра была бы прямая.
inline uint32_t squareLevel(uint32_t hz, uint32_t duty) {
    const uint32_t steps = 1u << squareBits(hz, duty);
    return std::clamp<uint32_t>((steps * duty + 500) / 1000, 1, steps - 1);
}

// Заполнение у pwm через ms после начала, в промилле. У краёв медленнее, как качели.
inline float sweepDuty(const Command& c, float ms) {
    return float(c.duty) + float(c.dutyTo - c.duty) * (0.5f - 0.5f * std::cos(6.2831853f * ms / float(c.sweepMs)));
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

// Простая фигура занимает 1/32 таблицы, сложная всю.
inline uint32_t waveRate(const Command& c) { return c.hz * uint32_t(c.shape <= Shape::Stairs ? kPerPeriod : kSamples); }

// Высота фигуры 0...1, x: место в ней 0...1.
inline float shapeAt(Shape shape, float x) {
    constexpr float tau = 6.2831853f;
    const auto bump = [x](float at, float width) { const float d = (x - at) / width; return std::exp(-d * d); };
    switch (shape) {
        case Shape::Triangle: return x < 0.5f ? 2 * x : 2 - 2 * x;
        case Shape::Saw: return x;
        case Shape::Stairs: return std::floor(x * 8) / 7;
        case Shape::Am: return 0.5f + 0.5f * (0.55f - 0.45f * std::cos(tau * x)) * std::sin(tau * 64 * x);
        case Shape::Burst: return x < 0.125f ? 0.5f + 0.5f * std::sin(tau * 64 * x) : 0.5f;      // 8 периодов и тишина
        // Меандр, после каждого фронта затухающий звон.
        case Shape::Ring: {
            const float t = x < 0.5f ? x : x - 0.5f;
            const float ring = 0.3f * std::exp(-t * 40) * std::cos(tau * 64 * t);
            return x < 0.5f ? 0.8f - ring : 0.2f + ring;
        }
        // 64 импульса, у одного половинная высота.
        case Shape::Runt: {
            const float pulse = x * 64;
            return pulse - std::floor(pulse) >= 0.5f ? 0.0f : int(pulse) == 40 ? 0.5f : 1.0f;
        }
        case Shape::Ecg:
            return 0.2f + 0.12f * bump(0.2f, 0.03f) - 0.1f * bump(0.36f, 0.008f) + 0.8f * bump(0.39f, 0.01f)
                   - 0.18f * bump(0.42f, 0.009f) + 0.22f * bump(0.65f, 0.05f);
        case Shape::Am4: return 0.5f + 0.5f * (0.55f - 0.45f * std::cos(tau * 4 * x)) * std::sin(tau * 80 * x);
        // 64 периода, частота гуляет вокруг средней на ±20%.
        case Shape::Fm: return 0.5f + 0.5f * std::sin(tau * (64 * x + 2 * std::sin(tau * x)));
    }
    return 0;
}

inline void waveTable(const Command& c, uint8_t* out) {
    const int size = c.shape <= Shape::Stairs ? kPerPeriod : kSamples;
    for (int i = 0; i < kSamples; ++i) {
        const float v = float(c.low) + float(c.high - c.low) * shapeAt(c.shape, float(i % size) / float(size));
        out[i] = uint8_t(std::clamp(v * 0.255f + 0.5f, 0.0f, 255.0f));
    }
}

// Постоянный уровень тоже крутится таблицей: отдельного пути к ЦАП не нужно.
inline void levelTable(const Command& c, uint8_t* out) { std::memset(out, int(float(c.low) * 0.255f + 0.5f), kSamples); }
constexpr uint32_t kLevelRate = 128'000;

// Таблица с ПК. Лежит отдельно от той, что крутит ЦАП: пока идёт новая, прежний сигнал не портится.
struct Upload {
    uint8_t bytes[kSamples] = {};

    static int digit(char ch) {
        if (ch >= 'A' && ch <= 'Z') return ch - 'A';
        if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
        if (ch >= '0' && ch <= '9') return ch - '0' + 52;
        return ch == '+' ? 62 : ch == '/' ? 63 : -1;
    }

    // Строка после «data ». false: не разобрали или не влезает.
    bool load(const char* s) {
        unsigned long at;
        int used = 0;
        if (std::sscanf(s, "%lu %n", &at, &used) != 1 || !used || !s[used]) return false;
        uint32_t bits = 0;
        int have = 0;
        for (s += used; *s && *s != '='; ++s) {
            const int d = digit(*s);
            if (d < 0) return false;
            bits = bits << 6 | uint32_t(d);
            if ((have += 6) < 8) continue;
            have -= 8;
            if (at >= kSamples) return false;
            bytes[at++] = uint8_t(bits >> have);
        }
        return true;
    }

    void fill(const Command& c, uint8_t* out) const { for (uint32_t i = 0; i < kSamples; ++i) out[i] = bytes[i % c.size]; }
};

}  // namespace gen
