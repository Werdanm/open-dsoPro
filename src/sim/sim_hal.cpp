// Модель платы. Время виртуальное: его двигают только вызовы hal, поэтому прогон повторяем
// до бита и не зависит от скорости ПК.
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "core/adc_code.hpp"
#include "core/hal.hpp"
#include "core/remote.hpp"
#include "core/scales.hpp"
#include "core/view.hpp"
#include "sim/sim.hpp"

namespace {
uint64_t clk = 0, flashDone = 0;
bool running = false, burstMode = false, coupledAc = false;
uint32_t per = 120, lost = 0, size = hal::kRingSize;
uint64_t startClk = 0, asked = 0, written = 0;
int gain = 0;
double ground = 128;
uint32_t zeroOffset = 1310, zeroScale = 5000;
double acMean = 0;
uint32_t rng = 1;
std::function<double(double)> input = [](double) { return 0.0; };

double gauss() {                       // сумма равномерных, достаточно для шума
    double s = 0;
    for (int i = 0; i < 4; ++i) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        s += double(rng) / 4294967296.0;
    }
    return (s - 2.0) * 1.732;
}

void pump() {                          // «DMA»: дописать всё, что должно было случиться
    if (!running) return;
    const uint64_t due = (clk - startClk) / per;
    while (asked < due) {
        const double t = double(startClk + asked * per) / hal::kCpuHz;
        double v = input(t);
        if (coupledAc) v -= acMean;
        double c = ground + sim::offsetCodes + sim::gainOffset[gain] + v * 1e6 * sim::gainError[gain] / dso::kUvPerCode[gain];
        if (sim::noiseCodes > 0) c += gauss() * sim::noiseCodes;
        ++asked;
        if (sim::loseEvery && asked % sim::loseEvery == 0) { ++lost; continue; }
        const uint8_t code = uint8_t(std::clamp(int(std::lround(c)), 0, 255));
        hal::ring[written++ & (size - 1)] = uint16_t(dso::encodeRaw(code) | 0x10);   // PC4 = 1
        if (burstMode && written == size) { running = false; return; }
    }
}
}  // namespace

namespace hal {
alignas(4) uint16_t ring[kArenaBytes / 2];

uint64_t now() { clk += 20; return clk; }
void spent(uint32_t c) { sim::advance(uint64_t(c * sim::slower)); }
void searched(uint32_t c) { sim::advance(uint64_t(c * (sim::slowerSearch ? sim::slowerSearch : sim::slower))); }
void idle() { sim::advance(kCpuHz / 1000); if (sim::onIdle) sim::onIdle(); }
uint32_t flashId() { return 0xEF4010; }                      // говорим «64 КБ», чтобы копия снималась быстро
void flashRead(uint32_t a, uint8_t* to, uint32_t n) {
    sim::advance(400 + n * 64);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t k = a + i - kCalibrationAt;
        const uint32_t m = a + i - kSettingsAt;
        const uint32_t f = a + i - kFilesAt;
        if (f < sizeof sim::fileArea) { to[i] = sim::fileArea[f]; continue; }
        to[i] = k < kCalibrationSize ? sim::calSector[k] : m < kSettingsSize ? sim::setSector[m] : uint8_t((a + i) * 7 + ((a + i) >> 8));
    }
}
bool flashBusy() { return clk < flashDone; }
void eraseSettings() {
    if (flashBusy()) return;                                 // настоящая микросхема такую команду тоже не примет
    ++sim::setErases;
    flashDone = clk + kCpuHz / 16;
    std::fill(std::begin(sim::setSector), std::end(sim::setSector), uint8_t(0xFF));
}
void programSettings(uint32_t at, const uint8_t* d, uint32_t n) {
    if (flashBusy() || at % 256 + n > 256) return;
    ++sim::setPrograms;
    sim::advance(5000);
    flashDone = clk + kCpuHz / 1000;
    if (!sim::flashBroken) for (uint32_t i = 0; i < n; ++i) sim::setSector[at + i] &= d[i];   // запись умеет только сбрасывать биты
}
static bool alive() { return sim::powerFailsAfter < 0 || (sim::powerFailsAfter > 0 && sim::powerFailsAfter--); }
bool eraseFileSector(uint32_t s) {
    if (s >= kFileSectors) return false;
    sim::advance(kCpuHz / 22);
    if (!alive() || sim::flashBroken) return false;
    ++sim::fileErases;
    std::fill(sim::fileArea + s * kSector, sim::fileArea + (s + 1) * kSector, uint8_t(0xFF));
    return true;
}
bool programFile(uint32_t at, const uint8_t* d, uint32_t n) {
    if (at >= sizeof sim::fileArea || at % 256 + n > 256) return false;
    sim::advance(kCpuHz / 1400 + n * 64);
    if (!alive()) return false;
    if (!sim::flashBroken) for (uint32_t i = 0; i < n; ++i) sim::fileArea[at + i] &= d[i];
    return true;
}
bool writeCalibration(const uint8_t* d, uint32_t n) {
    sim::advance(kCpuHz / 16);                               // стирание
    ++sim::calWrites;
    std::fill(std::begin(sim::calSector), std::end(sim::calSector), uint8_t(0xFF));
    if (!sim::flashBroken) std::copy(d, d + n, sim::calSector);
    return true;
}
void samplerStart(uint32_t period, bool burst, uint32_t n) {
    pump();
    size = n;
    clk += 400;
    per = period; burstMode = burst;
    startClk = clk; asked = written = 0; lost = 0;
    running = true;
    if (burst && period == kCpuPeriod) sim::advance(uint64_t(n) * period);   // процессор занят чтением
}
void samplerStop() { pump(); running = false; }
bool samplerRunning() { sim::advance(200); return running; }
uint64_t samplerWritten() { sim::advance(60); return written; }
uint32_t samplerLost() { return lost; }

void setGain(int g) { pump(); gain = g; }
void setZeroLine(uint16_t offset, uint32_t scale) { zeroOffset = offset; zeroScale = scale; }
void setZeroDac(int dac) { pump(); ground = (dac - sim::dacOffset) * 1000 / sim::dacScale; }
void setGroundCode(int c) { setZeroDac(int(zeroOffset + zeroScale * uint32_t(c) / 1000)); }
void setAcCoupling(bool ac) {
    pump();
    coupledAc = ac;
    acMean = 0;
    for (int i = 0; i < 20000; ++i) acMean += input(i * 5e-6) / 20000;   // среднее за 100 мс
}

bool (*tap)(int, int, int, int, const uint16_t*, uint16_t) = nullptr;

void blit(int x, int y, int w, int h, const uint16_t* px) {
    if (tap && tap(x, y, w, h, px, 0)) return;
    if (x < 0 || y < 0 || x + w > sim::kW || y + h > sim::kH) ++sim::offScreen;
    if (w == 1 && y >= dso::kPlotY && y < dso::kPlotY + dso::kPlotH) { sim::shortColumns += h < dso::kPlotH; sim::fieldPixels += uint32_t(h); }
    for (int r = 0; r < h; ++r)
        for (int c = 0; c < w; ++c)
            if (x + c >= 0 && x + c < sim::kW && y + r >= 0 && y + r < sim::kH)
                sim::screen[(y + r) * sim::kW + x + c] = px[r * w + c];
    sim::advance(uint64_t((w * h * 24 + 150) * sim::slower));
    if (remote::mirroring) remote::sendPixels(x, y, w, h, px);
}
void fill(int x, int y, int w, int h, uint16_t color) {
    if (tap && tap(x, y, w, h, nullptr, color)) return;
    for (int r = std::max(y, 0); r < std::min(y + h, sim::kH); ++r)
        for (int c = std::max(x, 0); c < std::min(x + w, sim::kW); ++c) sim::screen[r * sim::kW + c] = color;
    sim::advance(uint64_t((w * h * 18 + 150) * sim::slower));
    if (remote::mirroring) remote::sendFill(x, y, w, h, color);
}
uint16_t keys() { return uint16_t(sim::keysDown | remote::keys()); }
int batteryCode() {
    pump();
    ++sim::batteryReads;
    sim::batteryBadReads += running;
    sim::advance(3550 * kCyclesPerUs);
    return sim::batteryCode;
}
bool charging() { return sim::charging; }
void selfTest() {                                            // на ПК проверять нечего, но память портим, как dmaTest на плате
    samplerStop();
    for (uint32_t i = 0; i < kRingSize; ++i) ring[i] = uint16_t(dso::encodeRaw(uint8_t(128 + i % 3)) | 0x10);
    fill(0, 0, sim::kW, sim::kH, 0);
    sim::advance(kCpuHz);
}
}  // namespace hal

namespace sim {
uint16_t screen[kW * kH];
uint16_t keysDown = 0;
double slower = 1, slowerSearch = 0;
double noiseCodes = 0.7, offsetCodes = 0, gainOffset[5] = {}, gainError[5] = {1, 1, 1, 1, 1}, dacOffset = 1310, dacScale = 5000;
uint8_t calSector[4096], setSector[4096], fileArea[300 * 4096];
int fileErases = 0;
int64_t powerFailsAfter = -1;
int setErases = 0, setPrograms = 0;
int calWrites = 0;
bool flashBroken = false;
uint32_t loseEvery = 0, offScreen = 0, shortColumns = 0, fieldPixels = 0;
std::function<void()> onIdle;

void advance(uint64_t c) { clk += c; pump(); }

int batteryCode = 2322, batteryReads = 0, batteryBadReads = 0;
bool charging = false;
void reset() {
    batteryCode = 2322; charging = false; batteryReads = batteryBadReads = 0;
    clk = 0; running = false; lost = 0; asked = written = 0;
    gain = 0; ground = 128; coupledAc = false; keysDown = 0; loseEvery = 0; noiseCodes = 0.7; offsetCodes = 0; rng = 1; slower = 1; slowerSearch = 0;
    zeroOffset = 1310; zeroScale = 5000; dacOffset = 1310; dacScale = 5000; calWrites = 0; flashBroken = false;
    for (int i = 0; i < 5; ++i) { gainOffset[i] = 0; gainError[i] = 1; }
    std::fill(std::begin(calSector), std::end(calSector), uint8_t(0xFF));
    const uint8_t stock[10] = {0x05, 0x1E, 0, 0, 0x13, 0x88, 0x20, 0x00, 0x14, 0xAC};   // 1310, 5000 и мусор, как пишет сток
    std::copy(stock, stock + 10, calSector);
    flashDone = 0; setErases = setPrograms = fileErases = 0;
    powerFailsAfter = -1;
    std::fill(std::begin(fileArea), std::end(fileArea), uint8_t(0xFF));
    std::fill(std::begin(setSector), std::end(setSector), uint8_t(0xFF));
    const uint8_t menu[5] = {0, 0xFF, 0, 2, 0};
    std::copy(menu, menu + 5, setSector);
    std::fill(std::begin(hal::ring), std::end(hal::ring), uint16_t(0));
}
void setSignal(std::function<double(double)> f) { pump(); input = std::move(f); }

namespace {
double frac(double x) { return x - std::floor(x); }
// Фронт конечной длительности: 0..1 за время rise.
double edge(double t, double rise) { return std::clamp(t / rise, 0.0, 1.0); }

double uart(double t) {                          // 115200 8N1, «OK\r\n» пачками раз в 5 мс
    static const char msg[] = "OK\r\n";
    const double bit = 1.0 / 115200;
    const int n = int(frac(t / 5e-3) * 5e-3 / bit);
    if (n >= 40) return 3.3;
    const int pos = n % 10;
    const bool hi = pos == 0 ? false : pos == 9 ? true : (msg[n / 10] >> (pos - 1)) & 1;
    return hi ? 3.3 : 0.05;
}
double onewire(double t) {                       // сброс, ответ датчика, затем SKIP ROM (0xCC)
    double us = frac(t / 10e-3) * 10e3;
    if (us < 480) return 0.1;
    us -= 480;
    if (us >= 30 && us < 150) return 0.15;       // присутствие
    us -= 480;
    if (us < 0 || us >= 8 * 70) return 5.0;
    const int i = int(us / 70);
    return us - i * 70 < ((0xCC >> i) & 1 ? 6 : 60) ? 0.1 : 5.0;
}
double bmc(double t) {                           // линия CC: преамбула PD 300 кбит/с раз в 4 мс
    const double half = 1.0 / 600e3;
    const double local = frac(t / 4e-3) * 4e-3;
    const int h = int(local / half);
    if (h >= 128) return 0.0;
    // 0101...: переход в начале каждого бита, у единицы ещё и в середине.
    const int bit = h / 2, second = h & 1;
    const int transitions = bit / 2 * 3 + (bit & 1 ? 1 : 0) + 1 + ((bit & 1) && second ? 1 : 0);
    const double k = edge(local - h * half, 400e-9);
    const bool flips = !second || (bit & 1);
    const double to = transitions & 1 ? 1.12 : 0.0;
    return flips ? to * k + (1.12 - to) * (1 - k) : to;
}
}  // namespace

const std::vector<Signal>& signals() {
    static const std::vector<Signal> list = {
        {"sine", "Sine 1 kHz 4 Vpp", [](double t) { return 2 * std::sin(6.283185307 * 1000 * t); }},
        {"sine1m", "Sine 1 MHz 2 Vpp", [](double t) { return std::sin(6.283185307 * 1e6 * t); }},
        {"square", "Square 20 kHz 30% 3.3 V", [](double t) { return frac(t * 20e3) < 0.3 ? 3.3 : 0.0; }},
        {"glitch", "Rare 2 us pulse, 3 per second", [](double t) { return frac(t * 3) * (1.0 / 3) < 2e-6 ? 3.0 : 0.0; }},
        {"runt", "10 kHz, every 50th pulse is short", [](double t) {
             const double n = t * 10e3;
             return frac(n) < (int64_t(n) % 50 == 7 ? 0.05 : 0.5) ? 3.3 : 0.0; }},
        {"uart", "UART 115200 'OK'", uart},
        {"onewire", "1-Wire reset + 0xCC", onewire},
        {"pd", "USB PD preamble (CC, BMC)", bmc},
        {"slow", "Sine 0.5 Hz 3 Vpp", [](double t) { return 1.5 * std::sin(3.14159265 * t); }},
        {"noisy", "Sine 1 kHz 200 mVpp in noise", [](double t) {
            static uint32_t x = 1;
            double n = 0;
            for (int i = 0; i < 4; ++i) { x = x * 1664525 + 1013904223; n += (x >> 16) / 65536.0 - 0.5; }
            return 0.1 * std::sin(6.283185307 * 1000 * t) + 0.015 * n;
        }},
        {"dc", "DC 1.0 V", [](double) { return 1.0; }},
    };
    return list;
}
bool select(const std::string& name) {
    for (const auto& s : signals())
        if (s.name == name) { setSignal(s.volts); return true; }
    return false;
}

namespace {
// deflate с готовой таблицей Хаффмана и поиском повторов: картинка в десятки раз меньше, а zlib не нужен.
std::vector<uint8_t> deflate(const std::vector<uint8_t>& d) {
    std::vector<uint8_t> out;
    uint32_t acc = 0, have = 0;
    auto bits = [&](uint32_t v, uint32_t n) {
        acc |= v << have;
        for (have += n; have >= 8; have -= 8, acc >>= 8) out.push_back(uint8_t(acc));
    };
    auto code = [&](uint32_t v, uint32_t n) { for (uint32_t i = n; i-- > 0;) bits(v >> i & 1, 1); };   // старшим битом вперёд
    auto symbol = [&](uint32_t s) {
        if (s < 144) code(0x30 + s, 8);
        else if (s < 256) code(0x190 + s - 144, 9);
        else if (s < 280) code(s - 256, 7);
        else code(0xC0 + s - 280, 8);
    };
    // Длина или расстояние v (от нуля) -> номер группы и уточняющие биты; в группе 2^k значений.
    auto group = [](uint32_t v, uint32_t k, uint32_t& extra, uint32_t& n) {
        n = 0;
        while (v >> n >= 2u << k) ++n;
        extra = v & ((1u << n) - 1);
        return (n << k) + (v >> n);
    };
    std::vector<int> head(1 << 15, -1), prev(d.size(), -1);
    auto hash = [&](size_t i) { return (d[i] * 0x9E3779B1u ^ d[i + 1] * 0x85EBCA6Bu ^ d[i + 2] * 0xC2B2AE35u) >> 17; };
    auto remember = [&](size_t i) { if (i + 2 < d.size()) { int& h = head[hash(i)]; prev[i] = h; h = int(i); } };
    bits(3, 3);                                           // последний блок, готовая таблица
    for (size_t i = 0; i < d.size();) {
        size_t best = 0, dist = 0;
        int at = i + 2 < d.size() ? head[hash(i)] : -1;
        for (int tries = 256; at >= 0 && i - size_t(at) <= 32768 && tries; --tries, at = prev[size_t(at)]) {
            size_t n = 0;
            while (n < 258 && i + n < d.size() && d[size_t(at) + n] == d[i + n]) ++n;
            if (n > best) { best = n; dist = i - size_t(at); }
        }
        if (best < 3) { symbol(d[i]); remember(i++); continue; }
        uint32_t extra = 0, n = 0;
        const uint32_t g = best == 258 ? 28 : group(uint32_t(best) - 3, 2, extra, n);
        symbol(257 + g);
        bits(extra, n);
        code(group(uint32_t(dist) - 1, 1, extra, n), 5);
        bits(extra, n);
        while (best--) remember(i++);
    }
    symbol(256);
    if (have) bits(0, 8 - have);
    return out;
}
}  // namespace

bool savePng(const std::string& path) {          // с палитрой, если цветов не больше 256
    std::vector<uint16_t> colors(screen, screen + kW * kH);
    std::sort(colors.begin(), colors.end());
    colors.erase(std::unique(colors.begin(), colors.end()), colors.end());
    const bool palette = colors.size() <= 256;
    auto rgb = [](std::vector<uint8_t>& v, uint16_t p) {
        const int r = p >> 11, g = p >> 5 & 63, b = p & 31;
        v.push_back(uint8_t(r << 3 | r >> 2));
        v.push_back(uint8_t(g << 2 | g >> 4));
        v.push_back(uint8_t(b << 3 | b >> 2));
    };
    std::vector<uint8_t> raw, plte;
    if (palette) for (uint16_t c : colors) rgb(plte, c);
    for (int y = 0; y < kH; ++y) {
        raw.push_back(0);
        for (int x = 0; x < kW; ++x) {
            const uint16_t p = screen[y * kW + x];
            if (palette) raw.push_back(uint8_t(std::lower_bound(colors.begin(), colors.end(), p) - colors.begin()));
            else rgb(raw, p);
        }
    }
    auto be = [](std::vector<uint8_t>& v, uint32_t x) { for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s)); };
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    const auto packed = deflate(raw);
    z.insert(z.end(), packed.begin(), packed.end());
    be(z, b << 16 | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    auto chunk = [&](const char* type, const std::vector<uint8_t>& d) {
        be(out, uint32_t(d.size()));
        const size_t from = out.size();
        out.insert(out.end(), type, type + 4);
        out.insert(out.end(), d.begin(), d.end());
        uint32_t crc = ~0u;
        for (size_t i = from; i < out.size(); ++i) {
            crc ^= out[i];
            for (int k = 0; k < 8; ++k) crc = crc >> 1 ^ (crc & 1 ? 0xEDB88320u : 0);
        }
        be(out, ~crc);
    };
    std::vector<uint8_t> h;
    be(h, kW); be(h, kH);
    h.insert(h.end(), {8, uint8_t(palette ? 3 : 2), 0, 0, 0});
    chunk("IHDR", h);
    if (palette) chunk("PLTE", plte);
    chunk("IDAT", z); chunk("IEND", {});
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
    return std::fclose(f) == 0 && ok;
}
}  // namespace sim
