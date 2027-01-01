// Тесты ядра. Каждый проверяет обещание, на которое полагается пользователь прибора.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "core/acquisition.hpp"
#include "core/adc_code.hpp"
#include "core/app.hpp"
#include "core/remote.hpp"
#include "core/hal.hpp"
#include "core/capture_file.hpp"
#include "core/crc.hpp"
#include "core/deflate.hpp"
#include "core/files.hpp"
#include "core/screenshot.hpp"
#include "core/scales.hpp"
#include "core/view.hpp"
#include "sim/sim.hpp"

extern "C" volatile remote::Box remoteBox;
using namespace dso;
static int failures = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; std::printf("  FAIL %s:%d  %s\n", __func__, __LINE__, #c); } } while (0)

static std::vector<uint16_t> raw(const std::vector<int>& codes) {
    std::vector<uint16_t> v;
    for (int c : codes) v.push_back(encodeRaw(uint8_t(c)));
    return v;
}
static std::vector<uint64_t> events(const TriggerConfig& c, const std::vector<uint16_t>& s, uint32_t chunk) {
    Scanner sc;
    sc.configure(c);
    std::vector<uint64_t> out;
    for (uint32_t i = 0; i < s.size();) {
        const uint32_t n = std::min<uint32_t>(chunk, uint32_t(s.size()) - i);
        uint32_t at = i;
        uint64_t t;
        while (at < i + n && sc.scan(&s[at], i + n - at, at, 0, t)) { out.push_back(t); at = uint32_t(t); }
        i += n;
    }
    return out;
}
static int code(const Record& r, uint64_t i) { return r.q4(uint32_t(i)) / 16; }
static Store storeFor(uint32_t period) { return period < 48 ? Store::Raw : Store::Packed; }
static bool capture(Acquisition& a, double maxMs) {
    const uint64_t end = hal::now() + uint64_t(maxMs * 120'000);
    while (hal::now() < end) if (a.poll() == Acquisition::State::Done) return true;
    return false;
}

static void setItem(App& app, MenuPage page, MenuItem item, int times);
static void setAcquire(App& app, Acquire want) {
    const auto at = [](Acquire a) { return int(std::find(std::begin(kAcquires), std::end(kAcquires), a) - kAcquires); };
    setItem(app, MenuPage::Root, MenuItem::Acquire, (at(want) - at(app.settings().acquire) + 4) % 4);
    CHECK(app.settings().acquire == want);
}
static void toTimebase(App& app, int tb);
static void runFor(App& app, double ms);
static void levelTo(App& app, int64_t uv);
static bool rateIs(App& app, double want, double tolerance = 0.01);
static App& freshApp(const char* signal, bool cpu20 = false, uint32_t live = 0, uint32_t minPeriod = 12);
// С окном кадры рисуются дольше, а доля наблюдения появляется, только когда оно исчезнет. Здесь это мешало бы.
static App& withoutPopup(App& app) { const_cast<Settings&>(app.settings()).popup = PopupSize::Off; return app; }
static void adcBits() {
    for (int c = 0; c < 256; ++c)
        for (int noise : {0, 0x10, 0x1FC0, 0x1FD0}) {     // посторонние пины не влияют
            const uint16_t r = uint16_t(encodeRaw(uint8_t(c)) | noise);
            CHECK(decodeSlow(r) == c);
            CHECK(decode(r) == c);
        }
}
static void hysteresisRejectsNoise() {
    TriggerConfig c;                                       // уровень 128, гистерезис 4
    CHECK(events(c, raw({126, 129, 126, 129, 125, 130, 127}), 64).empty());
    CHECK((events(c, raw({100, 127, 129, 127, 129, 140, 127, 129}), 64) == std::vector<uint64_t>{2}));
    c.type = TrigType::Fall;
    CHECK((events(c, raw({200, 130, 127, 129, 127, 100, 127, 100}), 64) == std::vector<uint64_t>{2}));
}
static void pairKeysKeepOrder() {
    for (int c = 0; c < 256; ++c) {
        if (c) CHECK(codeKey(uint8_t(c)) > codeKey(uint8_t(c - 1)));
        for (uint32_t noise : {0u, 0x10u, 0x1FC0u, 0x1FD0u}) {
            const uint8_t d = uint8_t(c * 37 + 11);
            const uint32_t two = (encodeRaw(uint8_t(c)) | noise) | (encodeRaw(d) | (noise ^ 0x1FD0u)) << 16;
            CHECK(pairKeys(two) == (codeKey(uint8_t(c)) << 16 | codeKey(d)));
        }
    }
}
// Быстрый поиск обязан находить ровно то же, что простой, по одной выборке за раз.
static void fastSearchMatchesSimple() {
    uint32_t x = 99;
    const auto rnd = [&] { x = x * 1664525 + 1013904223; return x >> 16; };
    uint64_t found = 0;
    for (int round = 0; round < 3000; ++round) {
        TriggerConfig c;
        c.type = TrigType(round % 3);
        c.hyst = uint8_t(1 + rnd() % 12);
        c.level = uint8_t(round % 7 ? 20 + rnd() % 216 : rnd());
        const int step = 1 + int(rnd() % 60);
        std::vector<uint16_t> s;
        int v = c.level;
        for (int i = 0; i < 300; ++i) {
            v = std::clamp(v + int(rnd() % (2 * step + 1)) - step, 0, 255);
            s.push_back(uint16_t(encodeRaw(uint8_t(v)) | (rnd() & 0x1FD0)));
        }
        Scanner sc;
        sc.configure(c);
        const int level = sc.config().level, lo = std::max(1, level - sc.config().hyst), hi = std::min(254, level + sc.config().hyst);
        std::vector<uint64_t> simple;
        for (int i = 0, state = 0; i < int(s.size()); ++i) {
            const int k = decodeSlow(s[i]);
            const bool rise = state < 0 && k >= level, fall = state > 0 && k <= level;
            if (rise || fall) {
                state = 0;
                if (c.type == TrigType::Both || rise == (c.type == TrigType::Rise)) simple.push_back(uint64_t(i));
            }
            if (state == 0) state = k <= lo ? -1 : k >= hi ? 1 : 0;
        }
        found += simple.size();
        CHECK(events(c, s, 1 + rnd() % 70) == simple);
        CHECK(events(c, s, 300) == simple);
    }
    CHECK(found > 10'000);
}
// Точки Peak и HD складываются из тех же выборок, что видит Normal.
static void cellsMatchSamples() {
    const auto roll = [](Store st, uint32_t decim) {
        sim::reset();
        sim::noiseCodes = 0;
        sim::setSignal([](double t) { return 15 * std::sin(6.283185307 * 90'000 * t) * std::sin(6.283185307 * 700 * t); });
        Acquisition a;
        CaptureConfig c;
        c.period = 48; c.store = st; c.decim = decim; c.roll = true;
        a.start(c);
        const uint64_t end = hal::now() + 8 * 120'000;
        while (hal::now() < end) a.poll();
        const Record r = a.rollStop();
        std::vector<int> v;
        for (uint32_t i = 0; i < r.length; ++i) {
            const uint32_t k = (r.start + i) % r.capacity;
            if (st == Store::Packed) v.push_back(hal::store()[k]);
            else if (st == Store::Hd) v.push_back(hal::ring[hal::kSmallRing + k]);
            else v.push_back(hal::store()[2 * k] | hal::store()[2 * k + 1] << 8);
        }
        CHECK(r.first == 0);
        return v;
    };
    const std::vector<int> all = roll(Store::Packed, 1);
    CHECK(all.size() > 15'000);
    for (Store st : {Store::Peak, Store::Hd})
        for (uint32_t d : {2u, 3u, 7u, 40u, 700u}) {
            const std::vector<int> cells = roll(st, d);
            const size_t n = std::min(cells.size(), all.size() / d);
            CHECK(n >= 15'000 / d - 1 || n >= 12'288);
            size_t bad = 0;
            for (size_t i = 0; i < n; ++i) {
                int lo = 255, hi = 0, sum = 0;
                for (size_t k = i * d; k < (i + 1) * d; ++k) { lo = std::min(lo, all[k]); hi = std::max(hi, all[k]); sum += all[k]; }
                bad += cells[i] != (st == Store::Peak ? lo | hi << 8 : (sum * 16 + int(d) / 2) / int(d));
            }
            CHECK(bad == 0);
        }
}
static void chunksDoNotMatter() {
    std::vector<int> s;
    uint32_t x = 7;
    double v = 128;
    for (int i = 0; i < 20000; ++i) {
        x = x * 1664525 + 1013904223;
        v += (int(x >> 24) - 128) / 12.0 + (128 - v) * 0.02;
        s.push_back(std::min(255, std::max(0, int(v))));
    }
    const auto r = raw(s);
    for (int t = 0; t < 5; ++t) {
        TriggerConfig c;
        c.type = TrigType(t);
        c.width = 9;
        const auto whole = events(c, r, 1u << 30);
        CHECK(whole.size() > 20);
        for (uint32_t n : {1u, 3u, 7u, 8u, 9u, 512u}) CHECK(events(c, r, n) == whole);
    }
}
static void pulseWidth() {
    std::vector<int> s(10, 0);
    for (int w : {5, 20, 5}) { s.insert(s.end(), size_t(w), 255); s.insert(s.end(), 30, 0); }
    TriggerConfig c;
    c.type = TrigType::PulseHigh;
    c.width = 10;
    CHECK((events(c, raw(s), 64) == std::vector<uint64_t>{15, 100}));
    c.cond = WidthCond::Longer;
    CHECK((events(c, raw(s), 64) == std::vector<uint64_t>{65}));
    c.type = TrigType::PulseLow;
    c.width = 29;
    CHECK((events(c, raw(s), 64) == std::vector<uint64_t>{45, 95}));
}
static void pretriggerIsExact() {
    // На входе пила: значение прямо говорит, какой это отсчёт. Проверяем все отсчёты записи.
    for (uint32_t period : {12u, 120u, 1200u}) {
        sim::reset();
        sim::noiseCodes = 0;
        const double dt = period / 120e6;
        sim::setSignal([=](double t) { return (std::fmod(std::floor(t / dt + 0.5), 200) - 100) * kUvPerCode[0] * 1e-6; });
        Acquisition a;
        CaptureConfig c;
        c.period = period; c.store = storeFor(c.period); c.pre = 5000; c.post = 7000; c.mode = TrigMode::Normal;
        a.start(c);
        CHECK(a.poll() == Acquisition::State::Search);
        CHECK(capture(a, 2000));
        const Record& r = a.record();
        CHECK(r.triggered && r.lost == 0 && r.length >= 12000);
        const int first = code(r, 0);
        int bad = 0;
        for (uint32_t i = 0; i < r.length; ++i) {
            const int want = 28 + (first - 28 + int(i)) % 200;
            if (code(r, i) != want) ++bad;
        }
        CHECK(bad == 0);
        CHECK(code(r, uint64_t((r.trigQ16 + 65535) >> 16)) == 128);
    }
}
// Точка триггера стоит в памяти на заданном месте, а не там, где нашлась. Полоска памяти наверху не прыгает.
static void triggerStaysInMemory() {
    struct Case { int tb; double hz; bool normal; uint32_t live; int trace, acquire; };
    for (const Case& k : {Case{6, 1000, false, 8, 0, 0}, Case{6, 100'000, false, 8, 0, 0}, Case{4, 5000, false, 8, 0, 0},   // Auto, 20 млн/с кусками
                          Case{7, 1000, false, 8, 0, 0}, Case{7, 700, true, 8, 0, 0}, Case{7, 200'000, false, 8, 0, 0},      // 15 млн/с без пауз
                          Case{7, 3000, false, 0, 0, 0}, Case{9, 1000, false, 12, 0, 0}, Case{3, 100'000, true, 8, 0, 0},
                          Case{6, 20'000, false, 8, 2, 0}, Case{3, 30'000, true, 8, 2, 0},                                    // послесвечение
                          Case{10, 1000, false, 8, 0, 0}, Case{10, 300, true, 8, 0, 0}, Case{12, 170, false, 8, 0, 0},
                          Case{13, 100, false, 8, 0, 1}, Case{13, 100, true, 8, 0, 2}})                                       // Peak, HD
        for (int percent : {30, 60}) {
            App& app = withoutPopup(freshApp(nullptr, true, k.live, 8));
            static double hz;
            hz = k.hz;
            sim::setSignal([](double t) { return 2 * std::sin(6.283185307 * hz * t); });
            toTimebase(app, k.tb);
            if (k.trace) setItem(app, MenuPage::Display, MenuItem::Trace, k.trace);
            if (k.acquire) setAcquire(app, Acquire(k.acquire));
            setItem(app, MenuPage::Trigger, MenuItem::Pretrigger, percent / 10 - app.settings().pretrigger);
            CHECK(app.settings().pretrigger == percent / 10);
            if (k.normal) app.press(KeyTrig);
            runFor(app, 200);
            uint32_t seen = app.acquisition().stats().records;
            double lo = 100, hi = 0;
            int n = 0;
            uint32_t depth = 0;
            double want = percent;
            for (const uint64_t end = hal::now() + 120'000ull * 900; hal::now() < end;) {
                app.tick();
                if (app.acquisition().stats().records == seen) continue;
                seen = app.acquisition().stats().records;
                const Record& r = app.acquisition().record();
                const double at = double(r.trigQ16) / 65536 * 100 / r.length;
                lo = std::min(lo, at);
                hi = std::max(hi, at);
                depth = r.length;
                // Экран важнее процента: он помещается в запись целиком, триггер на нём посередине.
                const double half = double(windowCycles(k.tb)) / r.period / 2 * 100 / depth;
                want = std::clamp<double>(percent, half, 100 - half);
                CHECK(r.triggered && !r.lost);
                ++n;
            }
            if (n < 5 || lo < want - 0.3 || hi > want + 0.3)
                std::printf("  tb %d, %.0f Hz, normal %d, live %u, trace %d, acq %d: %d records of %u, trigger at %.2f...%.2f%%, want %.2f\n",
                            k.tb, k.hz, int(k.normal), k.live, k.trace, k.acquire, n, depth, lo, hi, want);
            CHECK(n >= 5 && lo >= want - 0.3 && hi <= want + 0.3);
        }
}
// Событие сразу после запуска, когда предзапись ещё не накоплена, терять нельзя.
static void earlyEventIsKept() {
    static double from, next;
    for (double second : {12'000.0, 40'000.0}) for (uint32_t period : {8u, 48u}) for (TrigMode mode : {TrigMode::Single, TrigMode::Normal, TrigMode::Auto}) {
        sim::reset();
        sim::noiseCodes = 0;
        CaptureConfig c;
        c.period = period; c.store = storeFor(period); c.live = period == 8; c.pre = c.post = 400; c.pretrigger = 40; c.mode = mode;
        const double step = period / 120e6;
        // Два импульса: первый на 1000-й выборке, раньше полной предзаписи.
        next = second;
        from = double(hal::now()) / hal::kCpuHz;
        static double unit;
        unit = step;
        sim::setSignal([](double t) { const double s = (t - from) / unit; return (s > 1000 && s < 1050) || (s > next && s < next + 50) ? 30.0 : -30.0; });
        Acquisition a;
        a.setScanCost(12);
        a.start(c);
        CHECK(capture(a, 100));
        const Record& r = a.record();
        const double at = double(r.first) + double(r.trigQ16) / 65536;
        // Normal ждёт второго, только пока первый цел в памяти, Auto дольше. Single берёт второй, если он ближе к месту
        // предзаписи и первый остаётся в той же записи.
        const bool single = mode == TrigMode::Single;
        const bool wait = mode == TrigMode::Auto || (second < 20'000 && (!single || period == 48));
        if (single) CHECK(r.first + c.pre <= 1000 && r.length >= storeCapacity(c.store) - (period == 8 ? Acquisition::kStopSlack : 0));
        CHECK(r.triggered && std::fabs(at - (wait ? second : 1000)) < 100);   // запуск тоже занимает время
        CHECK(!r.lost && a.stats().lateStops == 0);
    }
    // Пачка из 5 импульсов раз в 10 мс и удержание 6 мс: замена раннему событию тоже первая в пачке.
    sim::reset();
    sim::setSignal([](double t) { const double u = std::fmod(t, 0.01) * 1e6; return u < 500 && std::fmod(u, 100) < 50 ? 30.0 : -30.0; });
    Acquisition a;
    CaptureConfig c;
    c.period = 120; c.store = storeFor(c.period); c.pre = c.post = 50; c.pretrigger = 50; c.mode = TrigMode::Normal;
    c.holdoffCycles = 120 * 6000;
    a.start(c);
    int first = 0;
    for (int i = 0; i < 20; ++i) {
        CHECK(capture(a, 100));
        bool quiet = true;
        const uint64_t trig = uint64_t(a.record().trigQ16 >> 16);
        for (uint64_t k = 1; k < 50; ++k) quiet &= code(a.record(), trig - k) < 128;
        if (i > 0) first += quiet;
        a.start(c);
    }
    CHECK(first == 19);
}
// Single дописывает запись до полной глубины и на частом сигнале ставит триггер на место предзаписи.
static void singleFillsTheRecord() {
    struct Case { int tb; bool fast20, phosphor; uint32_t least; };
    for (const Case k : {Case{2, false, false, 15360}, Case{6, false, false, 15360}, Case{9, false, false, 15360}, Case{11, false, false, 24575},
                         Case{2, false, true, 3072}, Case{2, true, false, 8184}}) for (int shot = 0; shot < 4; ++shot) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) { return std::fmod(t * 50e3, 1.0) < 0.5 ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        if (k.fast20) setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        if (k.phosphor) setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        toTimebase(app, k.tb);
        app.press(KeyTrig);
        runFor(app, 200 + shot * 7.3);
        app.press(KeyTrig);
        runFor(app, 400);
        const Record& r = app.shown();
        CHECK(!app.running() && r.triggered && r.length >= k.least);
        // Точность места: период сигнала, 20 мкс. Левее половины экрана триггер стоять не может.
        const double at = double(r.trigQ16) / 65536, period = 20e-6 * 120e6 / r.period;
        const double half = double(windowCycles(k.tb)) / r.period / 2, depth = k.phosphor ? 3072 : k.fast20 ? 8184 : k.least;
        CHECK(at > depth * 0.3 - 2 && at < std::max(depth * 0.3, half) + period + 6);
    }
}
// Одно событие со звоном: триггер остаётся на первом фронте, хотя за ним есть и другие.
static void singleKeepsTheFirstEdge() {
    static double from;
    for (uint32_t period : {8u, 48u}) {
        sim::reset();
        sim::noiseCodes = 0;
        from = double(hal::now()) / hal::kCpuHz;
        static double unit;
        unit = period / 120e6;
        sim::setSignal([](double t) { const double s = (t - from) / unit; return s > 1000 && s < 3000 && std::fmod(s - 1000, 200) < 100 ? 30.0 : -30.0; });
        CaptureConfig c;
        c.period = period; c.store = storeFor(period); c.live = period == 8; c.pre = c.post = 400; c.pretrigger = 30; c.mode = TrigMode::Single;
        Acquisition a;
        a.setScanCost(12);
        a.start(c);
        CHECK(capture(a, 100));
        const Record& r = a.record();
        CHECK(r.triggered && std::fabs(double(r.first) + double(r.trigQ16) / 65536 - 1000) < 100 && r.length >= 15'360);
    }
}
// Без 20MSa/s глубина не зависит от режима, с ней везде одинаково меньше.
static void depthSurvivesTheMode() {
    for (bool fast20 : {false, true}) for (int tb : {0, 2, 6}) {
        App& app = withoutPopup(freshApp("square", true, 8, 8));
        sim::setSignal([](double t) { return std::fmod(t * 300e3, 1.0) < 0.9 ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        if (fast20) setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        toTimebase(app, tb);
        for (int i = 0; i < 6; ++i) {
            runFor(app, 300);
            if (app.mode() != TrigMode::Single) CHECK(app.shown().length == (fast20 ? 6144 : 15'360));
            app.press(KeyTrig);
        }
    }
}
static void noRareEventMissed() {
    // Импульс 2 мкс раз в 50 мс, непрерывный поиск при 2.5 МГц: должны поймать каждый.
    sim::reset();
    sim::setSignal([](double t) { return std::fmod(t, 0.05) > 0.0499 && std::fmod(t, 0.05) < 0.049902 ? 20.0 : 0.0; });
    Acquisition a;
    CaptureConfig c;
    c.period = 48; c.store = storeFor(c.period); c.pre = 500; c.post = 500; c.mode = TrigMode::Normal;
    c.trigger.level = 150;
    int got = 0;
    const uint64_t end = hal::now() + 120'000ull * 1001;
    a.start(c);
    while (hal::now() < end) if (a.poll() == Acquisition::State::Done) { ++got; a.start(c); }
    CHECK(got == 20);
    CHECK(a.stats().scanGaps == 0);
}
static void gapsAreReported() {
    sim::reset();
    sim::setSignal([](double) { return 0.0; });
    Acquisition a;
    CaptureConfig c;
    c.period = 48; c.store = storeFor(c.period); c.mode = TrigMode::Normal;
    a.start(c);
    a.poll();
    sim::advance(48ull * 40000);                          // главный цикл «завис»
    a.poll();
    CHECK(a.stats().scanGaps == 1);
}
static void lostSamplesAreReported() {
    for (uint32_t period : {12u, 120u}) {
        sim::reset();
        sim::select("sine");
        sim::loseEvery = 5000;
        Acquisition a;
        CaptureConfig c;
        c.period = period; c.store = storeFor(c.period);
        a.start(c);
        CHECK(capture(a, 500));
        if (period == 12) CHECK(a.record().lost > 0);
        CHECK((a.record().lost > 0) == (a.stats().lostRecords == 1));
    }
}
static void modes() {
    sim::reset();
    sim::setSignal([](double) { return 0.0; });
    Acquisition a;
    CaptureConfig c;
    for (uint32_t period : {12u, 120u}) {
        c.period = period; c.store = storeFor(c.period);
        c.mode = TrigMode::Auto;
        a.start(c);
        CHECK(capture(a, 200) && !a.record().triggered);
        c.mode = TrigMode::Normal;
        a.start(c);
        CHECK(!capture(a, 300));
    }
}
static void holdoff() {
    // Пачка из 5 импульсов раз в 10 мс. С удержанием 6 мс всегда берём первый.
    sim::reset();
    sim::setSignal([](double t) { const double u = std::fmod(t, 0.01) * 1e6; return u < 500 && std::fmod(u, 100) < 50 ? 30.0 : -30.0; });
    Acquisition a;
    CaptureConfig c;
    c.period = 120; c.store = storeFor(c.period); c.pre = 50; c.post = 50; c.mode = TrigMode::Normal;
    c.holdoffCycles = 120 * 6000;
    int first = 0;
    a.start(c);
    for (int i = 0; i < 20; ++i) {
        CHECK(capture(a, 50));
        bool quiet = true;                                // перед первым импульсом тишина
        const uint64_t trig = uint64_t(a.record().trigQ16 >> 16);
        for (uint64_t k = 1; k < 50; ++k) quiet &= code(a.record(), trig - k) < 128;
        sim::advance(120 * 300);
        if (i > 0) first += quiet;
        a.start(c);
    }
    CHECK(first == 19);
}
static void triggerPointIsStable() {
    // Дрожание точки триггера на чистом синусе: меньше 0.05 отсчёта.
    sim::reset();
    sim::noiseCodes = 0;
    const double f = 100'003;
    sim::setSignal([=](double t) { return 30 * std::sin(6.283185307 * f * t); });
    Acquisition a;
    CaptureConfig c;
    c.period = 12; c.store = storeFor(c.period); c.pre = 400; c.post = 400; c.mode = TrigMode::Normal;
    double worst = 0;
    for (int i = 0; i < 40; ++i) {
        a.start(c);
        if (!capture(a, 100)) { CHECK(false); return; }
        const double pos = double(a.record().trigQ16) / 65536;
        const uint32_t k = uint32_t(pos);
        const double x = pos - k;
        const int s0 = code(a.record(), k);
        const int s1 = code(a.record(), k + 1);
        worst = std::max(worst, std::fabs(s0 + (s1 - s0) * x - 128) / (s1 - s0));
        CHECK(s1 > s0);
    }
    CHECK(worst < 0.05);
}
static void timebases() {
    for (uint32_t minP : {8u, 12u, 15u, 20u, 24u})
        for (uint32_t pack : {48u, 60u, 72u})
            for (Acquire acq : {Acquire::Auto, Acquire::Normal, Acquire::Peak, Acquire::Hd})
                for (bool ph : {false, true})
                    for (int i = kFastest; i < kTimebases; ++i) {
                        const SamplePlan f = planTimebase(i, {minP, pack, acq, ph, true});
                        const bool cpu = f.period == hal::kCpuPeriod;
                        CHECK(cpu == (timebaseNs(i) <= (ph ? 10'000 : 20'000)));
                        if (cpu) {
                            const uint32_t need = uint32_t(f.sppQ16 * kWaveW >> 16) + 8;
                            CHECK(f.store == Store::Raw && f.map == ph);
                            CHECK(need <= (f.map ? hal::kSmallRing : hal::kCpuRing) * 3 / 4);
                        }
                        const SamplePlan all = planTimebase(i, {minP, pack, acq, ph, false, true});
                        if (timebaseNs(i) >= 50'000) CHECK(all.store != Store::Raw && all.period >= pack);
                        if (all.store != Store::Raw) CHECK(uint32_t(all.sppQ16 * kWaveW >> 16) >= 399);
                        for (uint32_t live : {8u, 12u, 24u}) {
                            const SamplePlan l = planTimebase(i, {minP, pack, acq, ph, false, true, live});
                            const SamplePlan on = planTimebase(i, {minP, pack, acq, ph, true, true, live});
                            CHECK((on.period == hal::kCpuPeriod) == cpu && !(cpu && on.live));
                            if (!cpu) CHECK(on.period == l.period && on.live == l.live);
                            const uint32_t points = uint32_t(l.sppQ16 * kWaveW >> 16) + 8;
                            if (l.store == Store::Raw) CHECK(l.live == (l.period >= std::max(live, minP)));
                            if (l.live) CHECK((points >= 24 + 8 || l.period == minP) && points <= (l.map ? hal::kSmallRing : hal::kRingSize) * 3 / 4);
                            if (timebaseNs(i) >= 500) CHECK(l.live || l.store != Store::Raw);
                        }
                        const SamplePlan p = planTimebase(i, {minP, pack, acq, ph});
                        CHECK(p.map == (ph && timebaseNs(i) <= 50'000));
                        if (ph && !p.map) {                     // карты нет: незачем и замедлять выборку
                            const SamplePlan plain = planTimebase(i, {minP, pack, acq, false});
                            CHECK(p.period == plain.period && p.store == plain.store && p.decim == plain.decim);
                        }
                        CHECK(p.period >= minP && (p.period < 24 || p.period % 12 == 0));
                        CHECK(p.store == Store::Raw || p.period >= pack);
                        const uint32_t points = uint32_t(p.sppQ16 * kWaveW >> 16) + 8;
                        const uint32_t cap = p.map ? hal::kSmallRing : storeCapacity(p.store);
                        CHECK(points <= (p.store == Store::Raw ? cap * 3 / 4 : cap - 512));
                        const double ns = double(p.sppQ16) / 65536 * p.period * p.decim / 0.12 * kDivX;
                        CHECK(std::fabs(ns / timebaseNs(i) - 1) < 0.001);
                        const bool slow = windowCycles(i) > uint64_t(pack) * (acq == Acquire::Hd ? 9'000 : 20'000);
                        CHECK((p.decim > 1) == (acq == Acquire::Peak || acq == Acquire::Hd ? slow : i > kSlowestTriggered));
                    }
}
static void numbers() {
    char b[32];
    auto f = [&](int64_t v, int e, const char* u) { si(b, v, e, u); return std::string(b); };
    CHECK(f(250, -9, "s") == "250ns");
    CHECK(f(1'000'000, -9, "s") == "1ms");
    CHECK(f(500'000'000, -9, "s") == "500ms");
    CHECK(f(1234, -6, "V") == "1.23mV");
    CHECK(f(-2'500'000, -6, "V") == "-2.5V");
    CHECK(f(9996, -3, "Hz") == "10Hz");
    CHECK(f(0, -6, "V") == "0V");
    CHECK(f(10'000'000, 0, "Sa/s") == "10MSa/s");
    CHECK(f(50, 0, "%") == "50%");
    CHECK(f(1005, -6, "V") == "1.01mV");
    CHECK(f(1'234'449, -6, "V") == "1.23V");              // округление один раз, а не по цифре
    CHECK(f(999'500, -6, "V") == "1V" && f(999'499, -6, "V") == "999mV");
}
static void frequency() {
    for (double f : {37.0, 1000.0, 50'000.0, 1'000'000.0}) {
        sim::reset();
        sim::setSignal([=](double t) { return 25 * std::sin(6.283185307 * f * t); });
        Acquisition a;
        int tb = 0;
        while (kTimebaseNs[tb] * 10e-9 * f < 4) ++tb;
        CaptureConfig c;
        const SamplePlan p = planTimebase(tb, {});
        c.period = p.period; c.store = storeFor(c.period);
        c.pre = c.post = uint32_t(p.sppQ16 * 160 >> 16) + 4;
        a.start(c);
        CHECK(capture(a, 5000));
        const Measurement m = measure(a.record(), 0, a.record().length);
        CHECK(m.periodic);
        CHECK(std::fabs(double(m.freqMilliHz) / 1000 / f - 1) < 0.01);
        CHECK(std::abs(int(m.dutyPermille) - 500) <= 10);
    }
}
static void autosetFindsSignals() {
    struct Case { const char* name; double freq; };
    for (const Case& k : {Case{"sine", 1000}, Case{"sine1m", 1e6}, Case{"square", 20000}}) {
        sim::reset();
        sim::select(k.name);
        static App app;
        app = App();
        app.begin(12, 18, 48);
        app.press(KeyAuto);
        const uint64_t end = hal::now() + 120'000ull * 3000;
        while (hal::now() < end) app.tick();
        const Measurement& m = app.measurement();
        std::printf("  %s: tb %lld ns, %d uV/div, f %.1f Hz\n", k.name, (long long)kTimebaseNs[app.timebase()],
                    kRanges[app.range()].uvPerDiv, double(m.freqMilliHz) / 1000);
        CHECK(m.periodic && std::fabs(double(m.freqMilliHz) / 1000 / k.freq - 1) < 0.02);
        CHECK(m.max < 255 && m.min > 0);
        const double divs = double(m.max - m.min) * kUvPerCode[kRanges[app.range()].gain] / kRanges[app.range()].uvPerDiv;
        CHECK(divs > 1.2 && divs < 7.5);                   // виден целиком и не слишком мал
        CHECK(app.acquisition().record().triggered);
    }
}

// minPeriod 8: прибор прошёл проверку на 15 млн/с. Поиск там стоит 6 тактов, как измерено на плате.
static App& freshApp(const char* signal, bool cpu20, uint32_t live, uint32_t minPeriod) {
    static App app;
    sim::reset();
    if (signal) sim::select(signal);
    app = App();
    app.begin(minPeriod, minPeriod < 12 ? 12 : 18, 48, cpu20, live);
    return app;
}
static void runFor(App& app, double ms) {
    const uint64_t end = hal::now() + uint64_t(ms * 120'000);
    while (hal::now() < end) app.tick();
}
// Узкие импульсы и малый размах. Шум и сдвиг нуля в несколько кодов бывают и на плате, а на 10 В/дел,
// с которых начинается AUTO, это десятки процентов сигнала.
static void autosetFindsPulses() {
    struct Case { double freq, duty, volts, base; };
    for (const Case& k : {Case{200'000, 0.05, 2.5, 0}, Case{330'000, 0.1, 2.5, 0}, Case{500'000, 0.9, 2.5, 0}, Case{150'000, 0.02, 2.5, -2.5},
                          Case{270'000, 0.5, 2.5, -1.25}, Case{100'000, 0.05, 1, 0}, Case{500'000, 0.1, 1, 0}, Case{50'000, 0.05, 0.3, 0},
                          Case{200'000, 0.5, 0.1, 0}, Case{1000, 0.5, 0.1, 0}, Case{50, 0.01, 2.5, 0}})
        for (int spoiled = 0; spoiled < 3; ++spoiled) {   // чистый вход, шум, сдвиг нуля
            App& app = freshApp(nullptr, true, 8, 8);
            const double f = k.freq * 1.000123;           // не кратно частоте выборки
            sim::setSignal([=](double t) {                // фронты с постоянной времени 70 нс, как измерено на плате
                const double period = 1 / f, on = k.duty * period, x = (t * f + 0.37 - std::floor(t * f + 0.37)) * period;
                const double a = std::exp(-on / 70e-9), b = std::exp(-(period - on) / 70e-9);
                const double top = (1 - a) / (1 - a * b);
                return k.base + k.volts * (x < on ? 1 - (1 - top * b) * std::exp(-x / 70e-9) : top * std::exp(-(x - on) / 70e-9));
            });
            if (spoiled == 1) sim::noiseCodes = 2;
            if (spoiled == 2) for (int i = 0; i < 5; ++i) sim::gainOffset[i] = i % 2 ? 6 : -6;
            runFor(app, 50);
            app.press(KeyAuto);
            runFor(app, k.freq < 1000 ? 2000 : 1200);
            const int before = failures;
            const Measurement& m = app.measurement();
            const double periods = double(kTimebaseNs[app.timebase()]) * 1e-8 * f;
            const double divs = double(m.max - m.min) * kUvPerCode[kRanges[app.range()].gain] / kRanges[app.range()].uvPerDiv;
            CHECK(m.periodic && std::fabs(double(m.freqMilliHz) / 1000 / f - 1) < 0.01);
            CHECK(periods > 1.99 && periods < 5.01);
            CHECK(m.min > 0 && m.max < 255 && divs > 1.4 && divs < 7.5);
            CHECK(app.acquisition().record().triggered);
            if (failures != before)
                std::printf("  %.0f Hz, duty %.2f, %.1f V from %.2f, spoiled %d: %.1f periods, %.1f div, f %.0f\n", k.freq, k.duty, k.volts, k.base,
                            spoiled, periods, divs, double(m.freqMilliHz) / 1000);
        }
}
// Помеха в 1 мкс поверх сигнала не должна решать за него. А когда кроме редких импульсов ничего нет, сигнал они и есть.
static void autosetIgnoresSpikes() {
    const auto frac = [](double x) { return x - std::floor(x); };
    int good = 0, total = 0;
    for (double f : {1000.123, 200'024.6})
        for (double spike : {0.8, 3.0, 6.0})
            for (int k = 0; k < 6; ++k) {
                App& app = freshApp(nullptr, true, 8, 8);
                const double every = k % 2 ? 0.05 : 0.02, at = k * 0.157;
                sim::setSignal([=](double t) { return (frac(t * f + at) < 0.5) + (frac(t / every + at) * every < 1e-6 ? spike : 0); });
                app.press(KeyAuto);
                runFor(app, 1000);
                const double periods = double(kTimebaseNs[app.timebase()]) * 1e-8 * f;
                good += periods > 1.99 && periods < 5.01 && app.range() >= 3 && app.levelUv() > 200'000 && app.levelUv() < 800'000;
                ++total;
            }
    std::printf("  spikes: %d of %d\n", good, total);
    CHECK(good * 10 >= total * 8);                        // выброс, попавший прямо в кадр, ещё может сбить развёртку
    App& app = freshApp(nullptr, true, 8, 8);
    sim::setSignal([=](double t) { return frac(t * 50) * 0.02 < 2e-6 ? 2.5 : 0.0; });
    app.press(KeyAuto);
    runFor(app, 2500);
    // Импульс короче шага выборки, и без Peak часть кадров его не видит: ждём кадр, где он есть.
    for (int i = 0; i < 100 && !app.measurement().periodic; ++i) runFor(app, 10);
    CHECK(app.measurement().periodic && app.levelUv() > 800'000 && app.levelUv() < 1'700'000);
    CHECK(kRanges[app.range()].uvPerDiv == 1'000'000);
    sim::setSignal([](double) { return 1.0; });           // без периода AUTO тоже заканчивается, и не на краю шкалы
    app.press(KeyAuto);
    runFor(app, 2000);
    CHECK(kTimebaseNs[app.timebase()] == 1'000'000 && kRanges[app.range()].uvPerDiv == 500'000);
}
static int filled(const App& app) {
    int n = 0;
    for (const Column c : app.view().col) n += c.lo <= c.hi;
    return n;
}
static void keysShortLongRepeat() {
    App& app = freshApp("sine");
    auto hold = [&](Key k, double ms) {
        sim::keysDown = uint16_t(1u << (k - 1)); runFor(app, ms);
        sim::keysDown = 0; runFor(app, ms > 200 ? 150 : 40);   // после удержания отпускание засчитывается не сразу
    };
    hold(KeyTrig, 50);
    CHECK(app.mode() == TrigMode::Normal && !app.menu().open());
    hold(KeyTrig, 700);                                    // ещё короткое
    CHECK(app.mode() == TrigMode::Single && !app.menu().open());
    hold(KeyTrig, 50); hold(KeyTrig, 50);
    hold(KeyTrig, 900);                                    // долгое: меню, режим не меняется
    CHECK(app.mode() == TrigMode::Normal && app.menu().page == MenuPage::Trigger);
    hold(KeyMenu, 50);
    CHECK(app.menu().page == MenuPage::Root && app.menu().item(app.menu().row) == MenuItem::OpenTrigger);
    hold(KeyMenu, 50);
    CHECK(!app.menu().open());
    const int tb = app.timebase();
    hold(KeyRight, 50);
    CHECK(app.timebase() == tb + 1);
    hold(KeyLeft, 800);                                    // автоповтор
    CHECK(app.timebase() < tb - 3);
    hold(KeyOk, 50);
    CHECK(app.focus() == Focus::Position);
    hold(KeyOk, 800);
    CHECK(app.focus() == Focus::Cursor);
}
static bool textsFit(const App& app);
static bool wholeFrame(App& app);
// Пока зажаты TRIG или 50%, стрелки крутят своё, а отпускание после них ничего не делает.
static void heldKeyLendsThePad() {
    const auto bit = [](Key k) { return uint16_t(1u << (k - 1)); };
    App& app = freshApp("sine");
    const auto keys = [&](int mask, double ms) { sim::keysDown = uint16_t(mask); runFor(app, ms); };
    const auto levelLit = [&] { return app.scene().levelActive; };
    const auto zeroLit = [&] { return app.scene().positionActive; };
    runFor(app, 300);
    const int tb = app.timebase(), range = app.range(), trig = bit(KeyTrig), half = bit(KeyHalf);

    keys(trig, 100);
    CHECK(!levelLit());                                    // короткое нажатие подсветкой не мигает
    keys(trig, 400);
    CHECK(levelLit() && app.focus() == Focus::Scale);
    const int64_t level = app.levelUv();
    keys(trig | bit(KeyUp), 50); keys(trig, 50);
    CHECK(app.levelUv() > level);
    keys(trig | bit(KeyRight), 50); keys(trig, 1500);      // после стрелки долгого уже нет
    CHECK(app.settings().type == TrigType::Fall && !app.popup());
    keys(0, 200);
    CHECK(app.mode() == TrigMode::Auto && !app.menu().open() && !levelLit());

    const int ground = app.scene().groundY, x = app.trigX();
    keys(half, 30);                                        // стрелка сразу, не дожидаясь подсветки
    keys(half | bit(KeyUp), 700);                          // с автоповтором
    CHECK(app.scene().groundY < ground - 10 && zeroLit());
    keys(bit(KeyUp), 1000);                                // 50% отпустили раньше стрелки: чувствительность не прыгает
    CHECK(app.range() == range && !zeroLit());
    keys(0, 150);
    keys(half | bit(KeyLeft), 50); keys(half, 50); keys(0, 200);
    CHECK(app.trigX() < x && app.scene().groundY < ground && app.levelUv() > level);
    CHECK(app.timebase() == tb && app.range() == range);
    keys(bit(KeyUp), 50); keys(0, 150);
    CHECK(app.range() == range + 1);                       // без зажатой кнопки всё по-старому

    keys(half, 2500);                                      // дольше, чем живёт обычное окно
    CHECK(app.popup() && app.scene().groundY < ground);    // подсказка висит, центр ждёт отпускания
    CHECK(textsFit(app));
    keys(0, 200);
    CHECK(app.scene().groundY == ground && app.trigX() == x && app.levelUv() == 0 && !app.popup());

    // Плашка мала и ради неё выводится только её место, а не всё поле.
    app.press(KeyRun);
    runFor(app, 700);
    for (const int key : {half, trig}) {
        keys(key, 100);
        CHECK(!app.popup());                               // короткое нажатие плашкой не мигает
        keys(key, 400);                                    // подсветка и подсказка о стрелках уже нарисованы
        CHECK(app.popup() && app.popup()->small && !app.drawing() && wholeFrame(app));
        char arrows[sizeof app.popup()->value];
        std::strcpy(arrows, app.popup()->value);
        const uint32_t px = sim::fieldPixels;
        keys(key, 500);
        const uint32_t spent = sim::fieldPixels - px;      // до wholeFrame: она рисует сама
        CHECK(app.popup() && app.popup()->small && std::strcmp(arrows, app.popup()->value) && !app.drawing() && wholeFrame(app));
        CHECK(spent > 0 && spent < uint32_t(kWaveW * kWaveH / 3));
        keys(key | bit(KeyLeft), 50); keys(0, 1300);       // стрелка отменяет; ждём, пока уйдёт и окно с типом триггера
        CHECK(!app.popup() && !app.menu().open() && !app.drawing() && wholeFrame(app));
    }
    app.press(KeyRun);
    keys(0, 300);

    keys(half, 300); keys(half | trig, 100); keys(half, 100);   // вторая кнопка не считается
    CHECK(app.mode() == TrigMode::Auto);
    keys(0, 150);
    keys(bit(KeyMenu), 50); keys(0, 150);
    const int row = app.menu().row;
    keys(trig, 50); keys(trig | bit(KeyDown), 50); keys(0, 150);     // в меню стрелки остаются за ним
    CHECK(app.menu().open() && app.menu().row == row + 1);
    CHECK(app.mode() == TrigMode::Auto);                   // и TRIG после них ничего не делает
}
// Другая кнопка отменяет зажатую, а TRIG и RUN вместе включают Single.
static void otherKeyCancelsHeld() {
    const auto bit = [](Key k) { return uint16_t(1u << (k - 1)); };
    App& app = freshApp("sine");
    const auto keys = [&](int mask, double ms) { sim::keysDown = uint16_t(mask); runFor(app, ms); };
    runFor(app, 300);
    app.press(KeyOk);
    for (int i = 0; i < 30; ++i) app.press(KeyUp);
    runFor(app, 300);
    const int ground = app.scene().groundY;
    for (const Key held : {KeyHalf, KeyTrig, KeyAuto, KeyProbe, KeyMenu}) for (double ms : {300.0, 1000.0}) {
        const bool x10 = app.x10();
        keys(bit(held), ms);
        CHECK(app.popup() && app.popup()->small);
        keys(bit(held) | bit(KeyOk), 900);                 // OK только отменяет, и долгого у него тут нет
        CHECK(!app.popup());
        keys(bit(held), 50); keys(0, 150);
        CHECK(app.focus() == Focus::Position && app.scene().groundY == ground && app.mode() == TrigMode::Auto && app.x10() == x10);
        CHECK(!app.menu().open() && app.running());
    }
    keys(bit(KeyHalf), 1000); keys(bit(KeyHalf) | bit(KeyCoupling), 50); keys(0, 150);
    CHECK(app.scene().groundY == ground);
    keys(bit(KeyTrig), 50); keys(bit(KeyTrig) | bit(KeyCoupling), 50); keys(bit(KeyCoupling), 50); keys(0, 150);
    CHECK(app.mode() == TrigMode::Normal);                 // быстро и внахлёст: сработали обе
    app.press(KeyTrig); app.press(KeyTrig);
    CHECK(app.mode() == TrigMode::Auto);

    for (int stopped = 0; stopped < 2; ++stopped) {
        sim::setSignal([](double) { return 0.0; });
        if (stopped) { app.press(KeyTrig); app.press(KeyTrig); runFor(app, 300); app.press(KeyRun); runFor(app, 700); CHECK(!app.running()); }
        keys(bit(KeyTrig), 300); keys(bit(KeyTrig) | bit(KeyRun), 50); keys(bit(KeyTrig), 1000); keys(0, 150);
        CHECK(app.mode() == TrigMode::Single && app.running() && !app.menu().open());
    }
    app.press(KeyTrig);
    CHECK(app.mode() == TrigMode::Auto);

    // Сообщение уступает место плашке: долгое действие не должно быть неожиданным.
    app.press(KeyOk); app.press(KeyOk);
    for (int i = 0; i < 25; ++i) app.press(KeyRight);
    CHECK(app.timebase() > kSlowestTriggered);
    keys(bit(KeyTrig), 50); keys(0, 150);
    keys(bit(KeyTrig), 1000);
    CHECK(app.popup() && app.popup()->small);
    keys(0, 150);
    CHECK(app.menu().open());
}
// С зажатой MENU стрелки уточняют то, что меняли последним.
static void menuKeyRefinesTheLast() {
    const auto bit = [](Key k) { return uint16_t(1u << (k - 1)); };
    for (int russian : {0, 1}) for (int large : {0, 1}) {
        App& app = freshApp("sine", true, 12);
        const Settings& set = app.settings();
        if (large) setItem(app, MenuPage::Display, MenuItem::Popup, 1);
        if (russian) setItem(app, MenuPage::System, MenuItem::Language, 1);
        // Плашка с подсказкой, потом значение: оба входят в экран.
        const auto chord = [&](Key with, Key k, double ms = 50) {
            const auto fits = [&] {
                const Popup* p = app.popup();
                return p && p->x > kFieldX && p->x + p->w < kFieldX + kWaveW && std::strlen(p->value) < sizeof p->value - 1;
            };
            sim::keysDown = bit(with); runFor(app, 300);
            CHECK(app.message() || (fits() && app.popup()->small));
            sim::keysDown = uint16_t(bit(with) | bit(k)); runFor(app, ms);
            CHECK(app.message() || (fits() && app.popup()->small == !large));
            sim::keysDown = bit(with); runFor(app, 50);
            sim::keysDown = 0; runFor(app, 150);
            CHECK(!app.menu().open());
        };
        const auto titled = [&](MenuItem i) { return app.popup() && !std::strcmp(app.popup()->caption, Menu::label(i)); };
        toTimebase(app, 5);
        runFor(app, 300);

        // После включения тема Trace; без послесвечения и усреднения вверх и вниз линия.
        chord(KeyMenu, KeyUp);
        CHECK(set.curve == Curve::Lines && titled(MenuItem::Curve));
        chord(KeyMenu, KeyRight); chord(KeyMenu, KeyRight, 1500);   // держали долго, а шаг один
        CHECK(set.afterglow && titled(MenuItem::Trace));
        const int fade = set.persist;
        app.press(KeyDown); app.press(KeyRight); app.press(KeyLeft);   // масштаб тему не меняет
        const int tb = app.timebase(), range = app.range();
        chord(KeyMenu, KeyUp);
        CHECK(set.persist == fade + 1 && titled(MenuItem::Persist));
        chord(KeyMenu, KeyUp, 1500);
        CHECK(set.persist == kFadeCount - 1 && !kFadeMs[set.persist]);   // Never, по кругу не идёт
        chord(KeyMenu, KeyDown, 2000);
        CHECK(set.persist == 0 && app.timebase() == tb && app.range() == range);
        toTimebase(app, 11);
        runFor(app, 3000);
        chord(KeyMenu, KeyUp);
        CHECK(app.message() && set.persist == 1);          // здесь послесвечения нет, и прибор говорит об этом
        runFor(app, 3000);
        toTimebase(app, 5);
        chord(KeyMenu, KeyRight);
        CHECK(set.average == 1);
        chord(KeyMenu, KeyDown);
        CHECK(set.average == 1);
        chord(KeyMenu, KeyUp, 1500);
        CHECK(set.average == 3 && titled(MenuItem::Trace));
        chord(KeyMenu, KeyRight);
        CHECK(!set.average && !set.phosphor);

        // Триггер: тип меняют в уровне, а MENU работает и из масштаба.
        chord(KeyTrig, KeyRight); chord(KeyTrig, KeyRight);
        CHECK(set.type == TrigType::Both && app.focus() == Focus::Scale);
        const int noise = set.noise, width = widthIndex(set.widthNs);
        chord(KeyMenu, KeyUp); chord(KeyMenu, KeyRight);
        CHECK(set.noise == noise + 1 && set.holdoff == 1 && titled(MenuItem::Holdoff));
        chord(KeyMenu, KeyLeft);
        chord(KeyTrig, KeyRight);
        chord(KeyMenu, KeyLeft); chord(KeyMenu, KeyUp);          // граница идёт влево: импульс шире
        CHECK(set.type == TrigType::PulseHigh && set.widthNs > kWidths[width] && set.cond == WidthCond::Longer);
        for (int i = 0; i < 3; ++i) chord(KeyTrig, KeyLeft);
        CHECK(set.type == TrigType::Rise);

        // Режим. Holdoff тут уточнение: тема после него остаётся.
        app.press(KeyTrig);
        chord(KeyMenu, KeyUp);
        CHECK(set.holdoff == 1);
        chord(KeyMenu, KeyRight);
        CHECK(set.pretrigger == 4 && titled(MenuItem::Pretrigger));
        chord(KeyMenu, KeyRight, 2000);
        CHECK(set.pretrigger == 9);
        app.press(KeyTrig);
        CHECK(app.mode() == TrigMode::Single);
        chord(KeyMenu, KeyUp); chord(KeyMenu, KeyLeft);
        CHECK(set.holdoff == 1 && set.pretrigger == 8);    // после Single ждать нечего
        app.press(KeyTrig);
        chord(KeyMenu, KeyLeft);
        CHECK(app.mode() == TrigMode::Auto && set.holdoff == 0 && set.pretrigger == 8);   // в Auto уточняем триггер

        chord(KeyProbe, KeyRight);
        CHECK(set.acquire == Acquire::Normal);
        const bool x10 = app.x10();
        chord(KeyMenu, KeyLeft);
        CHECK(set.acquire == Acquire::Auto && titled(MenuItem::Acquire) && app.x10() == x10);
        chord(KeyMenu, KeyDown);
        CHECK(!set.fast20);
        chord(KeyMenu, KeyUp); chord(KeyMenu, KeyUp);
        CHECK(set.fast20 || app.message());                // плата может и не уметь
        chord(KeyMenu, KeyDown);
        CHECK(!set.fast20);

        // Без стрелки открывается меню, сколько ни держи. Самопроверки на этой кнопке нет.
        for (double ms : {50.0, 400.0, 2000.0}) {
            sim::keysDown = bit(KeyMenu); runFor(app, ms);
            CHECK(!app.menu().open());
            sim::keysDown = 0; runFor(app, 150);
            CHECK(app.menu().page == MenuPage::Root && !app.popup());
            sim::keysDown = bit(KeyMenu); runFor(app, ms); sim::keysDown = 0; runFor(app, 150);
            CHECK(!app.menu().open());
        }
        // Этим путём самопроверку открывает scope.py phase.
        app.press(KeyMenu);
        for (int i = 0; i < 3; ++i) app.press(KeyDown);
        app.press(KeyOk); app.press(KeyUp); app.press(KeyUp);
        CHECK(app.menu().item(app.menu().row) == MenuItem::SelfTest);
    }
}
// Контакт зажатой кнопки ненадолго размыкается: это не отпускание.
static void heldKeySurvivesBounce() {
    const auto bit = [](Key k) { return uint16_t(1u << (k - 1)); };
    App& app = freshApp("sine", true, 12);
    const auto keys = [&](int mask, double ms) { sim::keysDown = uint16_t(mask); runFor(app, ms); };
    runFor(app, 300);
    const int menu = bit(KeyMenu), trig = bit(KeyTrig), tb = app.timebase();
    for (double gap : {12.0, 40.0, 80.0}) {
        keys(menu, 400);
        for (int i = 0; i < 5; ++i) { keys(0, gap); CHECK(!app.menu().open()); keys(menu, 30); }
        const Curve was = app.settings().curve;
        keys(menu | bit(KeyUp), 40);
        keys(bit(KeyUp), gap);                             // контакт пропал как раз под стрелкой
        keys(menu | bit(KeyUp), 40); keys(menu, 60);
        CHECK(app.settings().curve != was && app.timebase() == tb && !app.menu().open());
        keys(0, gap); keys(menu | bit(KeyUp), 50); keys(menu, 50);   // и перед ней
        CHECK(app.settings().curve != was && app.timebase() == tb);
        keys(0, 200);
        CHECK(!app.menu().open());                         // стрелка была: отпускание ничего не делает
    }
    keys(menu, 400); keys(0, 60);
    CHECK(!app.menu().open());
    keys(0, 90);
    CHECK(app.menu().open());                              // настоящее отпускание
    keys(menu, 50); keys(0, 60);
    CHECK(!app.menu().open());                             // короткое срабатывает быстрее
    keys(menu, 50); keys(menu | bit(KeyUp), 40); keys(bit(KeyUp), 40); keys(menu | bit(KeyUp), 40); keys(menu, 20); keys(0, 150);
    CHECK(!app.menu().open() && app.timebase() == tb);     // быстро со стрелкой: она уже была, ждём и тут
    keys(trig, 50); keys(0, 60);
    CHECK(app.mode() == TrigMode::Normal);
    keys(trig, 60); keys(0, 60);
    CHECK(app.mode() == TrigMode::Single);
    // Другая кнопка сразу после отпускания или в тот же миг не пропадает и не принимается за сочетание.
    for (double gap : {0.0, 20.0}) {
        keys(trig, 60);
        if (gap > 0) keys(0, gap);
        keys(menu, 60); keys(0, 60);
        CHECK(app.menu().open());
        app.press(KeyMenu);
        CHECK(!app.menu().open());
    }
    CHECK(app.mode() == TrigMode::Normal);
    while (app.mode() != TrigMode::Auto) app.press(KeyTrig);
    keys(trig, 300); keys(trig | bit(KeyUp), 50); keys(trig, 50); keys(0, 20);
    const bool running = app.running();
    keys(bit(KeyRun), 50); keys(0, 100);
    CHECK(app.running() != running && app.mode() == TrigMode::Auto);
}
// X1/X10 со стрелкой вверх запоминает опорную кривую заново, вниз убирает.
static void probeKeyTakesReference() {
    const auto bit = [](Key k) { return uint16_t(1u << (k - 1)); };
    App& app = freshApp("sine");
    const auto chord = [&](Key k) {
        sim::keysDown = bit(KeyProbe); runFor(app, 50);
        sim::keysDown = uint16_t(bit(KeyProbe) | bit(k)); runFor(app, 700);
        sim::keysDown = 0; runFor(app, 150);
        CHECK(!app.x10() && !app.menu().open());
    };
    const auto on = [&] { return app.reference().on; };
    runFor(app, 300);
    CHECK(!on());
    chord(KeyDown);
    CHECK(!on());
    chord(KeyUp);
    CHECK(on() && app.popup() && !std::strcmp(app.popup()->caption, "Reference"));
    const int tb = app.timebase();
    app.press(KeyRight);
    runFor(app, 300);
    CHECK(app.reference().tb == tb);
    chord(KeyUp);
    CHECK(on() && app.reference().tb == tb + 1);
    // Влево и вправо: что хранить в точке. Развёртку и кривую не трогает, держать можно сколько угодно.
    for (const Acquire a : {Acquire::Normal, Acquire::Peak, Acquire::Hd, Acquire::Auto}) {
        chord(KeyRight);
        CHECK(app.settings().acquire == a);
        const Popup* p = app.popup();
        CHECK(!p || (!std::strcmp(p->caption, "Acquire") && p->x >= kFieldX && p->x + p->w <= kFieldX + kWaveW));
    }
    chord(KeyLeft);
    CHECK(app.settings().acquire == Acquire::Hd);
    chord(KeyRight);
    CHECK(on() && app.timebase() == tb + 1 && app.settings().acquire == Acquire::Auto);
    chord(KeyDown);
    CHECK(!on());
    sim::keysDown = bit(KeyProbe); runFor(app, 50); sim::keysDown = 0; runFor(app, 150);
    CHECK(app.x10());
    sim::keysDown = bit(KeyProbe); runFor(app, 1000);
    CHECK(app.popup() && app.popup()->small && !app.menu().open());
    sim::keysDown = 0; runFor(app, 150);
    CHECK(app.menu().page == MenuPage::Save);
}
// Прерванное AUTO возвращает всё, как было, и только потом срабатывает сама кнопка.
static void cancelledAutoRestores() {
    for (int ms : {5, 50, 150, 300}) for (const Key k : {KeyUp, KeyRun, KeyTrig}) {
        App& app = freshApp("sine");
        app.press(KeyOk); app.press(KeyOk);
        app.press(KeyRight); app.press(KeyUp);             // Fall и свой уровень
        app.press(KeyOk);
        app.press(KeyTrig);
        runFor(app, 300);
        const int tb = app.timebase(), range = app.range();
        const int64_t level = app.levelUv();
        app.press(KeyAuto);
        runFor(app, ms);
        app.press(k);
        CHECK(app.settings().type == TrigType::Fall && app.timebase() == tb && app.range() == range + (k == KeyUp) && app.levelUv() == level);
        CHECK(app.mode() == (k == KeyTrig ? TrigMode::Single : TrigMode::Normal));
        runFor(app, 1500);
        CHECK(app.running() == (k == KeyUp) && app.measurement().valid);
    }
}
// Крестовина уже в режиме зажатой кнопки: стрелки крутят его тонкие настройки.
static void heldKeyFineTunes() {
    const auto bit = [](Key k) { return uint16_t(1u << (k - 1)); };
    App& app = freshApp("sine");
    const auto chord = [&](Key with, Key k, double ms = 50) {
        sim::keysDown = bit(with); runFor(app, 50);
        sim::keysDown = uint16_t(bit(with) | bit(k)); runFor(app, ms);
        sim::keysDown = bit(with); runFor(app, 50);
        sim::keysDown = 0; runFor(app, 150);
    };
    const Settings& set = app.settings();
    runFor(app, 300);
    const int tb = app.timebase(), range = app.range();
    const auto titled = [&](const char* s) { return app.popup() && !std::strcmp(app.popup()->caption, s); };

    CHECK(app.focus() == Focus::Scale);                    // AUTO в масштабе: вид луча и линия
    chord(KeyAuto, KeyUp);
    CHECK(set.curve == Curve::Lines && titled("Curve"));
    chord(KeyAuto, KeyDown); chord(KeyAuto, KeyDown);
    CHECK(set.curve == Curve::Dots);
    chord(KeyAuto, KeyUp);
    chord(KeyAuto, KeyRight, 1500);                        // держали долго, а шаг один
    CHECK(set.phosphor && !set.afterglow && titled("Trace"));
    chord(KeyAuto, KeyLeft); chord(KeyAuto, KeyLeft);
    CHECK(!set.phosphor && set.average == 3);
    chord(KeyAuto, KeyRight);
    CHECK(set.average == 0 && app.timebase() == tb && app.range() == range);   // и автонастройка не запускалась

    app.press(KeyOk);                                      // положение: по клеткам
    const auto zero = [&] { return kWaveH / 2 - app.scene().groundY; };
    for (int i = 0; i < 7; ++i) app.press(KeyDown);
    chord(KeyHalf, KeyUp);
    CHECK(zero() == 0);                                    // сначала до ближайшей линии сетки
    chord(KeyHalf, KeyUp);
    CHECK(zero() == kDivY);
    chord(KeyHalf, KeyDown); chord(KeyHalf, KeyDown);
    CHECK(zero() == -kDivY);
    app.press(KeyRight);
    chord(KeyHalf, KeyLeft);
    CHECK(app.trigX() == kWaveW / 2);
    chord(KeyHalf, KeyLeft);
    CHECK(app.trigX() == kWaveW / 2 - kDivX);
    chord(KeyAuto, KeyRight);                              // AUTO не в своём режиме: просто развёртка
    CHECK(app.timebase() == tb + 1 && app.focus() == Focus::Position && set.average == 0);
    chord(KeyAuto, KeyLeft); chord(KeyAuto, KeyUp);
    CHECK(app.timebase() == tb && app.range() == range + 1);
    for (int i = 0; i < 4; ++i) chord(KeyAuto, KeyLeft);   // на 1 мс/дел запись чуть длиннее экрана, листать нечего
    runFor(app, 300);
    app.press(KeyRun);
    runFor(app, 700);
    const int at = app.trigX();
    chord(KeyHalf, KeyLeft);                               // после STOP экран за экраном, к концу записи: там её больше
    CHECK(app.trigX() == at - kWaveW);
    chord(KeyHalf, KeyRight);
    CHECK(app.trigX() == at);
    app.press(KeyRun);

    app.press(KeyOk);                                      // уровень: тонкие настройки триггера
    CHECK(app.focus() == Focus::Level);
    const int64_t level = app.levelUv();
    chord(KeyTrig, KeyRight);
    CHECK(set.holdoff == 1 && set.type == TrigType::Rise && titled("Holdoff"));
    chord(KeyTrig, KeyUp); chord(KeyTrig, KeyUp);
    CHECK(set.noise == 2 && titled("Noise rej."));         // у края не перескакивает
    while (set.holdoff) chord(KeyTrig, KeyLeft);
    setItem(app, MenuPage::Display, MenuItem::Trace, 5);
    CHECK(set.average > 0);
    runFor(app, 1500);
    const int frames = app.averaged();
    chord(KeyTrig, KeyLeft, 700);
    CHECK(frames > 3 && app.averaged() >= frames);         // Holdoff уже Off: усреднение не начинается заново
    setItem(app, MenuPage::Display, MenuItem::Trace, -5);
    chord(KeyTrig, KeyRight);
    for (int i = 0; i < 3; ++i) app.press(KeyRight);
    CHECK(set.type == TrigType::PulseHigh);
    const int width = widthIndex(set.widthNs);
    chord(KeyTrig, KeyLeft);
    CHECK(set.widthNs > kWidths[width] && set.holdoff == 1 && app.popup() && !*app.popup()->caption);   // ширина со значком понятна и без названия
    chord(KeyTrig, KeyUp); chord(KeyTrig, KeyUp);
    CHECK(set.cond == WidthCond::Longer);
    chord(KeyTrig, KeyDown);
    CHECK(set.cond == WidthCond::Shorter && app.levelUv() == level && app.mode() == TrigMode::Auto);

    // Каждое значение второго слоя входит в экран на обоих языках, и на плашке, и в крупном окне.
    app.press(KeyOk);
    const auto fits = [&] { const Popup* p = app.popup(); return !p || (p->x >= kFieldX && p->x + p->w <= kFieldX + kWaveW); };
    for (int kind = 0; kind < 4; ++kind) {
        if (kind == 2) setItem(app, MenuPage::Display, MenuItem::Popup, 1);
        CHECK(set.popup == (kind < 2 ? PopupSize::Small : PopupSize::Large));
        for (int i = 0; i < 6; ++i) { chord(KeyAuto, KeyRight); CHECK(fits()); chord(KeyAuto, KeyUp); CHECK(fits()); }
        app.press(KeyOk); app.press(KeyOk);
        CHECK(app.focus() == Focus::Level);
        for (int i = 0; i < 5; ++i) {
            for (int n = 0; n < kWidthCount; ++n) { chord(KeyTrig, n < kWidthCount / 2 ? KeyLeft : KeyRight); CHECK(fits()); }
            for (const Key k : {KeyUp, KeyUp, KeyDown, KeyDown}) { chord(KeyTrig, k); CHECK(fits()); }
            app.press(KeyRight);
        }
        app.press(KeyOk);
        for (int f = 0; f < 3; ++f, app.press(KeyOk)) for (const Key k : {KeyAuto, KeyHalf, KeyTrig, KeyProbe}) {   // и каждая плашка
            sim::keysDown = bit(k); runFor(app, 400);
            CHECK(app.popup() && app.popup()->small && fits());
            runFor(app, 600);
            CHECK(app.popup() && app.popup()->small && fits());
            sim::keysDown = uint16_t(bit(k) | bit(KeyOk)); runFor(app, 50);
            sim::keysDown = 0; runFor(app, 150);
        }
        setItem(app, MenuPage::System, MenuItem::Language, 1);
    }
    CHECK(!gRussian);
}
// Короткое AUTO не трогает сдвиг нуля и точку срабатывания, долгое ставит их в центр.
static void autoKeepsTheOffset() {
    static double base, volts;
    for (double v : {0.2, 2.5, 8.0, 12.0}) for (double b : {-1.0, -0.5, 0.0}) for (int px : {-90, -50, 0, 50, 90}) for (int spoiled = 0; spoiled < (v < 5 ? 2 : 1); ++spoiled) {
        App& app = freshApp(nullptr, true, 8, 8);
        base = b; volts = v;
        sim::setSignal([](double t) { return volts * (base + (std::fmod(t * 1000.123 + 0.3, 1.0) < 0.5)); });
        // У самого края места на 10 пикселей: неподстроенный ноль туда не поместится, а шум обязан.
        if (spoiled) { sim::noiseCodes = 2; if (std::abs(px) <= 50) for (int i = 0; i < 5; ++i) sim::gainOffset[i] = i % 2 ? 6 : -6; }
        app.press(KeyOk);
        for (int i = 0; i < std::abs(px); ++i) app.press(px > 0 ? KeyUp : KeyDown);
        for (int i = 0; i < 20; ++i) app.press(KeyLeft);
        runFor(app, 300);
        const int x = app.trigX(), ground = app.scene().groundY;
        app.press(KeyAuto);
        runFor(app, 1500);
        const int before = failures;
        CHECK(app.scene().groundY == ground && ground == kWaveH / 2 - px && app.trigX() == x && x == kWaveW / 2 - 40);
        const Measurement& m = app.measurement();
        const double divs = double(m.max - m.min) * kUvPerCode[kRanges[app.range()].gain] / kRanges[app.range()].uvPerDiv;
        const bool fits = std::abs(px) <= 50 || (px < 0 && b == 0) || (px > 0 && b == -1);   // есть ли место с той стороны, где сигнал
        // Сколько вольт сигнала видно на ступени: мешает и край экрана, и край АЦП.
        const auto seen = [&](int i) {
            const double code = kUvPerCode[kRanges[i].gain] / 1e6, pixel = kRanges[i].uvPerDiv / 25e6;
            const double zero = std::clamp(128 + px * pixel / code, 8.0, 247.0);
            return std::min({v * (1 + b), (100 - px) * pixel, (255 - zero) * code}) + std::min({-v * b, (100 + px) * pixel, zero * code});
        };
        double most = 0;
        for (int i = 0; i < kRangeCount; ++i) most = std::max(most, seen(i));
        CHECK(seen(app.range()) >= 0.9 * most);
        if (fits && v < 5) {
            CHECK(m.periodic && m.min > 0 && m.max < 255 && divs > 0.6);
            CHECK(seen(app.range()) > 0.999 * v);          // весь сигнал на экране
        }
        if (most > 0.7 * v && (std::abs(px) <= 50 || v > 5)) CHECK(m.periodic && kTimebaseNs[app.timebase()] < 1'000'000);   // и развёртка найдена
        if (failures != before)
            std::printf("  %.1f V from %.1f, zero %d, spoiled %d: %.1f div, %d uV/div, codes %d..%d\n", v, b * v, px, spoiled, divs, kRanges[app.range()].uvPerDiv, m.min, m.max);
        app.longPress(KeyAuto);
        runFor(app, 1500);
        CHECK(app.scene().groundY == kWaveH / 2 && app.trigX() == kWaveW / 2 && app.measurement().periodic);
    }
    App& app = freshApp("sine");
    const auto hold = [&](double ms) { sim::keysDown = uint16_t(1u << (KeyAuto - 1)); runFor(app, ms); sim::keysDown = 0; runFor(app, 1500); };
    app.press(KeyOk);
    for (int i = 0; i < 30; ++i) app.press(KeyUp);
    hold(50);
    CHECK(app.scene().groundY == kWaveH / 2 - 30);
    hold(700);
    CHECK(app.scene().groundY == kWaveH / 2);
}
static void shortPressIsNeverMissed() {
    // Касание 40 мс в любой момент расчёта и рисования самых длинных записей.
    for (int tb : {5, 10, 11, 12}) {
        App& app = freshApp("sine");
        while (app.timebase() > tb) app.press(KeyLeft);
        while (app.timebase() < tb) app.press(KeyRight);
        runFor(app, 300);
        for (int i = 0; i < 40; ++i) {
            const bool open = app.menu().open();
            sim::keysDown = 1u << (KeyMenu - 1); runFor(app, 40);
            sim::keysDown = 0; runFor(app, 40 + i % 7 * 3.1);
            CHECK(app.menu().open() != open);
        }
    }
}
static void stoppedRecordCanBeBrowsed() {
    for (int tb : {0, 6, 11, 17}) {                        // быстрый захват, поток и лента
        App& app = freshApp("sine");
        while (app.timebase() > tb) app.press(KeyLeft);
        while (app.timebase() < tb) app.press(KeyRight);
        runFor(app, 1500);
        app.press(KeyRun);
        runFor(app, 400);
        CHECK(!app.running() && app.inMemory());
        const uint64_t first = app.shown().first;
        app.press(KeyOk);
        for (int i = 0; i < 3000; ++i) app.press(KeyLeft, true);
        CHECK(filled(app) >= kWaveW / 2 - 2);              // край записи не дальше середины
        for (int i = 0; i < 6000; ++i) app.press(KeyRight, true);
        CHECK(filled(app) >= kWaveW / 2 - 2);
        app.press(KeyOk); app.press(KeyOk);
        for (int i = 0; i < 20; ++i) app.press(KeyLeft);
        for (int i = 0; i < 20; ++i) app.press(KeyRight);
        CHECK(filled(app) >= kWaveW / 6);                  // отдалили до предела, запись видна
        CHECK(app.shown().first == first);
        app.press(KeyRun);
        CHECK(app.running());
    }
}
static void stopNeverHangs() {
    App& app = freshApp("dc");
    app.press(KeyTrig);                                    // Normal, триггера не будет
    runFor(app, 300);
    app.press(KeyRun);
    runFor(app, 600);
    CHECK(!app.running());
    app.press(KeyRun);
    runFor(app, 50);
    app.press(KeyRun); app.press(KeyRun);                  // второе нажатие останавливает сразу
    CHECK(!app.running());
}
static void singleKeepsTheEvent() {
    App& app = freshApp("glitch");
    app.press(KeyHalf);
    app.press(KeyOk); app.press(KeyOk);
    for (int i = 0; i < 20; ++i) app.press(KeyUp);         // уровень 1 В
    app.press(KeyTrig); app.press(KeyTrig);
    runFor(app, 1000);
    CHECK(!app.running() && app.inMemory() && app.shown().triggered);
    CHECK(app.measurement().max > 160);
    const Record r = app.shown();
    runFor(app, 1000);
    CHECK(app.shown().first == r.first && app.acquisition().stats().records >= 1);
    app.press(KeyRun);
    CHECK(app.running() && app.mode() == TrigMode::Single);
}
static void voltsAreRight() {
    App& app = freshApp("dc");
    for (int range = app.range(); range < 6; ++range) {
        runFor(app, 300);
        if (kRanges[app.range()].uvPerDiv >= 500'000) {
            const double uv = double(app.toUv(int(app.measurement().meanQ8)));
            CHECK(std::fabs(uv - 1e6) < kUvPerCode[kRanges[app.range()].gain]);
            app.press(KeyProbe);
            const int g = kRanges[app.range()].gain;
            const double ratio = double(kUvPerCodeX10[g]) / kUvPerCode[g];
            CHECK(ratio == 23);                               // измерено на приборе: одно на всех ступенях и не 10
            CHECK(std::fabs(double(app.toUv(int(app.measurement().meanQ8))) - uv * ratio) < 30);   // отброшенный микровольт × 24
            runFor(app, 300);                                 // и на новых записях то же
            CHECK(std::fabs(double(app.toUv(int(app.measurement().meanQ8))) - 1e6 * ratio) < kUvPerCodeX10[g]);
            app.press(KeyProbe);
            runFor(app, 300);
        }
        app.press(KeyUp);
    }
}
static void probeKeepsTrigger() {
    App& app = freshApp("sine");
    runFor(app, 300);
    app.press(KeyHalf);
    const int64_t level = app.levelUv();
    for (bool stopped : {false, true}) {
        if (stopped) { app.press(KeyRun); runFor(app, 500); CHECK(!app.running()); }
        const int g = kRanges[app.range()].gain;
        const double ratio = double(kUvPerCodeX10[g]) / kUvPerCode[g];
        const int64_t top = app.toUv(200 * 256);
        app.press(KeyProbe);
        CHECK(std::fabs(double(app.levelUv()) - double(level) * ratio) < 2);
        CHECK(std::fabs(double(app.toUv(200 * 256)) - double(top) * ratio) < 200);
        runFor(app, 500);
        if (!stopped) CHECK(app.acquisition().record().triggered);
        app.press(KeyProbe);
        CHECK(std::llabs(app.levelUv() - level) <= 2);
        runFor(app, 300);
    }
}
// Одиночный импульс в случайный момент. Сколько из них поймал Single и что при этом обещал экран.
static void setItem(App& app, MenuPage page, MenuItem item, int value);
struct Odds { int tb; bool cpu20; uint32_t live; bool fast; int shots; bool normal = false; uint32_t minPeriod = 12; };
static void singleOdds(const Odds& o, double& caught, double& shown) {
    static double at;
    int got = 0, sum = 0;
    for (int n = 0; n < o.shots; ++n) {
        App& app = withoutPopup(freshApp(nullptr, o.cpu20, o.live, o.minPeriod));
        at = 1e9;
        if (o.fast) setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        sim::setSignal([](double t) { return t >= at && t < at + 2e-6 ? 3.0 : 0.0; });
        while (app.timebase() > o.tb) app.press(KeyLeft);
        while (app.timebase() < o.tb) app.press(KeyRight);
        while (app.levelUv() < 1'000'000) { app.press(KeyOk); app.press(KeyOk); for (int i = 0; i < 40 && app.levelUv() < 1'000'000; ++i) app.press(KeyUp); }
        app.press(KeyTrig);                                     // Auto -> Normal
        if (!o.normal) app.press(KeyTrig);                      // -> Single
        runFor(app, 400);                                       // экран после настройки уже дорисован, иначе событие пришлось бы на рисование
        CHECK(app.running());
        const uint32_t before = app.acquisition().stats().records;
        sum += app.watchShown();
        at = double(hal::now()) / hal::kCpuHz + 1e-3 + n * 37.3e-6;
        runFor(app, 15);
        const bool hit = o.normal ? app.acquisition().stats().records > before : !app.running();
        got += hit;
        if (hit) {                                              // событие в записи и на своём месте
            const Record& r = app.acquisition().record();
            CHECK(r.triggered && !r.lost && app.measurement().max > 170);
        }
    }
    caught = 100.0 * got / o.shots;
    shown = double(sum) / o.shots;
    std::printf("  %s %s, %d us/div, 20M %d, live %u: caught %.0f%%, shown %.0f%%\n", o.normal ? "normal" : "single",
                o.fast ? "20M on" : "20M off", int(kTimebaseNs[o.tb] / 1000), int(o.cpu20), o.live, caught, shown);
}
static void missesAreHonest() {
    for (const Odds& o : {Odds{3, true, 12, true, 150}, Odds{6, true, 12, true, 150}, Odds{3, true, 0, false, 150}}) {
        double caught, shown;
        singleOdds(o, caught, shown);
        CHECK(shown > 5 && shown < 90 && std::fabs(caught - shown) < 13);
    }
}
static void allOf(std::initializer_list<Odds> list) {
    for (const Odds& o : list) {
        double caught, shown;
        singleOdds(o, caught, shown);
        CHECK(caught == 100 && shown == 100);
    }
}
static void singleCatchesAll() {
    allOf({{0, true, 12, false, 40}, {2, true, 12, false, 40}, {3, true, 12, false, 40}, {4, true, 12, false, 40}, {5, true, 12, false, 40}, {6, true, 12, false, 40}, {7, true, 12, false, 40},
           {8, true, 12, false, 40}, {9, true, 12, false, 40}, {10, true, 12, false, 40},
           {8, true, 12, true, 40}, {9, true, 12, true, 40}});     // от 50 мкс/дел настройка 20M ничего не портит
}
static void fallbacksCatchAll() {                               // поиск успевает только на 5 млн или только с упаковкой
    allOf({{5, true, 24, false, 30}, {8, true, 24, false, 30}, {6, true, 0, false, 30}, {9, true, 0, false, 30},
           {5, true, 12, false, 30, true}, {8, true, 12, false, 30, true}, {10, true, 12, false, 30, true}});
}
static void fifteenCatchesAll() {
    allOf({{0, true, 8, false, 30, false, 8}, {3, true, 8, false, 30, false, 8}, {6, true, 8, false, 30, false, 8},
           {7, true, 8, false, 30, false, 8}, {8, true, 8, false, 30, false, 8}, {9, true, 8, false, 30, false, 8},
           {3, true, 8, false, 30, true, 8}, {7, true, 8, false, 30, true, 8}, {5, true, 12, false, 30, false, 8}});
}
// Где прибор берёт 15 млн/с, а где остаётся на 10: поиск по ширине и плата, на которой поиск не успевает.
static void fifteenWhereItFits() {
    const auto period = [](int tb, uint32_t minPeriod, uint32_t live, bool normal, int type, bool phosphor = false) {
        App& app = freshApp("square", true, live, minPeriod);
        runFor(app, 200);
        app.press(KeyHalf);                                     // уровень в середину сигнала
        while (app.timebase() > tb) app.press(KeyLeft);
        while (app.timebase() < tb) app.press(KeyRight);
        if (type) {                                             // импульсы по 15 мкс, ловим короче 20
            setItem(app, MenuPage::Trigger, MenuItem::Type, type);
            setItem(app, MenuPage::Trigger, MenuItem::Width, 1);
        }
        if (phosphor) setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        if (normal) app.press(KeyTrig);
        runFor(app, 400);
        const Record& r = app.acquisition().record();
        CHECK(r.length && !r.lost);
        return r.basePeriod;
    };
    const int pulse = int(TrigType::PulseHigh);
    for (int tb : {3, 6, 7}) CHECK(period(tb, 8, 8, true, 0) == 8);
    CHECK(period(8, 8, 8, true, 0) == 12);                      // 100 мкс/дел: на 15 млн экран не влез бы в память
    CHECK(period(7, 8, 8, false, 0) == 8);
    CHECK(period(6, 8, 8, false, 0) == 8);                      // без настройки 20MSa/s Auto тоже на 15
    CHECK(period(6, 8, 8, false, 0, true) == 8);                // а с люминофором 20 мкс/дел на 20 не помещается
    for (bool normal : {false, true}) {                         // на 50 карта помещается только с выборкой 6 млн/с, на 100 никак
        CHECK(period(7, 8, 8, normal, 0, true) == 20);
        CHECK(period(8, 8, 8, normal, 0, true) == 12);
    }
    for (int tb : {3, 7}) CHECK(period(tb, 8, 8, true, pulse) == 12);
    CHECK(period(7, 8, 8, false, pulse) == 12);
    CHECK(period(6, 8, 8, false, pulse) == 12);
    CHECK(period(5, 8, 12, true, 0) == 12);                     // DMA успевает, а поиск нет
    CHECK(period(7, 8, 12, false, 0) == 8);
    CHECK(period(0, 8, 24, true, 0) == 12 && period(3, 8, 0, true, 0) == 12);   // поиск не успевает и на 10: пропуски, но не на 15
    for (int tb : {3, 7}) CHECK(period(tb, 12, 12, true, 0) == 12);   // проверка не прошла: всё как раньше
}
// Частый сигнал: разбор каждого фронта дороже времени между выборками. Захват всё равно не должен начинаться заново без конца.
static void busySignalIsCaptured() {
    for (uint32_t find : {21u, 38u}) for (uint32_t period : {8u, 12u}) for (bool right : {false, true})
        for (TrigType type : {TrigType::Rise, TrigType::Fall, TrigType::Both}) {
            sim::reset();
            sim::setSignal([](double t) { return std::fmod(t * 5e5, 1.0) < 0.3 ? 2.5 : 0.0; });
            const uint32_t points = 60'000 / period;            // экран на 50 мкс/дел
            CaptureConfig c;
            c.period = period; c.live = true; c.mode = TrigMode::Normal;
            c.pre = right ? points - 25 : points / 2;
            c.post = points - c.pre;
            c.trigger.level = 135; c.trigger.type = type;
            Acquisition a;
            a.setScanCost(find * 2);                            // на поиск идёт половина
            a.start(c);
            int records = 0;
            for (const uint64_t end = hal::now() + 120'000ull * 20; hal::now() < end;)
                if (a.poll() == Acquisition::State::Done) {
                    const Record& r = a.record();
                    CHECK(r.triggered && !r.lost && r.trigQ16 >> 16 >= int64_t(c.pre) - 1);
                    ++records;
                    a.start(c);
                }
            CHECK(records > 20 && !a.stats().lateStops && !a.stats().scanGaps);
        }
}
static void autoHoldoffStillTriggers() {
    // Удержание длиннее срока показа: ждать замену раннему событию нельзя, она не успеет никогда.
    for (int holdoff : {8, 10, 12}) {                           // 20, 100 и 500 мс
        App& app = freshApp(nullptr, true, 8, 8);
        sim::setSignal([](double t) { return 2 * std::sin(6.283185307 * 10'000 * t); });
        toTimebase(app, 10);
        setItem(app, MenuPage::Trigger, MenuItem::Holdoff, holdoff);
        uint32_t seen = app.acquisition().stats().records;
        int good = 0;
        for (const uint64_t end = hal::now() + 120'000ull * 3000; hal::now() < end;) {
            app.tick();
            if (app.acquisition().stats().records == seen) continue;
            seen = app.acquisition().stats().records;
            good += app.acquisition().record().triggered;
        }
        CHECK(good >= (holdoff == 12 ? 4 : 20));
    }
}
static void autoNeverFreezes() {
    // Поиск отстаёт от выборки. Auto всё равно обязан показывать сигнал.
    static App app;
    for (int tb : {7, 8, 9}) {
        sim::reset();
        sim::setSignal([](double t) { return std::fmod(t * 5e5, 1.0) < 0.3 ? 2.5 : 0.0; });
        app = App();
        app.begin(8, 40, 48, true, 8);
        toTimebase(app, tb);
        setItem(app, MenuPage::Trigger, MenuItem::Type, int(TrigType::PulseHigh));
        setItem(app, MenuPage::Trigger, MenuItem::Condition, 1);     // длиннее 10 мкс: таких импульсов нет
        runFor(app, 200);
        const uint32_t before = app.acquisition().stats().records;
        runFor(app, 1000);
        CHECK(app.acquisition().stats().records >= before + 5);
    }
    for (bool event : {false, true}) {                          // то же для захвата без пауз и обычного фронта
        sim::reset();
        if (event) sim::setSignal([](double t) { return std::sin(6.283185307 * 20'000 * t) * 5; });
        else sim::setSignal([](double) { return 0.0; });
        CaptureConfig c;
        c.period = 8; c.live = true; c.pre = c.post = 400; c.pretrigger = 30; c.trigger.level = event ? 128 : 200;
        Acquisition a;
        a.setScanCost(40);
        for (int i = 0; i < 5; ++i) { a.start(c); CHECK(capture(a, 200)); CHECK(a.record().triggered == event); }
    }
}
// На 20 млн/с кольцо снимается куском. Редкое событие берут, где бы оно ни было, и ничего вокруг не выбрасывают.
static void rareEventKeepsItsRecord() {
    static double from, where;
    for (TrigMode mode : {TrigMode::Single, TrigMode::Normal}) for (double at : {874.0, 2754.0, 6500.0}) {
        sim::reset();
        sim::noiseCodes = 0;
        from = double(hal::now()) / hal::kCpuHz;
        where = at;
        sim::setSignal([](double t) { const double s = (t - from) * 20e6; return s > where && s < where + 50 ? 30.0 : -30.0; });
        CaptureConfig c;
        c.period = hal::kCpuPeriod; c.ring = hal::kCpuRing; c.pre = c.post = 504; c.pretrigger = 30; c.mode = mode;
        Acquisition a;
        a.start(c);
        CHECK(capture(a, 50));
        const Record& r = a.record();
        // Normal, а событие и так на месте: запись обычной постоянной глубины.
        const bool placed = mode == TrigMode::Normal && at == 2754;
        CHECK(r.triggered && r.length == (placed ? hal::kCpuRing * 3 / 4 : hal::kCpuRing - Acquisition::kWarmup));
        CHECK(std::fabs(double(r.first) + double(r.trigQ16) / 65536 - at) < 100);
    }
}
static void normalOddsAreKept() {                               // второй просмотр кольца не должен съедать время ожидания
    for (int tb : {3, 6}) {                                     // Normal ждёт не хуже, чем Single, у которого просмотр один
        double caught, single, normal;
        singleOdds({tb, true, 12, true, 60}, caught, single);
        singleOdds({tb, true, 12, true, 60, true}, caught, normal);
        CHECK(std::fabs(normal - single) < 2);
        CHECK(caught > 5);                                      // обещанная доля ничего не значит, если не поймано ни одного
    }
}
static void earlyEventFillsTheScreen() {
    // Люминофор на 20 мкс/дел: экран занимает почти всё кольцо, отложенное событие осталось бы без правого края.
    static double from, where;
    for (int percent : {30, 50, 90}) for (int at = 1500; at < 1700; at += 15) {
        sim::reset();
        sim::noiseCodes = 0;
        from = double(hal::now()) / hal::kCpuHz;
        where = at;
        sim::setSignal([](double t) { const double s = (t - from) * 15e6; return s > where && s < where + 50 ? 30.0 : -30.0; });
        CaptureConfig c;
        c.period = 8; c.live = true; c.ring = hal::kSmallRing; c.pre = c.post = 1504; c.pretrigger = percent; c.mode = TrigMode::Normal;
        Acquisition a;
        a.setScanCost(12);
        a.start(c);
        if (!capture(a, 5)) { CHECK(at < 1590); continue; }      // раньше экрана перед событием не поместился бы
        const Record& r = a.record();
        const int64_t trig = r.trigQ16 >> 16;
        CHECK(r.triggered && trig >= 1500 && int64_t(r.length) - trig >= 1503);
    }
}
static bool says(App& app, const char* word);
// Поиск не успевает за выборкой: 100% обещать нельзя, а записи должны остаться целыми.
static void slowSearchIsAdmitted() {
    static App app;
    sim::reset();
    sim::setSignal([](double) { return 0.0; });
    app = App();
    app.begin(12, 32, 48, true, 12);
    while (app.timebase() > 5) app.press(KeyLeft);
    app.press(KeyOk); app.press(KeyOk);
    for (int i = 0; i < 20; ++i) app.press(KeyUp);
    withoutPopup(app);
    app.press(KeyTrig); app.press(KeyTrig);
    runFor(app, 300);
    CHECK(app.running() && app.watchShown() > 40 && app.watchShown() < 100);
    char eye[8];
    std::snprintf(eye, sizeof eye, "\x08\x09 %d%%", app.watchShown());
    CHECK(says(app, eye));                                      // глаз и доля
    CHECK(app.acquisition().stats().scanGaps > 0);

    // Доля упала посреди тихого ожидания: глаз появляется сам, без события и нажатия, и сам уходит.
    App& quiet = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double) { return 0.0; });
    levelTo(quiet, 1'600'000);
    toTimebase(quiet, 6);
    quiet.press(KeyTrig);
    const auto drawn = [&] { return says(quiet, "%") && says(quiet, "\x08") && !quiet.drawing(); };
    for (int n = 0; n < 2; ++n) {
        runFor(quiet, 6000);
        CHECK(quiet.watchShown() == 100 && !drawn());
        sim::slower = 3;
        runFor(quiet, 6000);
        CHECK(quiet.watchShown() < 100 && drawn());
        sim::slower = 1;
    }
}
static void cpuCaptureMeasures() {
    App& app = freshApp("sine1m", true);
    setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
    app.press(KeyAuto);
    runFor(app, 3000);
    CHECK(app.acquisition().record().basePeriod == hal::kCpuPeriod);
    CHECK(app.acquisition().record().triggered);
    CHECK(app.measurement().periodic && std::fabs(double(app.measurement().freqMilliHz) / 1e9 - 1) < 0.01);
    CHECK(app.watchShown() == -1);                              // в Auto надписи нет
}
static void toSystem(App& app, MenuItem item);
static void zeroAdjust() {
    auto start = [](App& app) {
        toSystem(app, MenuItem::Zero);
        app.press(KeyOk);
        runFor(app, 4000);
    };
    const double extra[5] = {0, -4, 3, 7, -9};
    App& app = freshApp(nullptr);
    sim::setSignal([](double) { return 0.0; });
    sim::dacOffset = 1180; sim::dacScale = 5600;          // сток мерил другой прибор
    sim::offsetCodes = 6;
    std::copy(extra, extra + 5, sim::gainOffset);
    start(app);
    const Calibration done = app.calibration();
    // Сдвиг входа поглощает характеристика ЦАП: 6 кодов это 34 его шага.
    CHECK(std::abs(int(done.scale) - 5600) < 40 && std::abs(int(done.offset) - (1180 - 34)) < 8);
    for (int g = 0; g < 5; ++g) CHECK(std::fabs(done.trim[g] - extra[g]) <= 1);
    CHECK(std::llabs(app.toUv(int(app.measurement().meanQ8))) < 30'000);
    CHECK(app.levelUv() == 0 && app.running() && sim::calWrites == 1);
    app = App();                                          // выключили и включили
    app.begin(12, 18, 48);
    const Calibration back = app.calibration();
    CHECK(back.line && back.offset == done.offset && back.scale == done.scale);
    CHECK(std::equal(done.trim, done.trim + 5, back.trim));
    CHECK(back.stockOffset == 1310 && back.stockScale == 5000);
    App& bad = freshApp("sine");                           // сигнал на входе: отказ, во флеш ничего
    sim::offsetCodes = 6;
    start(bad);
    for (int g = 0; g < 5; ++g) CHECK(bad.zeroTrim(g) == 0);
    CHECK(sim::calWrites == 0 && bad.calibration().offset == 1310);
    App& dc = freshApp("dc");                              // постоянное напряжение за ноль не принимаем
    start(dc);
    CHECK(sim::calWrites == 0 && dc.calibration().offset == 1310);
    App& late = freshApp(nullptr);                         // долгое нажатие тоже прерывает
    sim::setSignal([](double) { return 0.0; });
    late.press(KeyMenu);
    for (int i = 0; i < 3; ++i) late.press(KeyDown);
    late.press(KeyOk); late.press(KeyOk);
    runFor(late, 300);
    late.longPress(KeyOk);
    runFor(late, 3000);
    CHECK(sim::calWrites == 0 && late.calibration().scale == 5000);
    App& off = freshApp(nullptr);                          // прервали кнопкой: всё по-старому
    sim::setSignal([](double) { return 0.0; });
    off.press(KeyMenu);
    for (int i = 0; i < 3; ++i) off.press(KeyDown);
    off.press(KeyOk); off.press(KeyOk);
    runFor(off, 300);
    off.press(KeyTrig); off.press(KeyTrig); off.press(KeyTrig);
    runFor(off, 500);
    CHECK(sim::calWrites == 0 && std::llabs(off.toUv(int(off.measurement().meanQ8))) < 30'000);
}
static void setItem(App& app, MenuPage page, MenuItem item, int times);
static void toTimebase(App& app, int tb);
static void voltsAdjust() {
    // Ступень усиливает на 4% сильнее расчётного: подстраиваем, пока среднее не станет 1 В.
    App& app = freshApp("dc");
    const int g = kRanges[app.range()].gain;
    sim::gainError[g] = 1.04;
    auto mean = [&] { runFor(app, 700); return double(app.toUv(int(app.measurement().meanQ8))) / 1e6; };
    CHECK(mean() > 1.02);
    toSystem(app, MenuItem::Volts);
    for (int i = 0; i < 38; ++i) app.press(KeyLeft);
    runFor(app, 300);
    CHECK(sim::calWrites == 0);                            // пока подстраиваем, флеш не трогаем
    app.press(KeyMenu); app.press(KeyMenu);
    CHECK(std::fabs(mean() - 1) < 0.02);
    CHECK(sim::calWrites == 1 && app.running());
    app = App();
    app.begin(12, 18, 48);
    CHECK(app.calibration().volts[g] == -38 && std::fabs(mean() - 1) < 0.02);
    CHECK(app.calibration().offset == 1310 && app.calibration().scale == 5000);
}
// Выключить и включить, данные во флеш остаются.
static App& reboot(App& app) {
    app = App();
    app.begin(12, 18, 48, false, 12);
    return app;
}
static void settingsSurvive() {
    App& app = freshApp("square", false, 12);
    runFor(app, 5000);
    CHECK(sim::setPrograms == 0);                          // ничего не меняли, ничего и не пишем
    toTimebase(app, 6);
    app.press(KeyUp); app.press(KeyProbe); app.press(KeyCoupling);
    app.press(KeyOk); app.press(KeyUp); app.press(KeyLeft); app.press(KeyOk); app.press(KeyDown);
    setItem(app, MenuPage::Display, MenuItem::Theme, 1);
    setItem(app, MenuPage::Trigger, MenuItem::Width, 2);
    setItem(app, MenuPage::Trigger, MenuItem::Pretrigger, 4);
    setItem(app, MenuPage::Display, MenuItem::Popup, 2);
    setItem(app, MenuPage::Display, MenuItem::Info, 1);
    runFor(app, 1500);
    CHECK(sim::setPrograms == 0);                          // ждём, пока перестанут нажимать
    app.press(KeyTrig);                                    // Normal на 10 млн/с: пишем сразу, до ожидания
    const int64_t level = app.levelUv();
    runFor(app, 1500);
    const int range = app.range(), trigX = app.trigX();
    CHECK(sim::setPrograms == 1);
    runFor(app, 1500);
    CHECK(sim::setPrograms == 1 && sim::setErases == 0);
    CHECK(app.acquisition().stats().scanGaps == 0);
    runFor(app, 3000);
    CHECK(sim::setPrograms == 1);
    const uint8_t stock[5] = {0, 0xFF, 0, 2, 0};
    CHECK(std::equal(stock, stock + 5, sim::setSector));
    reboot(app);
    CHECK(app.timebase() == 6 && app.range() == range && app.mode() == TrigMode::Normal && app.levelUv() == level && level != 0);
    CHECK(app.settings().light && app.settings().popup == PopupSize::Off && !app.settings().info && app.settings().widthNs == kWidths[7] && app.settings().pretrigger == 7 && app.trigX() == trigX && trigX != kWaveW / 2);
    runFor(app, 3000);
    CHECK(sim::setPrograms == 1);                          // восстановленное заново не пишем
    toSystem(app, MenuItem::Defaults); app.press(KeyOk);
    CHECK(app.timebase() == 11 && app.mode() == TrigMode::Auto && !app.settings().light && app.running());
    runFor(app, 3000);
    reboot(app);
    CHECK(app.timebase() == 11 && app.levelUv() == 0 && !app.settings().light && app.settings().popup == PopupSize::Small && app.settings().info);
    setItem(app, MenuPage::Display, MenuItem::Popup, 1);
    runFor(app, 3000);
    reboot(app);
    CHECK(app.settings().popup == PopupSize::Large && app.settings().info && app.settings().aliasCheck);
}
static void defaultsResetCursors() {
    App& app = freshApp("square", false, 12);
    const Scene& s = app.scene();
    runFor(app, 200);
    const int x = s.cursorX[0], y = s.cursorY[0];
    app.longPress(KeyOk);
    for (int i = 0; i < 5; ++i) { app.press(KeyRight); app.press(KeyDown); }
    runFor(app, 200);
    CHECK(s.cursors && s.cursorX[0] != x && s.cursorY[0] != y);
    toSystem(app, MenuItem::Defaults); app.press(KeyOk);
    runFor(app, 200);
    CHECK(!s.cursors && s.cursorX[0] == x && s.cursorY[0] == y);
    const int tb = app.timebase();
    app.press(KeyRight);                                   // крестовина снова крутит развёртку
    CHECK(app.timebase() == tb + 1);
    app.longPress(KeyOk);
    runFor(app, 200);
    CHECK(s.cursors);                                      // и включаются с первого раза
}
static void settingsWhileWaiting() {
    // Событие не пришло и не придёт, рисовать нечего: настройки всё равно должны записаться.
    for (int tb : {4, 8, 19}) {
        App& app = freshApp("dc", false, 12);
        toTimebase(app, tb);
        app.press(KeyTrig); app.press(KeyTrig);
        runFor(app, 4000);
        CHECK(sim::setPrograms == 1);
        CHECK(app.watchShown() == 100 && app.acquisition().stats().scanGaps == 0);
        reboot(app);
        CHECK(app.timebase() == tb && app.mode() == TrigMode::Single);
    }
    App& app = freshApp("slow");                           // ленту запись не рвёт
    toTimebase(app, kSlowestTriggered + 1);
    runFor(app, 6000);
    CHECK(sim::setPrograms == 1 && app.shown().length > 5'000 && app.acquisition().stats().scanGaps == 0);
}
// Столбец хранится в трёх байтах: любая пара кодов возвращается такой же и не задевает соседей.
static void columnsKeepEveryCode() {
    static Columns c;
    bool same = true;
    for (int lo = 0; lo < 4096; ++lo) for (int hi = lo % 7; hi < 4096; hi += 7) {
        c.set(10, {uint16_t(hi), uint16_t(lo)});
        c.set(12, {uint16_t(hi), uint16_t(lo)});
        c.set(11, {uint16_t(lo), uint16_t(hi)});
        same &= c[11].lo == lo && c[11].hi == hi && c[10].lo == hi && c[10].hi == lo && c[12].lo == hi && c[12].hi == lo;
    }
    CHECK(same);
}
static void settingsStorage() {
    sim::reset();
    auto wait = [](SettingsStore& s, double seconds) {
        for (double t = 0; t < seconds; t += 0.01) { sim::advance(hal::kCpuHz / 100); s.step(); }
    };
    Saved v, r;
    SettingsStore s;
    CHECK(!s.load(r));
    s.begin(v);
    for (int i = 0; i < 200; ++i) {                        // сектор переполняется трижды
        v.levelUv = i * 1000 - 100'000;
        v.tb = i % (kTimebases + 1) - 1;                   // вместе с 100 нс/дел
        s.offer(v);
        wait(s, 3);
        SettingsStore other;
        if (!other.load(r) || r.levelUv != v.levelUv || r.tb != v.tb) { CHECK(false); return; }
    }
    CHECK(sim::setPrograms == 200 && sim::setErases == 3);
    const uint8_t stock[5] = {0, 0xFF, 0, 2, 0};
    CHECK(std::equal(stock, stock + 5, sim::setSector));
    // Настройку сменили, пока сектор стирается: байты стока на месте, а записано последнее.
    for (int erases = sim::setErases, i = 0; sim::setErases == erases && i < 100; ++i) {
        v.levelUv = 200'000 + i * 1000;
        s.offer(v);
        for (int k = 0; k < 300 && sim::setErases == erases; ++k) { sim::advance(hal::kCpuHz / 100); s.step(); }
    }
    CHECK(sim::setErases == 4);
    v.levelUv = 555'000;
    s.offer(v);
    wait(s, 6);
    CHECK(SettingsStore().load(r) && r.levelUv == 555'000 && std::equal(stock, stock + 5, sim::setSector));
    s.offer([&] { Saved w = v; w.levelUv = 556'000; return w; }());   // ещё одна, чтобы было какой оборваться
    wait(s, 3);
    v.levelUv = 556'000;
    // Последняя запись оборвалась: действует предыдущая, а место под новую найдётся.
    uint32_t last = 0;
    for (uint32_t i = 1; i < SettingsStore::kSlots; ++i) if (sim::setSector[i * 64] != 0xFF) last = i;
    for (uint32_t i = 20; i < 64; ++i) sim::setSector[last * 64 + i] = 0xFF;
    SettingsStore again;
    CHECK(again.load(r) && r.levelUv == v.levelUv - 1000);
    again.begin(r);
    r.range = 1;
    again.offer(r);
    wait(again, 3);
    Saved b;
    CHECK(SettingsStore().load(b) && b.range == 1);
    r.range = 2;                                           // передумали за две секунды: писать нечего
    const int before = sim::setPrograms;
    again.offer(r); r.range = 1; again.offer(r);
    wait(again, 3);
    CHECK(sim::setPrograms == before);
    sim::flashBroken = true;                               // не пишется: три попытки, не бесконечно
    r.range = 4;
    again.offer(r);
    wait(again, 10);
    CHECK(sim::setPrograms == before + 3);
    sim::reset();                                          // незнакомые данные не стираем и не портим
    sim::setSector[2000] = 0x55;
    SettingsStore alien;
    CHECK(!alien.load(r));
    alien.begin(Saved{});
    alien.offer(v);
    wait(alien, 5);
    CHECK(sim::setPrograms == 0 && sim::setErases == 0);
}
// Поправка щупа, записанная при делении 22, после обновления значит те же вольты.
static void oldProbeTrimIsKept() {
    sim::reset();
    Calibration c = loadCalibration();
    c.probe = 50;
    CHECK(saveCalibration(c) && sim::calSector[25] == 23 && loadCalibration().probe == 50);
    const auto asOld = [](int probe) {                     // так писала прежняя прошивка
        sim::calSector[25] = 0xFF;
        sim::calSector[36] = uint8_t(probe >> 8); sim::calSector[37] = uint8_t(probe);
        const uint32_t sum = crc32(sim::calSector + 16, 32, crc32(sim::calSector, 6));
        for (int i = 0; i < 4; ++i) sim::calSector[48 + i] = uint8_t(sum >> (24 - 8 * i));
    };
    for (const int old : {40, -100, 200, -200}) {
        asOld(old);
        const int now = loadCalibration().probe;
        CHECK(now == -kVoltsLimit || std::abs((1000 + now) * 23 - (1000 + old) * 22) <= 12);
    }
    asOld(0);
    CHECK(loadCalibration().probe == 0);                   // не подстраивали: остаётся новое деление
}
// Калибровка с ПК: замер на ступени, запись, ноль. Настройки прибора при этом свои.
static void pcCalibrates() {
    const auto ask = [](App& app, uint32_t arg, std::vector<int32_t> data = {}) {
        for (size_t i = 0; i < data.size() * 4; ++i) remoteBox.data[i] = reinterpret_cast<const uint8_t*>(data.data())[i];
        remoteBox.full = 0;
        remoteBox.arg = arg;
        remoteBox.cmd = uint32_t(remote::Cmd::Calibrate);
        remote::service(app, [](remote::Text&) {});
        CHECK(remoteBox.full == 2 && remoteBox.kind == uint32_t(remote::Kind::Text) && remoteBox.bytes < sizeof(remote::Box::data));
        std::map<std::string, std::string> out;
        std::istringstream in(std::string(reinterpret_cast<const char*>(const_cast<const uint8_t*>(remoteBox.data)), remoteBox.bytes));
        for (std::string line; std::getline(in, line);) out[line.substr(0, line.find('='))] = line.substr(line.find('=') + 1);
        remoteBox.full = 0;
        return out;
    };
    const double volts[5] = {18, 9, 4, 1.8, 0.4};
    App& app = freshApp("dc");
    app.press(KeyCoupling); app.press(KeyUp); app.press(KeyTrig);   // AC, другой предел, Normal: ничего из этого мешать не должно
    runFor(app, 300);
    const int range = app.range();
    const TrigMode mode = app.mode();
    int32_t want[6] = {0, 0, 0, 0, 0, 15};
    for (int g = 0; g < 5; ++g) {
        sim::gainError[g] = 1.03 + g * 0.01;
        sim::setSignal([v = volts[g]](double) { return v; });
        ask(app, 8 + g);
        for (int i = 0; i < 20; ++i) { runFor(app, 100); ask(app, 0); }   // спрашивают: замер продолжается
        auto r = ask(app, 8 + g);
        CHECK(r["gain"] == std::to_string(g) && std::stoi(r["seen"]) > 5 && std::stoi(r["min"]) > 128 && std::stoi(r["max"]) < 255);
        const double codes = std::stod(r["mean_q8"]) / 256, k = volts[g] * 1e6 / (codes * std::stod(r["u" + std::to_string(g)]));
        CHECK(codes > 90 && std::fabs(k * sim::gainError[g] - 1) < 0.01);
        want[g] = int32_t(std::lround((k - 1) * 1000));
    }
    CHECK(app.calibration().volts[0] == 0 && sim::calWrites == 0);
    auto r = ask(app, 2, {want, want + 6});
    CHECK(!r.count("error") && r["v4"] == std::to_string(want[4]) && r["probe"] == "15" && r["gain"] == "4" && sim::calWrites == 1);
    CHECK(loadCalibration().volts[3] == want[3] && loadCalibration().probe == 15);
    runFor(app, 300);
    CHECK(ask(app, 1)["gain"] == "-1");
    CHECK(app.running() && app.range() == range && app.mode() == mode && !app.x10());
    app.press(KeyTrig); app.press(KeyTrig); app.press(KeyCoupling);   // Auto, DC
    while (kRanges[app.range()].gain != 3) app.press(KeyUp);
    sim::setSignal([](double) { return 1.8; });
    runFor(app, 800);
    CHECK(std::fabs(double(app.toUv(int(app.measurement().meanQ8))) - 1.8e6) < 20'000);

    CHECK(ask(app, 2, {0, 0, 0, 0, 201, 0})["error"] == "range" && app.calibration().volts[3] == want[3]);
    ask(app, 9);
    runFor(app, 300);
    app.press(KeyOk);                                      // на приборе нажали кнопку: он снова в руках человека
    CHECK(ask(app, 0)["gain"] == "-1");
    ask(app, 9);
    runFor(app, 4000);
    CHECK(app.stateIsCal());
    runFor(app, 2000);                                     // страницу закрыли
    CHECK(!app.stateIsCal() && app.running());

    CHECK(ask(app, 3)["zero"] == "busy");                  // на входе 1,8 В
    runFor(app, 4000);
    CHECK(ask(app, 0)["zero"] == "signal");
    sim::setSignal([](double) { return 0.0; });
    sim::gainOffset[2] = 5;
    ask(app, 10);                                          // прямо из замера
    runFor(app, 100);
    ask(app, 3);
    runFor(app, 4000);
    r = ask(app, 0);
    CHECK(r["zero"] == "done" && std::abs(app.zeroTrim(2) - 5) <= 1 && r["v1"] == std::to_string(want[1]));
    ask(app, 3);
    runFor(app, 100);
    app.press(KeyOk);
    CHECK(ask(app, 0)["zero"] == "canceled");
    sim::calSector[3000] = 1;
    const int before = sim::calWrites;
    CHECK(ask(app, 2, {0, 0, 0, 0, 0, 0})["error"] == "foreign" && ask(app, 3)["error"] == "foreign" && sim::calWrites == before);
    CHECK(app.calibration().volts[3] == want[3]);
    sim::calSector[3000] = 0xFF;
    sim::flashBroken = true;
    CHECK(ask(app, 2, {0, 0, 0, 0, 0, 0})["error"] == "flash");
    sim::flashBroken = false;
}
static void calibrationStorage() {
    sim::reset();
    Calibration c = loadCalibration();                     // данные стока с мусором в хвосте
    CHECK(c.line && c.offset == 1310 && c.scale == 5000 && c.stockOffset == 0 && c.volts[0] == 0);
    c.offset = 1400; c.scale = 4800;
    c.trim[4] = -7; c.volts[2] = -55; c.probe = 120;
    CHECK(saveCalibration(c));
    // Первые шесть байт прочитает сток: порядок и смысл его.
    const uint8_t want[6] = {0x05, 0x78, 0, 0, 0x12, 0xC0};
    CHECK(std::equal(want, want + 6, sim::calSector));
    c.offset = 1450;
    CHECK(saveCalibration(c));                             // вторая запись числа стока не теряет
    Calibration r = loadCalibration();
    CHECK(r.offset == 1450 && r.trim[4] == -7 && r.volts[2] == -55 && r.probe == 120 && r.stockOffset == 1310 && r.stockScale == 5000);
    for (int i = 0; i < 52; ++i) {                         // любая порча: поправкам не верим
        if (i >= 6 && i < 16) continue;
        sim::calSector[i] ^= 0x10;
        r = loadCalibration();
        CHECK(r.trim[4] == 0 && r.volts[2] == 0 && r.probe == 0);
        sim::calSector[i] ^= 0x10;
    }
    sim::calSector[3000] = 1;                              // чужие данные в секторе: не стираем
    const int before = sim::calWrites;
    CHECK(!saveCalibration(c) && sim::calWrites == before && sim::calSector[3000] == 1);
    sim::calSector[3000] = 0xFF;
    sim::flashBroken = true;
    CHECK(!saveCalibration(c));
    sim::flashBroken = false;                              // питание пропало после стирания
    r = loadCalibration();
    CHECK(!r.line && r.offset == 1310 && r.volts[2] == 0);
    CHECK(saveCalibration(c) && loadCalibration().line);
    Calibration none;                                      // нуль не меряли: средние числа за измеренные не выдаём
    none.volts[1] = 5;
    CHECK(saveCalibration(none));
    r = loadCalibration();
    CHECK(!r.line && r.volts[1] == 5);
}
static void rmsAndMean() {
    App& app = freshApp("sine");                           // 2 В амплитуды
    runFor(app, 400);
    const Measurement& m = app.measurement();
    const double g = 128, var = double(m.meanSqQ8) / 256 - 2 * g * m.meanQ8 / 256 + g * g;
    CHECK(std::fabs(std::sqrt(var) * kUvPerCode[2] / 1e6 - 1.414) < 0.03);
    CHECK(isqrt(0) == 0 && isqrt(99) == 9 && isqrt(100) == 10 && isqrt(1ull << 62) == 1u << 31);
}
static void atMostSixMeasures() {
    App& app = freshApp("sine");
    app.press(KeyMenu); app.press(KeyOk);
    for (int i = 0; i < app.menu().count(); ++i) {
        const MenuItem it = app.menu().item(app.menu().row);
        if (it != MenuItem::Area && !(app.settings().measures >> (int(it) - int(MenuItem::Freq)) & 1)) app.press(KeyOk);
        app.press(KeyDown);
    }
    CHECK(__builtin_popcount(app.settings().measures) == kMeasureShown);
}
// Выставить пункт меню, нажимая «вправо» нужное число раз.
static void setItem(App& app, MenuPage page, MenuItem item, int times) {
    app.press(KeyMenu);
    for (int i = 0; app.menu().page == MenuPage::Root && i < app.menu().count(); ++i) {
        const MenuItem here = app.menu().item(app.menu().row);
        if (here == item) break;
        if (page != MenuPage::Root && int(here) - int(MenuItem::OpenMeasure) == int(page) - int(MenuPage::Measure)) { app.press(KeyOk); break; }
        app.press(KeyDown);
    }
    for (int i = 0; i < 12 && app.menu().item(app.menu().row) != item; ++i) app.press(KeyDown);
    CHECK(app.menu().item(app.menu().row) == item);
    for (int i = 0; i < times; ++i) app.press(KeyRight);
    while (app.menu().open()) app.press(KeyMenu);
}
static void toTimebase(App& app, int tb) {
    while (app.timebase() > tb) app.press(KeyLeft);
    while (app.timebase() < tb) app.press(KeyRight);
}
static void screenNeverDelaysCapture(int acquire, int trace) {     // trace: 1 люминофор, 2 послесвечение, 3...5 среднее
    // Во всех режимах отрисовка не должна мешать захвату.
    for (int tb = kFastest; tb < kTimebases; ++tb) {
        App& app = freshApp("square");
        if (acquire) setAcquire(app, Acquire(acquire));
        if (trace) setItem(app, MenuPage::Display, MenuItem::Trace, trace);
        toTimebase(app, tb);
        runFor(app, tb < 12 ? 300 : 700);
        const auto& s = app.acquisition().stats();
        CHECK(app.timebase() == tb);
        CHECK(s.records > 1 || tb >= 15);
        CHECK(s.lateStops == 0 && s.scanGaps == 0);
    }
}
static void screenNormal() { screenNeverDelaysCapture(0, 0); screenNeverDelaysCapture(0, 1); screenNeverDelaysCapture(0, 2); }
static void screenAverage() { screenNeverDelaysCapture(0, 5); screenNeverDelaysCapture(2, 4); }
static void screenPeak() { screenNeverDelaysCapture(1, 0); screenNeverDelaysCapture(1, 1); }
static void screenHd() { screenNeverDelaysCapture(2, 1); }

static void slowRoll() {
    // 50 с/дел: синус с периодом 100 с, полная запись идёт больше 10 минут.
    auto pass = [](App& app, double seconds) {             // время крупными шагами, иначе прогон долгий
        for (double t = 0; t < seconds; t += 0.05) { sim::advance(uint64_t(0.05 * hal::kCpuHz)); app.tick(); }
        runFor(app, 100);
    };
    App& app = freshApp(nullptr);
    sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * t / 100); });
    toTimebase(app, kTimebases - 1);
    runFor(app, 50);
    pass(app, 250);
    const uint32_t half = app.shown().length;
    CHECK(half > 4'300 && half < 4'800);                   // 18 точек в секунду
    CHECK(filled(app) > 145 && filled(app) < 156);
    app.press(KeyHalf);                                    // уровень, тип и пауза ленту не стирают
    app.press(KeyOk); app.press(KeyOk);
    app.press(KeyUp); app.press(KeyRight);
    setItem(app, MenuPage::Trigger, MenuItem::Noise, 1);
    pass(app, 1);
    CHECK(app.shown().length > half);
    pass(app, 400);
    CHECK(filled(app) >= 299 && app.shown().length > 9'000 && app.shown().length < 9'110);
    CHECK(app.measurement().periodic && std::llabs(int64_t(app.measurement().freqMilliHz) - 10) <= 1);
    const auto& s = app.acquisition().stats();
    CHECK(s.scanGaps == 0 && s.lostRecords == 0);
    app.press(KeyRun);
    CHECK(!app.running() && app.shown().length > 11'000);          // вся запись, а не только экран
    app.press(KeyOk);                                      // от уровня снова к масштабу
    toTimebase(app, kTimebases - 3);                       // растянуть остановленную запись
    CHECK(filled(app) > 0);
    app.press(KeyTrig);                                    // Normal: ждать минутами не заставляем
    CHECK(app.timebase() == kSlowestTriggered && filled(app) == 0);
    app.press(KeyRight);
    CHECK(app.timebase() == kSlowestTriggered);
}
static void rollKeepsPulses() {
    // Импульс 1 мкс раз в секунду на 1 с/дел: на ленте его видно только в Peak.
    for (int peak : {0, 1}) {
        App& app = freshApp(nullptr);
        sim::setSignal([](double t) { return std::fmod(t + 0.4999, 1.0) < 1e-6 ? 3.0 : 0.0; });
        if (peak) setAcquire(app, Acquire::Peak);
        toTimebase(app, kSlowestTriggered + 1);
        runFor(app, 2200);
        CHECK((app.measurement().max > 160) == (peak == 1));
        CHECK(app.acquisition().stats().scanGaps == 0);
    }
}

static void longRecord() {
    App& app = freshApp("sine");                           // 1 мс/дел
    runFor(app, 300);
    app.press(KeyRun);
    runFor(app, 100);
    CHECK(app.shown().store == Store::Packed && app.shown().length > 20'000);
    CHECK(app.shown().basePeriod == 60);
}
static void peakCatchesShortPulses() {
    // Импульс 0.5 мкс на 50 мс/дел: обычный захват его теряет, Peak видит всегда.
    int seen[2] = {};
    for (int peak : {0, 1}) {
        App& app = freshApp(nullptr);
        sim::setSignal([](double t) { return std::fmod(t, 0.0502) < 0.5e-6 ? 3.0 : 0.0; });
        app.press(KeyTrig);                                // Normal, без ленты
        if (peak) setAcquire(app, Acquire::Peak);
        app.press(KeyTrig); app.press(KeyTrig);            // Single и снова Auto
        toTimebase(app, 16);
        for (int i = 0; i < 4; ++i) {
            runFor(app, 1200);
            seen[peak] += app.measurement().max > 160;
        }
    }
    std::printf("  pulses seen: normal %d of 4, peak %d of 4\n", seen[0], seen[1]);
    CHECK(seen[1] == 4 && seen[0] < 4);
}
static double noiseOf(const Record& r) {
    double sum = 0, sq = 0;
    for (uint32_t i = 0; i < r.length; ++i) { const double v = r.q4(i) / 16.0; sum += v; sq += v * v; }
    const double mean = sum / r.length;
    return std::sqrt(std::max(0.0, sq / r.length - mean * mean));
}
static void hdReducesNoise() {
    double noise[2];
    for (int hd : {0, 1}) {
        sim::reset();
        sim::select("dc");
        hal::setGain(2);
        Acquisition a;
        CaptureConfig c;
        c.period = 48;
        c.store = hd ? Store::Hd : Store::Packed;
        c.decim = hd ? 25 : 1;
        c.pre = c.post = 2000;
        a.start(c);
        CHECK(capture(a, 500));
        noise[hd] = noiseOf(a.record());
        double mean = 0;
        for (uint32_t i = 0; i < a.record().length; ++i) mean += a.record().q4(i) / 16.0 / a.record().length;
        CHECK(std::fabs((mean - 128) * kUvPerCode[2] - 1e6) < 0.1 * kUvPerCode[2]);
    }
    std::printf("  noise, codes: normal %.3f, HD x25 %.3f\n", noise[0], noise[1]);
    CHECK(noise[1] < noise[0] / 4);
}
static void triggerPointInAllStores() {
    // Точка триггера попадает на пересечение уровня и тогда, когда выборки свёрнуты.
    for (Store st : {Store::Packed, Store::Peak, Store::Hd})
        for (uint32_t decim : {1u, 7u, 40u}) {
            if (st == Store::Packed && decim > 1) continue;
            sim::reset();
            sim::noiseCodes = 0;
            sim::setSignal([=](double t) { return 15 * std::sin(6.283185307 * 100 * t); });
            Acquisition a;
            CaptureConfig c;
            c.period = 48; c.store = st; c.decim = decim; c.mode = TrigMode::Normal;
            a.start(c);
            CHECK(capture(a, 1000));
            const Record& r = a.record();
            CHECK(r.period == 48 * decim && r.length >= 2000);
            const int64_t t = r.trigQ16 >> 16;
            const double f = double(r.trigQ16 & 65535) / 65536;
            const double v = r.q4(uint32_t(t)) * (1 - f) + r.q4(uint32_t(t) + 1) * f;
            CHECK(std::fabs(v / 16 - 128) < 1.1);
        }
}
static void dwellBrightness() {
    // Меандр 30%: низ ярче верха, фронты бледнее обоих, но видны.
    App& app = freshApp("square");
    runFor(app, 300);
    app.press(KeyHalf);                                    // на нижней полке ловился бы шум, и фаза в столбце была бы случайной
    setItem(app, MenuPage::Display, MenuItem::Trace, 1);
    runFor(app, 300);
    app.press(KeyRun);
    runFor(app, 200);
    CHECK(app.scene().dwell != nullptr);
    uint8_t a[kWaveH];
    CHECK(dwellColumn(*app.scene().dwell, app.scene().time, app.scene(), 100, a));
    auto best = [&](double volts) {
        const int y = kWaveH / 2 - int(volts * kDivY);
        int m = 0;
        for (int i = y - 3; i <= y + 3; ++i) m = std::max(m, int(a[i]));
        return m;
    };
    const int low = best(0), high = best(3.3), edge = a[kWaveH / 2 - int(1.6 * kDivY)];
    std::printf("  brightness: low %d, high %d, edge %d of 32\n", low, high, edge);
    CHECK(low >= high && high > edge * 2 && edge > 0);
}
static int litAbove(const Phosphor& p, int row) {
    int n = 0;
    for (int x = 0; x < kWaveW; ++x) for (int y = 0; y < row; ++y) n += p.level(x, y) > 0;
    return n;
}
// Следы тускнеют понемногу: за шаг гаснет малая часть, за полный круг каждый пиксель теряет ровно уровень.
static void phosphorFadesSmoothly() {
    std::memset(hal::store(), 0x21, Phosphor::kBytes);
    Phosphor p;
    auto count = [&](int level) { int n = 0; for (int x = 0; x < kWaveW; ++x) for (int y = 0; y < kWaveH; ++y) n += p.level(x, y) == level; return n; };
    const int all = count(1);
    CHECK(all == kWaveW * kWaveH / 2 && count(2) == all);
    int was = all * 2;
    for (int i = 0; i < Phosphor::kFadeSteps; ++i) {
        p.fade(1);
        const int now = kWaveW * kWaveH - count(0);
        CHECK(was - now > all / 32 && was - now < all / 8);
        was = now;
    }
    CHECK(count(0) == all && count(1) == all);
    p.fade(5);
    p.fade(11);
    CHECK(count(0) == all * 2 && p.empty());
    // Добавленное посреди круга к его концу потускнело не везде: пока горит хоть один пиксель, карта не пуста.
    std::memset(hal::store(), 0, Phosphor::kBytes);
    p.fade(8);
    hal::store()[1234] = 0x03;
    for (int i = 0; i < 80; ++i) { p.fade(1); if (i % 16 == 7) CHECK(p.empty() == (count(0) == kWaveW * kWaveH)); }
    CHECK(p.empty());
}
static void phosphorKeepsRareEvents() {
    // Каждый 100-й импульс вдвое выше. Без затухания он остаётся на экране, с быстрым гаснет.
    for (int hold : {0, 1}) {
        App& app = freshApp(nullptr);
        static bool tall;
        tall = true;
        sim::setSignal([](double t) {
            const double n = t * 50e3;
            return n - std::floor(n) < 0.4 ? (tall && int64_t(n) % 100 == 3 ? 3.0 : 1.5) : 0.0; });
        app.press(KeyHalf);
        app.press(KeyOk); app.press(KeyOk);
        for (int i = 0; i < 15; ++i) app.press(KeyUp);
        app.press(KeyOk);
        setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        setItem(app, MenuPage::Display, MenuItem::Persist, hold ? 2 : 3);   // начинаем с 10 с: дальше 30 с, никогда, 0,5 с
        toTimebase(app, 5);
        const int row = kWaveH / 2 - int(2.2 * kDivY);
        int lit = 0, vanished = 0;
        bool was = false;
        for (int i = 0; i < 120; ++i) {                    // импульс редкий, за 1,5 с мог и не попасться
            runFor(app, 50);
            const bool now = litAbove(app.phosphor(), row) > 10;
            lit += now;
            vanished += was && !now;
            was = now;
        }
        CHECK(app.scene().map != nullptr);
        CHECK(lit > 5 && (!hold || vanished == 0));        // без затухания увиденное не пропадает
        tall = false;
        runFor(app, 3000);
        CHECK((litAbove(app.phosphor(), row) > 10) == (hold == 1));
    }
}
// ПК попросил снимок и пропал: прибор ждёт недолго и работает дальше.
static void lostPcDoesNotHang() {
    App& app = freshApp("sine");
    runFor(app, 300);
    remoteBox.arg = 0;
    remoteBox.cmd = uint32_t(remote::Cmd::Shot);
    const uint32_t before = app.acquisition().stats().records;
    const uint64_t end = hal::now() + uint64_t(hal::kCpuHz) * 5;
    while (hal::now() < end) { app.tick(); remote::service(app, [](remote::Text&) {}); }
    CHECK(remoteBox.cmd == 0 && remoteBox.full == 0 && !remote::mirroring);
    CHECK(app.running() && app.acquisition().stats().records > before + 20);
}
static void untriggeredDoesNotSmear() {
    // Триггера нет: в карте лежит ровно один кадр, а не каша.
    App& app = freshApp("sine1m");
    setItem(app, MenuPage::Display, MenuItem::Trace, 2);
    toTimebase(app, 1);
    app.press(KeyOk); app.press(KeyOk);
    for (int i = 0; i < 40; ++i) app.press(KeyUp);         // уровень 2 В, сигнал до 1 В
    runFor(app, 1500);
    int most = 0;
    for (int x = 0; x < kWaveW; ++x) {
        int n = 0;
        for (int y = 0; y < kWaveH; ++y) n += app.phosphor().level(x, y) > 0;
        most = std::max(most, n);
    }
    CHECK(most > 0 && most < 25);
}
// «Короче N», когда N меньше двух выборок, не сработает никогда. Экран обязан сказать это, а не «100%».
static void impossibleWidthIsAdmitted() {
    static double width;
    for (int w : {1, 2, 5})
        for (int tb : {8, 11, 12, 15}) {
            App& app = withoutPopup(freshApp(nullptr, true, 12));
            width = kWidths[w] * 0.6e-9;
            sim::setSignal([](double t) { return std::fmod(t, width * 7.3) < width ? 3.0 : 0.0; });
            app.press(KeyOk); app.press(KeyOk);
            while (app.levelUv() < 1'000'000) app.press(KeyUp);
            app.press(KeyOk);
            setItem(app, MenuPage::Trigger, MenuItem::Type, 3);     // Pulse high
            app.longPress(KeyTrig);
            while (app.menu().item(app.menu().row) != MenuItem::Width) app.press(KeyDown);
            for (int i = widthIndex(app.settings().widthNs); i > w; --i) app.press(KeyLeft);
            while (app.menu().open()) app.press(KeyMenu);
            app.press(KeyTrig);                                     // Normal
            toTimebase(app, tb);
            runFor(app, 100);
            const uint32_t before = app.acquisition().stats().records;
            runFor(app, 700);
            const bool fired = app.acquisition().stats().records > before;
            CHECK(fired == (app.watchShown() != App::kBlind));
            CHECK(app.watchShown() != 100);
            if (w == 5) CHECK(fired == (tb < 15));                  // 10 мкс: на 20 мс/дел выборка раз в 10 мкс
            bool said = false;
            for (int i = 0; i < app.scene().texts; ++i) said |= std::strstr(app.scene().text[i].text, "WIDTH TOO LOW! MIN") != nullptr;
            CHECK(said == !fired);
        }
}
static void toSystem(App& app, MenuItem item);
static void openSelfTest(App& app) {
    toSystem(app, MenuItem::SelfTest);
    app.press(KeyOk);
    while (app.menu().open()) app.press(KeyMenu);
}
static void selfTestDoesNotSpoilPhosphor() {
    for (bool stopped : {false, true}) {
        App& app = freshApp("sine1m", true, 12);
        setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        setItem(app, MenuPage::Display, MenuItem::Persist, 2);      // Never: мусор сам не погаснет
        toTimebase(app, 2);
        runFor(app, 500);
        if (stopped) { app.press(KeyRun); runFor(app, 200); }
        CHECK(app.scene().map != nullptr);
        const int before = litAbove(app.phosphor(), kWaveH);
        openSelfTest(app);
        runFor(app, 500);
        if (stopped) CHECK(app.scene().map == nullptr);
        else CHECK(app.scene().map != nullptr && litAbove(app.phosphor(), kWaveH) < before * 2);
    }
}
// Стирание прервали: в секторе случайная каша. Сами её не стираем, но выход у пользователя есть.
static void scramble(uint8_t* sector) {
    uint32_t x = 99;
    for (int i = 0; i < 4096; ++i) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; sector[i] |= uint8_t(x); }
}
static bool onScreen(const App& app, const char* s) {
    const Scene& all = app.scene();
    for (int i = 0; i < all.texts; ++i) {
        if (std::strstr(all.text[i].text, s)) return true;
        // Длинное сообщение рядом с меню стоит в две строки.
        if (i + 1 < all.texts && std::strstr((std::string(all.text[i].text) + " " + all.text[i + 1].text).c_str(), s)) return true;
    }
    return false;
}
static void toSystem(App& app, MenuItem item) {
    app.press(KeyMenu);
    while (app.menu().item(app.menu().row) != MenuItem::OpenSystem) app.press(KeyDown);
    app.press(KeyOk);
    while (app.menu().item(app.menu().row) != item) app.press(KeyDown);
}
static void interruptedEraseOfSettings() {
    App& app = freshApp("sine", false, 12);
    toTimebase(app, 8);
    runFor(app, 3000);
    CHECK(sim::setPrograms == 1);
    scramble(sim::setSector);
    reboot(app);
    runFor(app, 300);
    CHECK(onScreen(app, "Not saved"));
    toTimebase(app, 9);
    runFor(app, 4000);
    toSystem(app, MenuItem::Defaults);
    app.press(KeyOk);                                      // первый раз только вопрос
    runFor(app, 100);
    CHECK(app.menu().open() && app.timebase() == 9 && onScreen(app, "erase sector"));
    app.press(KeyDown); app.press(KeyUp);                  // другая кнопка его отменяет
    app.press(KeyOk);
    runFor(app, 4000);
    CHECK(sim::setPrograms == 1 && sim::setErases == 0 && app.timebase() == 9);
    app.press(KeyOk);
    CHECK(!app.menu().open() && app.timebase() == 11);
    runFor(app, 4000);
    CHECK(sim::setPrograms == 2 && sim::setErases == 1);
    for (int i = 0; i < 64; ++i) CHECK(sim::setSector[i] == 0xFF);   // сток увидит чистое начало и поставит своё
    toTimebase(app, 5);
    runFor(app, 4000);
    reboot(app);
    runFor(app, 300);
    CHECK(app.timebase() == 5 && !onScreen(app, "Not saved"));
    sim::flashBroken = true;                               // микросхема не пишет: не молчим
    toTimebase(app, 6);
    bool said = false;
    for (int i = 0; i < 50; ++i) { runFor(app, 100); said |= onScreen(app, "Settings NOT SAVED"); }
    CHECK(said);
}
static void interruptedEraseOfCalibration() {
    App& app = freshApp(nullptr);
    sim::setSignal([](double) { return 0.0; });
    Calibration c = loadCalibration();
    CHECK(saveCalibration(c));
    scramble(sim::calSector);
    CHECK(calibrationForeign() && !saveCalibration(c));
    const int before = sim::calWrites;
    reboot(app);
    toSystem(app, MenuItem::Volts);
    app.press(KeyRight); app.press(KeyDown);               // ушли с пункта: сохранить нельзя, подсказываем выход
    runFor(app, 200);
    CHECK(onScreen(app, "NOT SAVED: Zero adjust") && sim::calWrites == before);
    while (app.menu().item(app.menu().row) != MenuItem::Zero) app.press(KeyDown);
    app.press(KeyOk);
    runFor(app, 4000);
    CHECK(app.menu().open() && sim::calWrites == before);
    app.press(KeyOk);
    runFor(app, 4000);
    CHECK(sim::calWrites == before + 1 && !calibrationForeign());
    CHECK(loadCalibration().line && loadCalibration().volts[kRanges[app.range()].gain] == 1);
}
static void failedWriteKeepsStockNumbers() {
    sim::reset();
    Calibration c = loadCalibration();
    sim::flashBroken = true;
    CHECK(!saveCalibration(c));
    sim::flashBroken = false;
    CHECK(saveCalibration(c));
    CHECK(loadCalibration().stockOffset == 1310 && loadCalibration().stockScale == 5000);
}
static double shownValue(const App& app, const char* name) {      // число и приставка рядом с подписью
    const Scene& s = app.scene();
    for (int i = 0; i < s.texts; ++i) {
        const char* t = s.text[i].text;
        if (i + 1 < s.texts && !std::strcmp(t, name)) t = s.text[i + 1].text;
        else if (!std::strncmp(t, name, std::strlen(name))) t += std::strlen(name);
        else continue;
        char* e;
        const double v = std::strtod(t, &e);
        return *e == 'm' ? v / 1000 : v;
    }
    return -1;
}
static void slowPeriodIsPrecise() {
    static double period;
    for (double p : {93.0, 130.0, 180.0}) {
        period = p;
        App& app = freshApp(nullptr);
        sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * t / period); });
        setItem(app, MenuPage::Measure, MenuItem::Period, 1);
        toTimebase(app, kTimebases - 1);
        for (double t = 0; t < 480; t += 0.05) { sim::advance(uint64_t(0.05 * hal::kCpuHz)); app.tick(); }
        runFor(app, 400);
        CHECK(std::fabs(shownValue(app, "Per") / p - 1) < 0.01);
        CHECK(std::fabs(shownValue(app, "Freq") * p - 1) < 0.01);
    }
    App& app = freshApp("dc");                             // и курсоры
    toTimebase(app, kTimebases - 1);
    app.longPress(KeyOk);
    for (int i = 0; i < 46; ++i) app.press(KeyRight);
    runFor(app, 400);
    const double dt = std::abs(app.scene().cursorX[1] - app.scene().cursorX[0]) * 50.0 / kDivX;
    CHECK(dt > 100 && std::fabs(shownValue(app, "1/\x05t ") * dt - 1) < 0.01);
}
// ПК забирает кусок снимка не сразу: по Wi-Fi обмен занимает десятки миллисекунд. Возвращает true, если забрал.
static bool slowPcTakes() {
    static uint64_t since = 0;
    if (!remoteBox.full) { since = 0; return false; }
    if (!since) since = hal::now();
    if (hal::now() - since < uint64_t(hal::kCpuHz) / 50) return false;
    since = 0;
    remoteBox.full = 0;
    return true;
}
// Распакованный снимок точка в точку равен экрану, а кусков в нём мало: каждый стоит обмена с ПК.
static void shotIsTheScreen() {
    static std::vector<uint8_t> stream;
    static int parts;
    static bool done;
    for (const char* signal : {"sine", "runt"})
        for (int menu : {0, 1}) {
            App& app = freshApp(signal);
            runFor(app, 300);
            app.press(KeyRun);                                // STOP: после снимка экран не меняется
            if (menu) app.press(KeyMenu);
            runFor(app, 300);
            stream.clear();
            parts = 0;
            done = false;
            const auto take = [] {
                if (!remoteBox.full) return;
                if (remoteBox.kind == uint32_t(remote::Kind::Picture))
                    for (uint32_t i = 0; i < remoteBox.bytes; ++i) stream.push_back(uint8_t(remoteBox.data[i]));
                ++parts;
                done = remoteBox.full == 2;
                remoteBox.full = 0;
            };
            sim::onIdle = take;
            remoteBox.arg = 0;
            remoteBox.cmd = uint32_t(remote::Cmd::Shot);
            for (const uint64_t end = hal::now() + uint64_t(hal::kCpuHz) * 4; !done && hal::now() < end;) {
                app.tick();
                remote::service(app, [](remote::Text&) {});
                take();
            }
            sim::onIdle = nullptr;
            CHECK(done && parts < 100);
            std::vector<int> got(320 * 240, -1);
            size_t at = 0;
            const auto byte = [&] { return at < stream.size() ? int(stream[at++]) : 0; };
            const auto word = [&] { const int lo = byte(); return lo | byte() << 8; };
            bool fits = true;
            while (fits && at < stream.size()) {
                const int x = word(), y = byte(), w = word(), h = byte();
                fits = w > 0 && h > 0 && x + w <= 320 && y + h <= 240;
                for (int i = 0; fits && i < w * h;) {
                    const int count = byte(), n = count ? count : w * h - i, color = word();
                    fits = i + n <= w * h && at <= stream.size();
                    for (int k = 0; fits && k < n; ++k, ++i) got[size_t((y + i / w) * 320 + x + i % w)] = color;
                }
            }
            CHECK(fits && std::equal(got.begin(), got.end(), sim::screen));
        }
}
static void shotKeepsTheRoll() {
    for (int acquire : {0, 1, 2}) {
        App& app = freshApp("slow");
        if (acquire) setAcquire(app, Acquire(acquire));
        toTimebase(app, kSlowestTriggered + 1);
        runFor(app, 3000);
        const uint32_t before = app.shown().length;
        remoteBox.arg = 0;
        remoteBox.cmd = uint32_t(remote::Cmd::Shot);
        static uint32_t parts;
        parts = 0;
        sim::onIdle = [] { if (slowPcTakes()) ++parts; };
        const uint64_t end = hal::now() + uint64_t(hal::kCpuHz) * 4;
        while (hal::now() < end) { app.tick(); remote::service(app, [](remote::Text&) {}); if (remoteBox.full) hal::idle(); }
        sim::onIdle = nullptr;
        CHECK(parts > 20 && !remote::mirroring);
        setItem(app, MenuPage::Display, MenuItem::Theme, 1);      // полная перерисовка тоже
        runFor(app, 300);
        CHECK(app.shown().length > before && app.acquisition().stats().scanGaps == 0);
    }
}
// Ответ на Cmd::Curve. ПК забирает куски не сразу, прибор в это время обслуживает захват.
struct CurveReply {
    std::string text;
    std::vector<Column> beam, ref;
    int parts = 0;
    bool done = false;
    std::string field(const char* name) const {
        const size_t at = ("\n" + text).find("\n" + std::string(name) + "=");
        if (at == std::string::npos) return "?";
        const size_t from = at + std::strlen(name) + 1;
        return text.substr(from, text.find('\n', from) - from);
    }
};
static CurveReply askCurve(App& app) {
    static CurveReply r;
    static uint64_t since;
    r = {};
    since = 0;
    const auto take = [] {
        if (!remoteBox.full) { since = 0; return; }
        if (!since) since = hal::now();
        if (hal::now() - since < uint64_t(hal::kCpuHz) / 100) return;
        since = 0;
        const auto* const data = const_cast<const uint8_t*>(remoteBox.data);
        if (remoteBox.kind == uint32_t(remote::Kind::Text)) r.text.append(reinterpret_cast<const char*>(data), remoteBox.bytes);
        if (remoteBox.kind == uint32_t(remote::Kind::Columns)) {
            auto& to = remoteBox.y ? r.ref : r.beam;
            CHECK(remoteBox.x == to.size() && remoteBox.bytes == remoteBox.w * sizeof(Column));
            to.resize(to.size() + remoteBox.w);
            std::memcpy(to.data() + remoteBox.x, data, remoteBox.bytes);
        }
        ++r.parts;
        r.done = remoteBox.full == 2;
        remoteBox.full = 0;
    };
    sim::onIdle = take;
    remoteBox.arg = 0;
    remoteBox.cmd = uint32_t(remote::Cmd::Curve);
    remote::service(app, [](remote::Text&) {});
    for (const uint64_t end = hal::now() + hal::kCpuHz / 10; remoteBox.full && hal::now() < end;) { app.tick(); take(); }   // последнего куска прибор уже не ждёт
    sim::onIdle = nullptr;
    CHECK(r.done);
    return r;
}
// Для рисования на ПК уходит ровно то, из чего собран экран, и самое длинное описание не обрезано.
static void curveIsTheScreen() {
    App& app = freshApp("sine", true, 12);
    runFor(app, 1000);
    setItem(app, MenuPage::Display, MenuItem::Reference, 1);
    setItem(app, MenuPage::System, MenuItem::Language, 1);
    app.longPress(KeyOk);                                     // курсоры
    runFor(app, 1000);
    for (const Key k : {KeyTrig, KeyRun}) {
        app.press(k);
        for (int i = 0; i < 400 && app.drawing(); ++i) runFor(app, 1);
        const View shown = app.view();                        // последний кусок прибор не ждёт и строит следующий кадр
        const CurveReply r = askCurve(app);
        const Scene& s = app.scene();
        CHECK(r.field("drawn") == "1" && r.field("end") == "1" && r.field("theme").size() == sizeof(Theme) * 2);
        CHECK(r.field("ground_y") == std::to_string(s.groundY) && r.field("px_q12") == std::to_string(s.pxPerCodeQ12));
        CHECK(r.field("cur_x1") == std::to_string(s.cursorX[1]) && r.field("time").starts_with("H "));
        CHECK(r.beam.size() == size_t(kWaveW));
        for (size_t x = 0; x < r.beam.size(); ++x) CHECK(r.beam[x].lo == shown.col[x].lo && r.beam[x].hi == shown.col[x].hi);
        CHECK(r.ref.size() == size_t(kWaveW) && r.parts <= 6);
        int texts = 0;
        for (size_t at = 0; (at = r.text.find("\ntext=", at)) != std::string::npos; ++at) ++texts;
        CHECK(texts == s.texts && texts > 6);
        for (int i = 0; i < s.texts; ++i) CHECK(r.text.find(std::string(",") + s.text[i].text + "\n") != std::string::npos);
    }
    CHECK(app.scene().popup == nullptr || !app.running());
    app.press(KeyMenu);
    runFor(app, 300);
    const CurveReply r = askCurve(app);
    CHECK(r.parts == 1 && r.text == "drawn=0\n" && r.beam.empty());
}
// Ради кривой захват не перезапускают, и пока ПК её забирает, отсчёты не теряются.
static void curveSparesTheCapture() {
    for (const int acquire : {0, 1, 2})
        for (const int tb : {6, 9, 12, kSlowestTriggered + 1}) {
            App& app = freshApp("sine");
            if (acquire) setAcquire(app, Acquire(acquire));
            toTimebase(app, tb);
            runFor(app, 1500);
            const auto before = app.acquisition().stats();
            const uint32_t length = app.shown().length;
            for (int i = 0; i < 20; ++i) { askCurve(app); runFor(app, 20); }
            const auto& after = app.acquisition().stats();
            CHECK(after.scanGaps == before.scanGaps && after.lostRecords == before.lostRecords && after.lateStops == before.lateStops);
            CHECK(tb > kSlowestTriggered ? app.shown().length > length : after.records >= before.records + 5);
        }
}
// Снимок не должен зависеть от того, в какой миг захвата кончается рисование кадра.
// На плате с открытым меню в Peak на 5 мс/дел кадр всякий раз кончался во время добора, и снимка не было никогда.
static void shotAtAnyDrawSpeed() {
    static bool sent;
    for (int k = 0; k < 6; ++k)
        for (uint32_t us = 0; us <= 1500; us += 125) {            // добавка ко времени каждого куска кадра
            const int menu = k & 1, acquire = k / 2;
            App& app = freshApp("square");
            if (acquire) setAcquire(app, Acquire(acquire));
            runFor(app, 300);
            app.press(KeyHalf);                                   // без запуска по фронту добора не бывает
            int tb = 0;
            while (kTimebaseNs[tb] != 5'000'000) ++tb;
            toTimebase(app, tb);
            if (menu) app.press(KeyMenu);
            const auto run = [&](double ms) {
                const uint64_t end = hal::now() + uint64_t(ms * 120'000);
                while (hal::now() < end && !sent) {
                    app.tick();
                    remote::service(app, [](remote::Text&) {});
                    sim::advance(uint64_t(us) * hal::kCyclesPerUs);
                }
            };
            sent = false;
            run(1000);
            CHECK(app.shown().triggered);
            remoteBox.arg = 0;
            remoteBox.cmd = uint32_t(remote::Cmd::Shot);
            sim::onIdle = [] { if (remoteBox.full) { sent = true; remoteBox.full = 0; } };
            run(3000);
            sim::onIdle = nullptr;
            remoteBox.full = 0;
            if (!sent) std::printf("нет снимка: Acquire %d, меню %d, +%u мкс\n", acquire, menu, unsigned(us));
            CHECK(sent && app.running());
            sent = false;
            const uint64_t before = app.acquisition().stats().records;
            run(1000);
            CHECK(app.acquisition().stats().records > before);    // после снимка захват идёт дальше
        }
}
// На 20 мс/дел и медленнее захват идёт и во время передачи снимка: событие, пришедшее тогда, не пропадает.
static void slowShotKeepsEvents() {
    static double a, b;
    for (int ns : {20'000'000, 50'000'000})
        for (double later : {0.9, 1.1}) {
            a = b = 1e9;
            App& app = freshApp(nullptr);
            sim::setSignal([](double t) { return (t >= a && t < a + 5e-3) || (t >= b && t < b + 5e-3) ? 3.0 : 0.0; });
            int tb = 0;
            while (kTimebaseNs[tb] != ns) ++tb;
            toTimebase(app, tb);
            app.press(KeyOk);
            app.press(KeyOk);                                     // крестовина двигает уровень
            for (int i = 0; i < 40 && app.levelUv() < 1'000'000; ++i) app.press(KeyUp);
            app.press(KeyTrig);                                   // Normal
            runFor(app, 3000);
            const uint32_t before = app.acquisition().stats().records;
            remoteBox.arg = 0;
            remoteBox.cmd = uint32_t(remote::Cmd::Shot);
            static uint64_t first, last;
            first = last = 0;
            sim::onIdle = [] { if (slowPcTakes()) { last = hal::now(); if (!first) first = last; } };
            a = double(hal::now()) / hal::kCpuHz + 0.1;
            b = a + later;
            const uint64_t end = hal::now() + uint64_t(hal::kCpuHz) * 4;
            while (hal::now() < end) { app.tick(); remote::service(app, [](remote::Text&) {}); }
            sim::onIdle = nullptr;
            remoteBox.full = 0;
            const double at = b * hal::kCpuHz;
            CHECK(first && double(first) < at && at < double(last));   // событие и правда пришло во время передачи
            CHECK(app.acquisition().stats().records == before + 2);
        }
}
static void voltsRowFollowsProbe() {
    App& app = freshApp("dc");
    runFor(app, 500);
    app.press(KeyRun);
    runFor(app, 500);
    toSystem(app, MenuItem::Volts);
    for (int i = 0; i < 9; ++i) app.press(KeyRight);
    runFor(app, 200);
    auto row = [] {
        uint32_t h = 0;
        for (int y = kPlotY + 60; y < kPlotY + 80; ++y) for (int x = 161; x < 320; ++x) h = h * 31 + sim::screen[y * sim::kW + x];
        return h;
    };
    const uint32_t x1 = row();
    CHECK(!app.running());
    app.press(KeyProbe);
    runFor(app, 200);
    CHECK(row() != x1);
    app.press(KeyProbe);
    runFor(app, 200);
    CHECK(row() == x1);
}
static void reportFits() {                                 // отчёт длиннее ящика обрезался бы молча
    App& app = freshApp("sine1m", true, 12);
    runFor(app, 300);
    remote::Text t;
    app.report(t);
    CHECK(t.size() < sizeof(remote::Box::data));
}
static void stopBeforeFirstRecord() {
    App& app = freshApp("dc");
    app.press(KeyTrig);                                    // Normal: записи ещё не было
    app.press(KeyRun);
    CHECK(!app.running() && !app.inMemory());
    for (Focus f : {Focus::Scale, Focus::Position, Focus::Level}) {
        CHECK(app.focus() == f);
        for (Key k : {KeyLeft, KeyRight, KeyUp, KeyDown}) { app.press(k); runFor(app, 30); }
        app.press(KeyOk);
    }
}
// Надписи не вылезают из поля: ни за рамку, ни под открытое меню. И не наезжают друг на друга.
static bool textsFit(const App& app) {
    const Scene& s = app.scene();
    const int right = app.menu().open() ? 161 : 312;
    for (int i = 0; i < s.texts; ++i) {
        const TextItem& t = s.text[i];
        for (int k = 0; k < i; ++k) {
            const TextItem& o = s.text[k];
            if (t.x >= o.x + textW(o.text, o.font) || o.x >= t.x + textW(t.text, t.font) || t.y >= o.y + fontH(o.font) || o.y >= t.y + fontH(t.font)) continue;
            std::printf("  overlap: %s|%s (%d,%d and %d,%d), menu %d, russian %d\n", o.text, t.text, o.x, o.y, t.x, t.y, int(app.menu().page), gRussian);
            return false;
        }
        if (t.x >= 10 && t.x + textW(t.text, t.font) <= right) continue;
        std::printf("  does not fit: x %d, %d letters, menu %d, russian %d: %s\n", t.x, int(std::strlen(t.text)), int(app.menu().page), gRussian, t.text);
        return false;
    }
    return true;
}
// Надписи верны только на готовом кадре, а после нажатия он почти всегда ещё рисуется.
static void drawn(App& app) { for (int i = 0; i < 100'000 && app.drawing(); ++i) app.tick(); }
static void randomKeysAreSafe() {
    // Случайные нажатия на разных сигналах: прибор не падает, не рисует мимо экрана и оживает.
    uint32_t x = 12345;
    auto rnd = [&] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
    sim::offScreen = 0;
    for (const char* s : {"sine", "square", "glitch", "slow", "sine1m"}) {
        App& app = freshApp(s);
        bool fits = true;
        for (int i = 0; i < 1500; ++i) {
            if (fits && i % 8 == 0) { drawn(app); CHECK(fits = textsFit(app)); }
            const Key k = Key(1 + rnd() % 12);
            const uint32_t how = rnd() % 8;
            if (how == 0) app.longPress(k); else app.press(k, how == 1);
            if (rnd() % 4 == 0) runFor(app, 1 + rnd() % 12);
            CHECK(app.timebase() >= kFastest && app.timebase() < kTimebases && app.range() >= 0 && app.range() < kRangeCount);
            CHECK(!app.menu().open() || app.menu().item(app.menu().row) != MenuItem::None);
        }
        app.press(KeyAuto);
        runFor(app, 1500);
        CHECK(app.running() && app.acquisition().stats().records > 0);
    }
    CHECK(sim::offScreen == 0);
}

// Кадр дорисован только что: на экране должно быть то же, что дал бы полный.
static bool wholeFrame(App& app) {
    static std::vector<uint16_t> whole;
    const int end = app.menu().open() ? 161 : 320;
    whole.assign(size_t(320 * kPlotH), 0);
    hal::tap = [](int x, int y, int w, int h, const uint16_t* px, uint16_t) {
        for (int r = 0; r < h; ++r) for (int c = 0; c < w; ++c) whole[size_t((y - kPlotY + r) * 320 + x + c)] = px[r * w + c];
        return true;
    };
    drawField(app.scene(), 0, end);
    hal::tap = nullptr;
    for (int y = 0; y < kPlotH; ++y) for (int x = 0; x < end; ++x)
        if (whole[size_t(y * 320 + x)] != sim::screen[(y + kPlotY) * sim::kW + x]) {
            std::printf("  column %d, row %d differs\n", x, y - 1);
            return false;
        }
    return true;
}
// Обычно выводятся только строки луча, но картинка обязана совпасть с нарисованной целиком: что бы ни нажимали,
// какие бы линия, сетка, курсоры, меню и окна ни были на экране.
static void partialFrameIsWhole() {
    uint32_t x = 777;
    auto rnd = [&] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
    for (const char* signal : {"sine", "square", "noisy"}) for (int trace = 0; trace < 4; ++trace) {
        App& app = freshApp(signal, true, 8, 8);
        if (trace) setItem(app, MenuPage::Display, MenuItem::Trace, trace);
        if (trace == 0) setItem(app, MenuPage::Display, MenuItem::Reference, 1);
        if (trace == 3) setItem(app, MenuPage::Display, MenuItem::Popup, 1);   // крупное окно требует полного кадра, плашка нет
        int frames = 0, parts = 0;
        bool good = true;
        for (int i = 0; i < 350 && good; ++i) {
            if (i % 3 == 0) {
                Key k = Key(1 + rnd() % 12);
                if (k == KeyAuto && rnd() % 4) k = KeyRight;      // автонастройка заняла бы всё время
                if (rnd() % 6 == 0) app.longPress(k); else app.press(k);
            }
            if (app.running() == false && rnd() % 3 == 0) app.press(KeyRun);
            const uint64_t until = hal::now() + (5 + rnd() % 40) * 120'000ull;
            while (good && hal::now() < until) {
                const bool done = app.fieldDone(), busy = app.drawing();
                const uint32_t before = sim::shortColumns;
                app.tick();
                parts += sim::shortColumns != before;
                if (app.drawing() || app.showsPicture()) continue;
                // Кадр только что дорисован или рисовать больше нечего: без нового кадра остаток меню так и висел бы на экране.
                // Карта послесвечения копится и между кадрами, поэтому её сверяем только сразу после кадра.
                const bool settled = busy && !app.scene().map;
                if (!settled && (done || !app.fieldDone())) continue;
                // Запись послесвечения могли затереть посреди кадра: такой кадр не повторить.
                if (app.scene().dwell && !app.inMemory()) continue;
                ++frames;
                good = wholeFrame(app);
            }
        }
        if (!good || frames < 30 || parts < frames) std::printf("  %s, trace %d: frames %d, partial steps %d\n", signal, trace, frames, parts);
        CHECK(good);
        CHECK(frames >= 30 && parts >= frames);
    }
}
// AUTO закрывает меню посреди кадра: поле становится шире, и под меню надо вывести столбцы целиком, а не строки луча.
static void closedMenuLeavesNothing() {
    int middle = 0;
    for (int i = 0; i < 40; ++i) {
        App& app = withoutPopup(freshApp("sine", true, 8, 8));
        toTimebase(app, 6);
        app.press(KeyMenu);
        runFor(app, 300 + i * 0.37);
        middle += !app.fieldDone();
        app.press(KeyAuto);
        for (int n = 0; n < 2000 && app.drawing(); ++n) app.tick();
        CHECK(!app.menu().open() && !app.drawing() && wholeFrame(app));
    }
    CHECK(middle > 5);                                    // часть нажатий и правда пришлась на середину кадра
}
// Граница ширины на экране: стрелка двигает её в свою сторону на столбец, и новая ширина действует сразу.
static void widthLineMoves() {
    App& app = withoutPopup(freshApp(nullptr, true, 11));
    const auto bit = [](Key k) { return uint16_t(1u << (k - 1)); };
    sim::setSignal([](double t) { return std::fmod(t, 3e-3) < (std::fmod(t, 15e-3) < 3e-3 ? 700e-6 : 600e-6) ? 3.0 : 0.0; });
    const Settings& set = app.settings();
    Settings& s = const_cast<Settings&>(set);
    s.type = TrigType::PulseHigh;
    s.cond = WidthCond::Longer;
    s.widthNs = 500'000;
    levelTo(app, 1'500'000);
    while (app.focus() != Focus::Scale) app.press(KeyOk);
    toTimebase(app, 9);
    app.press(KeyOk); app.press(KeyOk);
    CHECK(app.focus() == Focus::Level);
    app.press(KeyTrig);                                    // Normal
    const int64_t div = timebaseNs(app.timebase());
    runFor(app, 300);
    const auto line = [&] { return app.scene().trigX - app.scene().widthX; };
    CHECK(line() == 500'000 * kDivX / div && !app.scene().widthActive);

    sim::keysDown = bit(KeyTrig); runFor(app, 400);
    CHECK(app.scene().widthActive);
    const auto tap = [&](Key k) {
        sim::keysDown = uint16_t(bit(KeyTrig) | bit(k)); runFor(app, 50);
        sim::keysDown = bit(KeyTrig); runFor(app, 60);
    };
    const int from = line();
    for (int want = from + 1; int64_t(want) * div / kDivX < 650'000; ++want) {
        tap(KeyLeft);
        CHECK(line() == want && set.widthNs == uint32_t(want * div / kDivX));
    }
    runFor(app, 300);
    const uint32_t before = app.acquisition().stats().records;
    runFor(app, 600);
    const uint32_t got = app.acquisition().stats().records - before;
    CHECK(got >= 30 && got <= 42);                         // TRIG ещё зажата, а ловится уже только каждый пятый
    sim::keysDown = 0; runFor(app, 300);
    CHECK(!app.scene().widthActive && app.mode() == TrigMode::Normal && !app.menu().open());

    // Границы не видно: шаг как в меню, до края поля и обратно.
    s.widthNs = 10'000'000;
    sim::keysDown = bit(KeyTrig); runFor(app, 300);
    tap(KeyLeft);
    CHECK(set.widthNs == 10'000'000);
    tap(KeyRight);
    CHECK(set.widthNs == 5'000'000 && app.scene().widthX < 0);
    sim::keysDown = 0; runFor(app, 300);

    // Своя ширина переживает выключение.
    s.widthNs = 653'333;
    app.press(KeyCoupling); app.press(KeyCoupling);
    runFor(app, 4000);
    reboot(app);
    CHECK(set.widthNs == 653'333);

    static_assert(nextWidth(653'333, 1) == 1'000'000 && nextWidth(653'333, -1) == 500'000);
    static_assert(nextWidth(500'000, -1) == 200'000 && nextWidth(200, -1) == 200 && nextWidth(10'000'000, 1) == 10'000'000);
}
// Отпечаток меняется от каждого поля, которое видно вне луча. Случайные нажатия меняют их вместе и пропуск одного скрыли бы.
static void stillPartSeesEverything() {
    static Reference ref;
    static Popup pop, pop2, pop3;
    static Theme other = kLight;
    ref.on = true;
    TextItem text[2] = {{10, 20, Font::Small, 0x1234, "1 kHz"}, {10, 40, Font::Small, 0x1234, "2 V"}};
    std::strcpy(pop.value, "1V");
    pop2 = pop3 = pop;
    std::strcpy(pop2.value, "2V");
    pop3.caption = "Input";
    Scene s;
    s.ref = &ref;
    s.cursors = true;
    s.text = text;
    s.texts = 2;
    s.popup = &pop;
    std::vector<uint32_t> seen = {stillPart(s, 320)};
    CHECK(stillPart(s, 320) == seen[0]);
    const auto differs = [&](const char* what, uint32_t h) {
        if (std::find(seen.begin(), seen.end(), h) != seen.end()) { std::printf("  %s is not noticed\n", what); CHECK(false); }
        seen.push_back(h);
    };
    const auto with = [&](const char* what, auto change) { Scene c = s; change(c); differs(what, stillPart(c, 320)); };
    differs("field end", stillPart(s, 161));
    with("theme", [](Scene& c) { c.theme = &other; });
    with("grid", [](Scene& c) { c.grid = Grid(int(c.grid) ? 0 : 1); });
    with("ground", [](Scene& c) { ++c.groundY; });
    with("seen top", [](Scene& c) { ++c.seenTop; });
    with("seen bottom", [](Scene& c) { --c.seenBottom; });
    with("level", [](Scene& c) { ++c.levelY; });
    with("trigger", [](Scene& c) { ++c.trigX; });
    with("active level", [](Scene& c) { c.levelActive = true; });
    with("active position", [](Scene& c) { c.positionActive = true; });
    with("pulse width", [](Scene& c) { c.widthX = 40; });
    with("moving width", [](Scene& c) { c.widthX = 40; c.widthActive = true; });
    with("cursors", [](Scene& c) { c.cursors = false; });
    with("cursor X1", [](Scene& c) { c.cursorX[0] = 5; });
    with("cursor X2", [](Scene& c) { c.cursorX[1] = 5; });
    with("cursor Y1", [](Scene& c) { c.cursorY[0] = 5; });
    with("cursor Y2", [](Scene& c) { c.cursorY[1] = 5; });
    with("active cursor", [](Scene& c) { c.cursorActive = 2; });
    with("texts", [](Scene& c) { c.texts = 1; });
    with("no popup", [](Scene& c) { c.popup = nullptr; });
    with("popup value", [](Scene& c) { c.popup = &pop2; });
    with("popup caption", [](Scene& c) { c.popup = &pop3; });
    with("no reference", [](Scene& c) { c.ref = nullptr; });
    with("reference step", [](Scene& c) { c.refStep *= 2; });
    with("reference scale", [](Scene& c) { ++c.refScale.pxPerCodeQ12; });
    with("reference zero", [](Scene& c) { ++c.refScale.ground; });
    with("reference place", [](Scene& c) { ++c.refScale.groundY; });
    with("reference trigger", [](Scene& c) { ++c.time.trigX; });
    ref.col.set(319 % kWaveW, {0, 1});
    differs("reference point", stillPart(s, 320));
    text[1].text = "3 V";
    differs("text", stillPart(s, 320));
    ++text[1].y;
    differs("text place", stillPart(s, 320));
    ++text[0].color;
    differs("text color", stillPart(s, 320));
    // Надпись из угла в общий отпечаток не входит, у неё свой.
    s.corners = 1;
    Box place, moved;
    const uint32_t rest = stillPart(s, 320), own = cornerPart(s, place);
    CHECK(place.x0 == 9 && place.x1 == 10 + textW("3 V", Font::Small) + 1 && place.y0 == 41 - kFieldY && place.y1 == place.y0 + fontH(Font::Small));
    ++text[1].x;
    CHECK(stillPart(s, 320) == rest && cornerPart(s, moved) != own && moved.x0 == place.x0 + 1);
    text[1].text = "4 V";
    --text[1].x;
    CHECK(stillPart(s, 320) == rest && cornerPart(s, moved) != own);
}
// Глаз и самый короткий импульс, который прибор не пропустит, видны только в ожидании. Появляются и пропадают они своим местом:
// полный кадр это 66 тысяч точек и 35 мс без поиска.
static void eyeWaitsForTheEvent() {
    static double at;
    App& app = withoutPopup(freshApp("square", true, 8, 8));
    levelTo(app, 1'600'000);
    toTimebase(app, 6);
    runFor(app, 1000);
    CHECK(!says(app, "\x08"));                             // Auto
    app.press(KeyTrig);
    runFor(app, 1000);
    CHECK(!says(app, "\x08"));                             // события идут
    // wholeFrame рисует за счёт прибора: ожидание после него уже с пропуском. Поэтому каждый раз начинаем заново.
    uint32_t gone = 0;
    for (int look = 0; look < 3; ++look) {
        at = 1e9;
        sim::setSignal([](double t) { return t >= at && t < at + 2e-6 ? 3.3 : 0.0; });
        app.press(KeyRight); app.press(KeyLeft);
        runFor(app, 3000);
        CHECK(says(app, "\x08\x09 67ns"));
        if (look == 0) { CHECK(wholeFrame(app)); continue; }
        at = double(hal::now()) / hal::kCpuHz + 1e-3;      // после смены настроек первое событие сразу меняет и цифры
        runFor(app, 3000);
        at = double(hal::now()) / hal::kCpuHz + 1e-3;
        const uint32_t px = sim::fieldPixels;
        runFor(app, 200);                                  // событие: кривая сменилась, глаза нет, цифры позже
        gone = sim::fieldPixels - px;
        CHECK(!says(app, "\x08") && !app.drawing());
        if (look == 1) { CHECK(wholeFrame(app)); continue; }
        runFor(app, 2000);
        CHECK(says(app, "\x08\x09 67ns") && wholeFrame(app));
    }
    std::printf("  eye: event drew %u field pixels\n", unsigned(gone));
    CHECK(gone > 0 && gone < 20'000);
    // Предел следует за выборкой.
    for (const auto& [tb, text] : {std::pair{9, "\x08\x09 167ns"}, {11, "\x08\x09 500ns"}}) {
        toTimebase(app, tb);
        runFor(app, 3000);
        CHECK(says(app, text));
    }
}
// Info: Off прячет справа вверху всё, кроме предупреждений, и свободные строки не пустуют.
static void infoLeavesOnlyWarnings() {
    const auto row = [](App& app, const char* word) {
        for (int i = 0; i < app.scene().texts; ++i) if (std::strstr(app.scene().text[i].text, word)) return int(app.scene().text[i].y);
        return -1;
    };
    App& app = withoutPopup(freshApp("dc", true, 8, 8));
    setAcquire(app, Acquire::Peak);
    toTimebase(app, 12);
    runFor(app, 1000);
    app.press(KeyTrig);
    runFor(app, 3000);
    CHECK(row(app, "Peak") == kFieldY + 5 && row(app, "\x08") > row(app, "Peak"));
    setItem(app, MenuPage::Display, MenuItem::Info, 1);
    runFor(app, 3000);
    CHECK(app.watchShown() == 100 && !says(app, "Peak") && !says(app, "\x08") && wholeFrame(app));

    app = withoutPopup(freshApp("dc", true, 8, 8));
    toTimebase(app, 6);
    app.press(KeyTrig);
    runFor(app, 3000);
    CHECK(row(app, "\x08") == kFieldY + 5);                // над глазом пусто, он наверху

    // Прибор видит не всё: это предупреждение, и без сведений оно остаётся.
    setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
    runFor(app, 3000);
    CHECK(app.watchShown() < 100 && says(app, "%") && says(app, "50ns"));
    setItem(app, MenuPage::Display, MenuItem::Info, 1);
    runFor(app, 3000);
    CHECK(says(app, "%") && says(app, "\x08") && !says(app, "50ns") && wholeFrame(app));

    App& clip = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return std::fmod(t, 1e-3) < 5e-4 ? 100.0 : -100.0; });
    setItem(clip, MenuPage::Display, MenuItem::Info, 1);
    runFor(clip, 1000);
    CHECK(row(clip, "CLIP") == kFieldY + 5);
}
// Настройки записаны до начала ожидания, каким бы ни был счётчик тактов: чётным или нечётным.
static void settingsBeforeWaiting() {
    int written = 0;
    for (int i = 0; i < 10; ++i) {
        App& app = withoutPopup(freshApp("dc", true, 8, 8));
        setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        toTimebase(app, 6);
        runFor(app, 3000);
        const int before = sim::setPrograms;
        app.press(KeyTrig);
        sim::advance(uint64_t(i % 2));
        for (int n = 0; n < 200000 && (app.drawing() || app.acquisition().state() != Acquisition::State::Search); ++n) app.tick();
        written += sim::setPrograms > before;
    }
    CHECK(written == 10);
}
// Пока прибор видит всё, на экране ничего не меняется: ни перед событием, ни после него. Цифры сменятся, когда станет тихо.
static void quietWaitIsNotRedrawn() {
    static double at;
    App& app = withoutPopup(freshApp("square", true, 8, 8));
    levelTo(app, 1'600'000);
    toTimebase(app, 6);
    app.press(KeyTrig);
    at = 1e9;
    static double volts;
    volts = 3.3;
    sim::setSignal([](double t) { return t >= at && t < at + 2e-6 ? volts : 0.0; });
    for (int n = 0; n < 3; ++n) {
        volts = n % 2 ? 2.8 : 3.3;                         // цифры каждый раз другие
        runFor(app, 2500);
        CHECK(app.watchShown() == 100 && says(app, "\x08\x09 67ns") && !app.drawing());
        const uint32_t px = sim::fieldPixels, before = app.acquisition().stats().records;
        at = double(hal::now()) / hal::kCpuHz + 20e-6;
        double blind = 0, first = 0;                       // мс без поиска: за секунду и за первые 200 мс
        for (const uint64_t from = hal::now(); hal::now() - from < 1000ull * 120'000;) {
            const auto st = app.acquisition().state();
            const uint64_t t = hal::now();
            app.tick();
            const auto now = app.acquisition().state();
            const auto searching = [](Acquisition::State x) { return x == Acquisition::State::Search || x == Acquisition::State::Tail; };
            if (searching(st) && searching(now)) continue;
            blind += double(hal::now() - t) / 120'000;
            if (t - from < 200ull * 120'000) first += double(hal::now() - t) / 120'000;
        }
        CHECK(std::fabs(shownValue(app, "Vpp") - volts) < 0.25);
        CHECK(app.acquisition().stats().records == before + 1);
        if (n) std::printf("  event after silence: %u field pixels, blind for %.0f ms, %.0f of them at once\n", unsigned(sim::fieldPixels - px), blind, first);
        if (n) CHECK(first <= 20 && blind <= 60);
    }
    // Ровная серия не должна попадать на отложенные цифры.
    static double period;
    for (double ms : {180.0, 230.0, 270.0, 285.0, 400.0}) {
        at = 1e9;
        runFor(app, 1500);
        period = ms / 1000;
        const uint32_t before = app.acquisition().stats().records;
        at = double(hal::now()) / hal::kCpuHz + 0.01;
        sim::setSignal([](double t) { return t >= at && t < at + 9.5 * period && std::fmod(t - at, period) < 2e-6 ? 3.3 : 0.0; });
        runFor(app, 10 * ms + 300);
        const uint32_t got = app.acquisition().stats().records - before;
        if (got != 10) std::printf("  every %.0f ms: %u of 10\n", ms, unsigned(got));
        CHECK(got >= 9);                                   // второе может прийтись на цифры первого
    }
}
static void choose(App& app, int row);
// Второе событие после тишины, потом STOP: отложенные цифры не должны крутить перерисовку по кругу, иначе меню и сохранение ждали бы вечно.
static void stopAfterSilenceIsAlive() {
    static double at;
    for (int trace : {0, 1, 2, 3}) for (double wait : {15.0, 100.0, 3000.0}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        at = 1e9;
        sim::setSignal([](double t) { return t >= at && t < at + 20e-6 ? 3.3 : 0.0; });
        if (trace) setItem(app, MenuPage::Display, MenuItem::Trace, trace);
        levelTo(app, 1'600'000);
        toTimebase(app, 6);
        app.press(KeyTrig);
        for (int n = 0; n < 2; ++n) {
            runFor(app, 2500);
            at = double(hal::now()) / hal::kCpuHz + 20e-6;
        }
        runFor(app, wait);
        app.press(KeyRun);
        runFor(app, 1000);
        CHECK(!app.running() && app.measurement().valid);
        CHECK(std::fabs(shownValue(app, "Vpp") - 3.3) < 0.25);
        uint32_t px = sim::fieldPixels;
        runFor(app, 500);
        CHECK(!app.drawing() && sim::fieldPixels == px);       // всё нарисовано, и прибор успокоился
        app.press(KeyMenu);
        runFor(app, 300);
        CHECK(!app.drawing() && sim::fieldPixels - px > 30'000);
        app.press(KeyMenu);
        runFor(app, 300);
        px = sim::fieldPixels;
        app.press(KeyLeft);                                    // растяжка; карту Persistence после STOP не растянуть
        runFor(app, 500);
        CHECK(!app.drawing() && (trace == 2 || sim::fieldPixels != px));
        app.longPress(KeyProbe);
        choose(app, 0);
        for (int i = 0; i < 40 && files::nextNumber() == 1; ++i) runFor(app, 100);
        CHECK(files::nextNumber() == 2);                       // файл записан
    }
}
// Persistence чаще 60 мс не рисует, но накопленное событие будет на экране: цифры должны быть от последнего.
static void persistenceMeasuresTheLast() {
    static double at, gap, second;
    for (double ms : {25.0, 35.0, 45.0, 55.0, 70.0}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        gap = ms / 1000;
        at = 1e9;
        second = 2.0;
        sim::setSignal([](double t) { return t >= at && t < at + 20e-6 ? 2.0 : t >= at + gap && t < at + gap + 20e-6 ? second : 0.0; });
        setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        levelTo(app, 1'000'000);
        toTimebase(app, 6);
        app.press(KeyTrig);
        for (int n = 0; n < 2; ++n) {
            runFor(app, 2500);
            second = n ? 3.2 : 2.0;
            const uint32_t before = app.acquisition().stats().records;
            at = double(hal::now()) / hal::kCpuHz + 20e-6;
            runFor(app, 700);
            if (!n) continue;
            const double v = shownValue(app, "Vpp");
            if (std::fabs(v - 3.2) >= 0.25) std::printf("  gap %.0f ms: Vpp %.2f\n", ms, v);
            CHECK(app.acquisition().stats().records == before + 2 && std::fabs(v - 3.2) < 0.25);
        }
    }
}
// Обычный кадр выводит малую часть поля.
static void beamAloneIsCheap() {
    App& app = withoutPopup(freshApp("sine", true, 8, 8));
    toTimebase(app, 6);
    runFor(app, 1000);
    const uint32_t frames = app.acquisition().stats().records, from = sim::fieldPixels;
    runFor(app, 1000);
    const uint32_t each = (sim::fieldPixels - from) / (app.acquisition().stats().records - frames);
    std::printf("  pixels per frame: %u of %d\n", each, 320 * kPlotH);
    CHECK(each * 5 < 320 * kPlotH);
}

// ---------------------------------------------------------------- файлы

static std::vector<uint8_t> noise(uint32_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    for (auto& b : v) { seed = seed * 1664525 + 1013904223; b = uint8_t(seed >> 24); }
    return v;
}
static bool store(uint32_t key, const std::vector<uint8_t>& d) {
    FileWriter w(key);
    w.put(d.data(), uint32_t(d.size()));
    return w.commit();
}
static std::vector<uint8_t> load(uint32_t key) {
    FileReader r;
    if (!r.open(key) || !r.intact()) return {};
    std::vector<uint8_t> v;
    for (int b; (b = r.get()) >= 0;) v.push_back(uint8_t(b));
    return v;
}
static void fileStorage() {
    sim::reset();
    for (uint32_t s : {0u, 3u, 299u}) sim::fileArea[s * 4096 + 700] = 5;       // чужое, даже если начало сектора чистое
    sim::fileArea[7 * 4096 + 3] = 9;                                          // осциллограмма стока номер 9
    CHECK(files::nextNumber() == 1);
    std::vector<uint32_t> sizes = {1, 223, 224, 225, 4063, 4064, 4065, 8128, 30'000};
    for (uint32_t i = 0; i < sizes.size(); ++i) {
        CHECK(files::nextNumber() == i + 1);
        CHECK(store(fileKey(i + 1, FileKind::Raw), noise(sizes[i], i)));
    }
    CHECK(store(fileKey(9, FileKind::Png), noise(500, 77)));
    for (uint32_t i = 0; i < sizes.size(); ++i) CHECK(load(fileKey(i + 1, FileKind::Raw)) == noise(sizes[i], i));
    FileInfo f[4];
    CHECK(files::list(~0u, true, f, 4) == 4 && f[0].key == fileKey(9, FileKind::Raw) && f[1].key == fileKey(9, FileKind::Png) &&
          f[2].number() == 8 && f[3].number() == 7 && f[0].size == 30'000);
    CHECK(files::list(f[3].key, true, f, 4) == 4 && f[0].number() == 6 && f[3].number() == 3);
    CHECK(files::list(f[0].key, false, f, 2) == 2 && f[0].number() == 7 && f[1].number() == 8);
    CHECK(files::erase(fileKey(5, FileKind::Raw)) && load(fileKey(5, FileKind::Raw)).empty() && !files::erase(fileKey(5, FileKind::Raw)));
    // Заполняем до отказа: место кончается честно, готовые файлы и чужие секторы целы, обрывков не остаётся.
    uint32_t n = 100;
    while (store(fileKey(n, FileKind::Raw), noise(20'000, n))) ++n;
    CHECK(n - 100 > 50 && files::freeSectors() < 8);
    for (uint32_t k = 100; k < n; ++k) CHECK(load(fileKey(k, FileKind::Raw)) == noise(20'000, k));
    CHECK(load(fileKey(9, FileKind::Png)) == noise(500, 77));
    for (uint32_t s : {0u, 3u, 299u}) CHECK(sim::fileArea[s * 4096 + 700] == 5);
    CHECK(sim::fileArea[7 * 4096 + 3] == 9);
    sim::flashBroken = true;
    CHECK(!store(fileKey(n + 1, FileKind::Raw), noise(100, 1)));
}
static void filePowerLoss() {
    // Питание пропадает на каждой операции по очереди. Прежний файл цел, нового либо нет, либо он весь.
    const auto old = noise(9000, 1), fresh = noise(9000, 2);
    int appeared = 0, vanished = 0;
    for (int64_t k = 0; k < 60; ++k) {
        sim::reset();
        CHECK(store(fileKey(1, FileKind::Raw), old));
        sim::powerFailsAfter = k;
        const bool said = store(fileKey(2, FileKind::Raw), fresh);
        sim::powerFailsAfter = -1;
        const auto got = load(fileKey(2, FileKind::Raw));
        CHECK(got.empty() ? !said : got == fresh);
        appeared += !got.empty();
        CHECK(load(fileKey(1, FileKind::Raw)) == old);
        sim::powerFailsAfter = k % 4;                      // и на удалении
        files::erase(fileKey(1, FileKind::Raw));
        sim::powerFailsAfter = -1;
        const auto left = load(fileKey(1, FileKind::Raw));
        CHECK(left.empty() || left == old);
        vanished += left.empty();
        CHECK(files::nextNumber() >= 2);
        // Брошенные секторы возвращаются в дело: помещается столько же, сколько в чистую память.
        if (k % 20 == 7) {
            uint32_t n = 100;
            while (store(fileKey(n, FileKind::Raw), noise(3 * 4000, n))) ++n;
            CHECK((n - 100) * 3 + (got.empty() ? 0 : 3) + (left.empty() ? 0 : 3) >= 297);
        }
    }
    CHECK(appeared > 5 && appeared < 55 && vanished > 20);
}
static bool collect(void* v, uint8_t b) { static_cast<std::vector<uint8_t>*>(v)->push_back(b); return true; }
static void compression() {
    sim::reset();
    std::vector<std::vector<uint8_t>> cases = {std::vector<uint8_t>(5000, 7), noise(5000, 3), {1}, {}};
    std::vector<uint8_t> skew, fib;
    for (uint32_t i = 0; i < 9000; ++i) skew.push_back(uint8_t(__builtin_ctz(noise(1, i)[0] | 256) * 3));
    for (uint32_t k = 0, a = 1, b = 1; k < 18; ++k) { fib.insert(fib.end(), a, uint8_t(k * 2)); b += a; a = b - a; }   // коды длиннее 15 бит
    for (size_t i = 0; i < fib.size(); ++i) std::swap(fib[i], fib[(i * 7919) % fib.size()]);
    cases.push_back(skew);
    cases.push_back(fib);
    std::vector<uint8_t> rows;                             // строки с повтором сверху
    for (int y = 0; y < 20; ++y) { auto r = noise(321, uint32_t(y / 4)); rows.insert(rows.end(), r.begin(), r.end()); }
    cases.push_back(rows);
    uint32_t key = 0;
    for (const auto& d : cases) {
        key = fileKey((key >> 2) + 1, FileKind::Raw);
        FileWriter w(key);
        Deflate z(w);
        const uint32_t n = uint32_t(d.size()), half = n / 2;
        auto get = [&](uint32_t i) { return d[i]; };
        z.block(get, 0, 0, half, 321, false);
        z.block(get, 0, half, n, 321, true);
        z.finish();
        CHECK(w.commit());
        FileReader r;
        std::vector<uint8_t> back;
        CHECK(r.open(key) && inflate(r, collect, &back) && back == d);
    }
    // Случайные байты вместо сжатых: распаковщик заканчивает сам и ничего не портит.
    for (uint32_t i = 0; i < 400; ++i) {
        const uint32_t k = fileKey(100 + i % 8, FileKind::Raw);
        auto junk = noise(200, i);
        if (i % 2) junk[0] = uint8_t((junk[0] & ~7) | 5);  // правдоподобный заголовок с таблицами
        CHECK(store(k, junk));
        FileReader r;
        std::vector<uint8_t> back;
        CHECK(r.open(k));
        inflate(r, collect, &back);
        CHECK(back.size() < 60'000);
        files::erase(k);
    }
}

static std::vector<int> points(const Record& r) {
    std::vector<int> v;
    for (uint32_t i = 0; i < r.length; ++i) { int lo, hi; r.span(i, lo, hi); v.push_back(lo); v.push_back(hi); }
    return v;
}
static std::vector<uint16_t> picture() { return {sim::screen, sim::screen + sim::kW * sim::kH}; }
static void settle(App& app) {
    runFor(app, 2500);                                     // сообщение успело погаснуть
    for (int i = 0; i < 100'000 && app.drawing(); ++i) app.tick();
}
static void choose(App& app, int row) {                    // ответить на вопрос о сохранении
    CHECK(app.menu().page == MenuPage::Save);
    for (int i = 0; i < row; ++i) app.press(KeyDown);
    app.press(KeyOk);
    runFor(app, 700);
}
static void openNewest(App& app, int row = 0) {
    while (app.menu().open()) app.press(KeyMenu);
    app.press(KeyMenu);
    while (app.menu().item(app.menu().row) != MenuItem::OpenFiles) app.press(KeyDown);
    app.press(KeyOk);
    for (int i = 0; i < row; ++i) app.press(KeyDown);
    app.press(KeyOk);
    CHECK(app.menu().page == MenuPage::File);
    app.press(KeyOk);
}
static void savedRecordComesBack() {
    struct Case { const char* signal; int tb, acquire; bool phosphor; Store store; };
    for (const Case c : {Case{"sine1m", 2, 0, false, Store::Raw}, Case{"square", 8, 0, false, Store::Raw}, Case{"sine", 11, 0, false, Store::Packed},
                         Case{"sine1m", 3, 0, true, Store::Raw}, Case{"sine", 13, 1, false, Store::Peak}, Case{"sine", 13, 2, false, Store::Hd},
                         Case{"slow", 20, 0, false, Store::Peak}, Case{"slow", 20, 1, false, Store::Peak}}) {
        App& app = freshApp(c.signal, true, 12);
        if (c.acquire) setAcquire(app, Acquire(c.acquire));
        if (c.phosphor) setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        toTimebase(app, c.tb);
        app.press(KeyUp);
        runFor(app, c.tb == 20 ? 7000 : 800);
        app.press(KeyRun);
        runFor(app, 800);
        CHECK(!app.running() && app.inMemory() && app.shown().store == c.store);
        // Сдвиг туда и обратно: после STOP частота считается по экрану, а не по всей записи, как на ходу.
        if (!c.phosphor) { app.press(KeyOk); app.press(KeyLeft); app.press(KeyRight); app.press(KeyOk); app.press(KeyOk); }
        settle(app);
        const auto was = points(app.shown());
        const Record r = app.shown();
        const Measurement m = app.measurement();
        const auto screen = picture();
        app.longPress(KeyProbe);
        choose(app, 2);                                    // Both
        CHECK(app.message() && std::strstr(app.message(), "Saved 1 PNG+Raw"));
        CHECK(points(app.shown()) == was);                 // снимок не испортил запись, хотя работал в той же памяти
        settle(app);
        CHECK(picture() == screen);
        FileInfo f[2];
        CHECK(files::list(~0u, true, f, 2) == 2 && f[0].kind() == FileKind::Raw && f[0].size < 26'000 && f[1].size < 24'000);

        // Портим всё: другой сигнал, другие настройки, другой режим памяти.
        sim::select("dc");
        app.press(KeyRun);
        const int own = app.timebase() == 5 ? 6 : 5;
        toTimebase(app, own);
        app.press(KeyDown); app.press(KeyDown); app.press(KeyDown);
        const int range = app.range();
        runFor(app, 3000);
        openNewest(app);
        CHECK(app.viewing() && !app.running() && app.timebase() == c.tb);
        const Record& b = app.shown();
        CHECK(points(b) == was && b.trigQ16 == r.trigQ16 && b.period == r.period && b.basePeriod == r.basePeriod &&
              b.triggered == r.triggered && b.store == r.store);
        // С люминофором цифры на ходу реже кадров и могут относиться к прошлому.
        CHECK(c.phosphor || (app.measurement().minQ4 == m.minQ4 && app.measurement().maxQ4 == m.maxQ4 && app.measurement().freqMilliHz == m.freqMilliHz));
        settle(app);
        // Открытая запись выглядит так же, кроме слова FILE и люминофора: карта яркости в файл не входит.
        auto seen = picture();
        int differ = 0;
        for (int y = 0; y < 240; ++y) for (int x = y < 17 ? 54 : 0; x < 320; ++x) differ += seen[size_t(y * 320 + x)] != screen[size_t(y * 320 + x)];
        CHECK(c.phosphor ? differ > 0 : differ == 0);
        app.press(KeyRight); app.press(KeyRight); app.press(KeyOk); app.press(KeyLeft); app.press(KeyOk); app.press(KeyOk);
        runFor(app, 3000);
        reboot(app);                                       // масштаб файла не стал настройкой прибора
        CHECK(app.timebase() == own && app.range() == range);
        openNewest(app);
        app.press(KeyRun);
        runFor(app, 300);
        CHECK(app.running() && !app.viewing() && app.timebase() == own && app.range() == range);
    }
}
static void pictureIsTheScreen() {
    // Картинка из файла обязана совпасть с экраном до точки, без окна с вопросом.
    struct Case { const char* signal; int tb; bool light, phosphor, menu; };
    for (const Case c : {Case{"sine", 11, false, false, false}, Case{"square", 7, true, false, true}, Case{"uart", 10, false, true, false},
                         Case{"sine1m", 4, false, true, false}, Case{"sine1m", 4, true, true, true}, Case{"pd", 9, true, true, false}}) {
        App& app = freshApp(c.signal, true, 12);
        if (c.light) setItem(app, MenuPage::Display, MenuItem::Theme, 1);
        if (c.phosphor) setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        toTimebase(app, c.tb);
        app.longPress(KeyOk);                              // курсоры: ещё цвета
        runFor(app, 1500);
        if (c.menu) { app.press(KeyMenu); app.press(KeyOk); }
        app.press(KeyRun);
        settle(app);
        const auto screen = picture();
        const uint32_t before = app.phosphor().empty();
        app.longPress(KeyProbe);
        runFor(app, 100);
        CHECK(picture() != screen);
        choose(app, 0);
        CHECK(app.message() && std::strstr(app.message(), "PNG"));
        CHECK(app.phosphor().empty() == bool(before));
        settle(app);
        CHECK(picture() == screen);                        // и сам экран вернулся
        openNewest(app);
        CHECK(app.picture() && picture() == screen);
        app.press(KeyDown);
        CHECK(!app.picture() && app.menu().page == MenuPage::File);
    }
}
static void saveQuestion() {
    App& app = freshApp("sine", true, 12);
    runFor(app, 500);
    app.longPress(KeyProbe);                               // отмена: захват продолжается, файла нет
    runFor(app, 500);
    CHECK(!app.running() && app.menu().page == MenuPage::Save);
    choose(app, 3);
    CHECK(app.running() && !app.menu().open() && files::nextNumber() == 1);
    app.longPress(KeyProbe);
    app.press(KeyMenu);
    CHECK(app.running() && files::nextNumber() == 1);
    app.longPress(KeyProbe);
    choose(app, 1);
    CHECK(app.running() && app.message() && !std::strcmp(app.message(), "Saved 1 Raw"));
    runFor(app, 300);
    CHECK(app.acquisition().stats().records > 5);
    app.longPress(KeyProbe);                               // RUN/STOP вместо ответа закрывает вопрос
    runFor(app, 300);
    app.press(KeyRun);
    CHECK(app.running() && !app.menu().open());

    App& tape = freshApp("slow");                          // ленту после сохранения не начинаем заново: она бы стёрлась
    toTimebase(tape, 20);
    runFor(tape, 4000);
    tape.longPress(KeyProbe);
    choose(tape, 1);
    CHECK(!tape.running() && tape.inMemory() && tape.shown().length > 3000);

    App& wait = freshApp("dc", true, 12);                  // Single ждёт: записи ещё нет, картинка есть
    toTimebase(wait, 8);
    wait.press(KeyTrig); wait.press(KeyTrig);
    runFor(wait, 500);
    wait.longPress(KeyProbe);
    choose(wait, 1);
    CHECK(wait.running() && wait.message() && std::strstr(wait.message(), "No record"));
    CHECK(files::list(~0u, true, std::vector<FileInfo>(1).data(), 1) == 0);
    wait.longPress(KeyProbe);
    choose(wait, 2);
    CHECK(wait.running() && wait.message() && std::strstr(wait.message(), "PNG, no Raw"));

    std::fill(std::begin(sim::fileArea), std::end(sim::fileArea), uint8_t(1));     // всё занято стоком
    wait.longPress(KeyProbe);
    choose(wait, 0);
    runFor(wait, 3000);
    wait.longPress(KeyProbe);
    choose(wait, 0);
    CHECK(wait.message() && !std::strcmp(wait.message(), "NOT SAVED: no space"));
    CHECK(std::count(std::begin(sim::fileArea), std::end(sim::fileArea), uint8_t(1)) == int64_t(sizeof sim::fileArea));
}
static void fileList() {
    App& app = freshApp("sine", true, 12);
    for (uint32_t i = 1; i <= 25; ++i) CHECK(store(fileKey(i, FileKind::Raw), noise(300, i)));
    app.press(KeyMenu);
    while (app.menu().item(app.menu().row) != MenuItem::OpenFiles) app.press(KeyDown);
    app.press(KeyOk);
    CHECK(app.menu().page == MenuPage::Files && app.menu().files == 9);
    for (int i = 0; i < 40; ++i) app.press(KeyDown);       // до самого старого и не дальше
    CHECK(app.selected() == fileKey(1, FileKind::Raw));
    for (int i = 0; i < 12; ++i) app.press(KeyUp);
    CHECK(app.selected() == fileKey(13, FileKind::Raw));
    app.press(KeyOk); app.press(KeyDown); app.press(KeyOk);
    CHECK(!load(fileKey(13, FileKind::Raw)).empty());      // только спросил
    app.press(KeyOk);
    CHECK(load(fileKey(13, FileKind::Raw)).empty() && app.menu().page == MenuPage::Files);
    CHECK(app.selected() == fileKey(12, FileKind::Raw));
    runFor(app, 300);
    CHECK(app.running() && app.acquisition().stats().records > 3);
    app.press(KeyOk); app.press(KeyOk);                    // внутри шум, а не запись
    CHECK(!app.viewing() && app.message() && std::strstr(app.message(), "damaged"));
    // Список не рвёт ленту.
    while (app.menu().open()) app.press(KeyMenu);
    setAcquire(app, Acquire::Peak);
    toTimebase(app, 20);
    runFor(app, 3000);
    const uint32_t before = app.shown().length;
    app.press(KeyMenu);
    while (app.menu().item(app.menu().row) != MenuItem::OpenFiles) app.press(KeyDown);
    app.press(KeyOk);
    for (int i = 0; i < 20; ++i) { app.press(KeyDown); runFor(app, 20); }
    CHECK(app.running() && app.shown().length > before && app.acquisition().stats().scanGaps == 0);
}
// Удаление с ПК: только названный файл, захват после него идёт дальше, ленту не рвёт, список на экране обновляется.
static void pcDeletesFiles() {
    const auto ask = [](App& app, uint32_t key, uint32_t wrong = 0) {
        FileInfo f;
        uint32_t crc = 0;
        files::list(key + 1, true, &f, 1, &crc);              // чужая сумма, если файла нет: всё равно ответит missing
        crc ^= wrong;
        for (int i = 0; i < 4; ++i) remoteBox.data[i] = uint8_t(crc >> i * 8);
        remoteBox.arg = key;
        remoteBox.cmd = uint32_t(remote::Cmd::Delete);
        remote::service(app, [](remote::Text&) {});
        CHECK(remoteBox.full == 2 && remoteBox.kind == uint32_t(remote::Kind::Text));
        const std::string r(reinterpret_cast<const char*>(const_cast<const uint8_t*>(remoteBox.data)), remoteBox.bytes);
        remoteBox.full = 0;
        return r;
    };
    App& app = freshApp("sine", true, 12);
    for (uint32_t i = 1; i <= 3; ++i) { CHECK(store(fileKey(i, FileKind::Raw), noise(9000, i))); CHECK(store(fileKey(i, FileKind::Png), noise(300, i))); }
    runFor(app, 300);
    CHECK(ask(app, fileKey(2, FileKind::Raw), 1) == "error=changed\n" && load(fileKey(2, FileKind::Raw)) == noise(9000, 2));
    CHECK(ask(app, fileKey(2, FileKind::Raw)) == "deleted=1\n");
    CHECK(load(fileKey(2, FileKind::Raw)).empty() && load(fileKey(2, FileKind::Png)) == noise(300, 2) && load(fileKey(3, FileKind::Raw)) == noise(9000, 3));
    CHECK(ask(app, fileKey(2, FileKind::Raw)) == "error=missing\n" && ask(app, 0) == "error=missing\n");
    const uint32_t before = app.acquisition().stats().records;
    runFor(app, 500);
    CHECK(app.running() && app.acquisition().stats().records > before + 3 && app.acquisition().stats().lostRecords == 0);
    app.press(KeyMenu);
    while (app.menu().item(app.menu().row) != MenuItem::OpenFiles) app.press(KeyDown);
    app.press(KeyOk);
    CHECK(app.menu().files == 5 && app.selected() == fileKey(3, FileKind::Raw));
    CHECK(ask(app, app.selected()) == "deleted=1\n");
    CHECK(app.menu().page == MenuPage::Files && app.menu().files == 4 && app.selected() == fileKey(3, FileKind::Png));
    app.press(KeyOk);                                         // меню файла, который сейчас исчезнет
    CHECK(app.menu().page == MenuPage::File && ask(app, fileKey(3, FileKind::Png)) == "deleted=1\n" && app.menu().page == MenuPage::Files);
    while (app.menu().open()) app.press(KeyMenu);
    toTimebase(app, kSlowestTriggered + 1);
    runFor(app, 2000);
    const uint32_t length = app.shown().length;
    CHECK(ask(app, fileKey(1, FileKind::Raw)) == "error=roll\n" && !load(fileKey(1, FileKind::Raw)).empty());
    runFor(app, 500);
    CHECK(app.shown().length > length && app.acquisition().stats().scanGaps == 0);
}
static std::string pcReset(App& app) {
    remoteBox.arg = 0;
    remoteBox.cmd = uint32_t(remote::Cmd::Reset);
    remote::service(app, [](remote::Text&) {});
    CHECK(remoteBox.full == 2 && remoteBox.kind == uint32_t(remote::Kind::Text));
    const std::string r(reinterpret_cast<const char*>(const_cast<const uint8_t*>(remoteBox.data)), remoteBox.bytes);
    remoteBox.full = 0;
    return r;
}
// Сброс с ПК оставляет то же, что Defaults в меню, за чем бы прибор ни застали.
static void pcResetIsDefaults() {
    const auto state = [](App& app) {
        const Settings& s = app.settings();
        const Scene& c = app.scene();
        std::string out;
        for (const int64_t v : {int64_t(app.timebase()), int64_t(app.range()), int64_t(app.mode()), app.levelUv(), int64_t(app.trigX()), int64_t(app.x10()),
                                int64_t(app.running()), int64_t(app.viewing()), int64_t(app.picture()), int64_t(app.menu().open()), int64_t(app.focus()),
                                int64_t(s.measures), int64_t(s.type), int64_t(s.cond), int64_t(s.widthNs), int64_t(s.noise), int64_t(s.holdoff),
                                int64_t(s.pretrigger), int64_t(s.light), int64_t(s.phosphor), int64_t(s.afterglow), int64_t(s.popup), int64_t(s.info),
                                int64_t(s.fast20), int64_t(s.average), int64_t(s.persist), int64_t(s.acquire), int64_t(s.whole), int64_t(s.aliasCheck),
                                int64_t(s.grid), int64_t(s.curve), int64_t(c.cursors), int64_t(c.cursorX[0]), int64_t(c.cursorY[0]), int64_t(c.ref != nullptr)})
            out += std::to_string(v) + " ";
        return out;
    };
    const auto spoil = [](App& app, int how) {
        runFor(app, 300);
        setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        setItem(app, MenuPage::Trigger, MenuItem::Type, 3);
        setItem(app, MenuPage::Trigger, MenuItem::Pretrigger, 2);
        setItem(app, MenuPage::Display, MenuItem::Reference, 1);
        app.press(KeyProbe); app.press(KeyCoupling); app.press(KeyUp); app.press(KeyTrig);
        toTimebase(app, 6);
        app.longPress(KeyOk);
        app.press(KeyRight); app.press(KeyDown);
        runFor(app, 300);
        if (how == 1) app.press(KeyRun);                      // STOP
        if (how == 2) { app.press(KeyAuto); runFor(app, 50); }   // середина автонастройки
        if (how == 3) { app.press(KeyMenu); app.press(KeyDown); app.press(KeyOk); }
        if (how == 4) { toSystem(app, MenuItem::Zero); app.press(KeyOk); runFor(app, 100); }   // середина подстройки нуля
        if (how == 5) { app.longPress(KeyProbe); runFor(app, 100); }   // вопрос, что сохранить
        if (how == 6) sim::keysDown = 1u << (KeyTrig - 1);
        runFor(app, 100);
    };
    std::string menu;
    {
        App& app = freshApp("square", false, 12);
        spoil(app, 0);
        CHECK(app.mode() == TrigMode::Normal && app.x10() && app.scene().cursors && app.settings().phosphor);
        app.longPress(KeyOk);
        toSystem(app, MenuItem::Defaults); app.press(KeyOk);
        runFor(app, 500);
        menu = state(app);
    }
    for (int how = 0; how < 7; ++how) {
        App& app = freshApp("square", false, 12);
        const int offset = app.calibration().offset;
        spoil(app, how);
        CHECK(pcReset(app) == "reset=1\n");
        runFor(app, 200);
        sim::keysDown = 0;                                    // зажатая кнопка после сброса уже ничего не сделает
        runFor(app, 300);
        CHECK(state(app) == menu && app.calibration().offset == offset && !sim::calWrites);
        const uint32_t before = app.acquisition().stats().records;
        runFor(app, 500);
        CHECK(app.acquisition().stats().records > before + 3 && app.running());
    }
    App& app = freshApp("sine", false, 12);                   // чужое в секторе настроек команда не стирает
    toTimebase(app, 8);
    runFor(app, 3000);
    scramble(sim::setSector);
    reboot(app);
    toTimebase(app, 9);
    runFor(app, 300);
    const int erases = sim::setErases;
    CHECK(pcReset(app) == "error=foreign\n");
    runFor(app, 3000);
    CHECK(app.timebase() == 9 && sim::setErases == erases);
}
// Нажатие с ПК не теряется и не сливается с соседним, как бы долго прибор ни был занят между опросами.
static void pcPressIsNotLost() {
    const auto service = [](App& app) { remote::service(app, [](remote::Text&) {}); };
    const auto push = [](Key k, uint32_t ms) { remoteBox.keyMask = 1u << (k - 1); remoteBox.keyMs = ms; };
    const auto gap = [](double ms) { sim::advance(uint64_t(ms * 120'000)); };
    for (double busy : {1.0, 15.0, 45.0, 300.0}) {
        App& app = freshApp("sine", false, 12);
        toTimebase(app, 8);
        runFor(app, 300);
        for (int i = 0; i < 6; ++i) {
            push(KeyRight, 40);
            int turns = 0;
            while (remoteBox.keyMs && turns < 400) { service(app); gap(busy); app.tick(); ++turns; }
            CHECK(turns < 400);
        }
        for (int i = 0; i < 100; ++i) { service(app); gap(busy); app.tick(); }
        CHECK(app.timebase() == 14);
    }
    App& app = freshApp("square", false, 12);                 // к зажатой кнопке добавляют вторую: первая не отпускается
    runFor(app, 300);
    const auto spin = [&](double ms) { for (const uint64_t end = hal::now() + uint64_t(ms * 120'000); hal::now() < end;) { app.tick(); service(app); } };
    push(KeyTrig, 5000);
    spin(300);
    CHECK(!remoteBox.keyMs);
    remoteBox.keyMask = 1u << (KeyTrig - 1) | 1u << (KeyUp - 1);
    remoteBox.keyMs = 80;
    spin(50);
    CHECK(!remoteBox.keyMs && app.levelUv() > 0);
    spin(500);
    CHECK(app.mode() == TrigMode::Auto);                      // короткого действия у TRIG не было
}
static void unsavedRecordIsAsked() {
    App& app = freshApp("square", true, 12);
    toTimebase(app, 8);
    runFor(app, 300);
    app.press(KeyRun);
    runFor(app, 500);
    app.longPress(KeyProbe);
    choose(app, 1);
    app.press(KeyRun);
    runFor(app, 300);
    app.press(KeyRun);
    runFor(app, 500);
    const auto was = points(app.shown());
    openNewest(app);
    CHECK(!app.viewing() && points(app.shown()) == was);   // спросил: в памяти несохранённая запись
    app.press(KeyOk);
    CHECK(app.viewing());
}
static void rareEventInNormal() {
    // Импульс один. Single хранит запись целиком, Normal возвращает окно экрана. С послесвечением хранить его негде: говорим сразу.
    for (int mode : {1, 2}) for (int tb : {5, 11}) for (bool map : {false, true}) {
        if (map && (mode == 2 || tb == 11)) continue;
        App& app = freshApp(nullptr, true, 12, 12);
        if (map) setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        sim::setSignal([](double t) { return t > 1.5 && t < 1.5 + 30e-6 ? 3.0 : 0.0; });
        toTimebase(app, tb);
        app.press(KeyOk); app.press(KeyOk);
        for (int i = 0; i < 25; ++i) app.press(KeyUp);
        for (int i = 0; i < mode; ++i) app.press(KeyTrig);
        runFor(app, 3000);
        CHECK(app.measurement().valid && app.measurement().max > 180);
        app.longPress(KeyProbe);
        runFor(app, 600);
        char v[24];
        app.menuValue(MenuItem::SaveRaw, v);
        CHECK(app.menu().page == MenuPage::Save && onScreen(app, "No record: use Single") == map);
        CHECK(std::strcmp(v, map ? "no record" : "") == 0);
        choose(app, 1);
        CHECK(files::nextNumber() == (map ? 1u : 2u));
    }
}
// Копия окна: каждая точка на своём месте, крайние значения не теряются, триггер не сдвигается.
static void keptWindowIsTrue() {
    for (Store store : {Store::Raw, Store::Packed, Store::Peak, Store::Hd}) for (uint32_t window : {15u, 750u, 3000u, 5000u, 7500u, 12'000u, 20'000u})
        for (int trigX : {0, 150, 299}) for (bool averaging : {false, true}) {
            Record r;
            r.store = store;
            r.capacity = storeCapacity(store);
            r.length = r.capacity - 100;
            if (window > r.length) continue;
            r.start = 5000;                                     // запись переходит через конец кольца
            r.period = 8;
            r.basePeriod = store == Store::Peak || store == Store::Hd ? 4 : 8;
            r.triggered = true;
            r.trigQ16 = int64_t(r.length / 2) * 65536 + 12'345;
            std::mt19937 random(window);
            for (uint32_t i = 0; i < r.length; ++i) {
                const uint32_t at = (r.start + i) % r.capacity, v = random() & 255;
                if (store == Store::Raw) hal::ring[at] = uint16_t(encodeRaw(uint8_t(v)) | 0x10);
                else if (store == Store::Packed) hal::store()[at] = uint8_t(v);
                else if (store == Store::Hd) hal::ring[hal::kSmallRing + at] = uint16_t(v * 16 + 5);
                else { hal::store()[2 * at] = uint8_t(v / 2); hal::store()[2 * at + 1] = uint8_t(v / 2 + 90); }
            }
            std::vector<std::pair<int, int>> was(r.length);
            for (uint32_t i = 0; i < r.length; ++i) r.span(i, was[i].first, was[i].second);
            const uint64_t spp = (uint64_t(window) << 16) / kWaveW;
            Kept kept;
            kept.keep(r, spp, trigX, averaging);
            CHECK(!kept.empty());
            const Record k = kept.restore();
            CHECK(kept.empty() && k.triggered && k.basePeriod == r.basePeriod && k.length <= k.capacity);
            const uint32_t group = k.period / r.period, room = averaging ? Kept::kBesideAverage : Kept::kBytes;
            const bool two = store == Store::Peak || store == Store::Hd;
            CHECK(k.length * (k.store == Store::Packed ? 1 : 2) <= room);
            if ((window + 9) * (two ? 2 : 1) <= room) CHECK(group == 1);          // помещается: без потерь
            else CHECK(k.length >= room / 2 * 3 / 4 || k.length >= 1000);         // нет: место зря не пустует
            CHECK(k.store == (store == Store::Hd ? Store::Hd : store == Store::Peak || group > 1 ? Store::Peak : Store::Packed));
            const int64_t shift = (r.trigQ16 - k.trigQ16 * group - int64_t(group - 1) * 32768 + 32768) >> 16;
            bool same = true;
            for (uint32_t i = 0; i < k.length; ++i) {
                int lo = 1 << 20, hi = 0, sum = 0, n = 0, a, b;
                for (uint32_t j = 0; j < group && size_t(shift + i * group + j) < was.size(); ++j) {
                    if (i + 1 == k.length && j && group > 1) break;               // последняя группа бывает неполной
                    const auto& p = was[size_t(shift + i * group + j)];
                    lo = std::min(lo, p.first); hi = std::max(hi, p.second); sum += p.first; ++n;
                }
                k.span(i, a, b);
                if (i + 1 == k.length && group > 1) continue;
                same &= store == Store::Hd ? a == sum / n : a == lo && b == hi;
            }
            CHECK(same);
            // Экран покрыт целиком.
            const int64_t left = k.trigQ16 - int64_t(trigX) * int64_t(spp) / group, right = left + int64_t(spp) * kWaveW / group;
            const int64_t wasLeft = r.trigQ16 - int64_t(trigX) * int64_t(spp);
            if (wasLeft >= 0) CHECK(left >= -32768);                              // триггер у края экрана: сама запись могла быть короче
            if (wasLeft + int64_t(spp) * kWaveW <= int64_t(r.length) << 16) CHECK(right <= int64_t(k.length) << 16);
        }
}
// Редкое событие в Normal: после STOP то же самое, что было на экране, можно листать, мерить и сохранить.
static void normalKeepsTheLastEvent() {
    static double width;
    for (Acquire acq : {Acquire::Normal, Acquire::Peak, Acquire::Hd}) for (int tb : {kFastest, 3, 6, 7, 9, 10, 11, 14}) for (bool averaging : {false, true}) for (bool fast : {false, true}) {
        if (fast && (tb > 6 || acq != Acquire::Normal)) continue;
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        const_cast<Settings&>(app.settings()).aliasCheck = false;
        setAcquire(app, acq);
        if (fast) setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        if (averaging) setItem(app, MenuPage::Display, MenuItem::Trace, 3);
        toTimebase(app, tb);
        levelTo(app, 1'000'000);
        width = double(timebaseNs(tb)) * 1e-9 * 2;                               // импульс в два деления
        static double at;
        at = 1e9;
        sim::setSignal([](double t) { return t >= at && t < at + width ? 3.0 : 0.0; });
        app.press(KeyTrig);
        runFor(app, 600);
        CHECK(app.running() && !app.inMemory());
        // На 20 млн/с одиночный импульс можно и пропустить: повторяем, пока не попадёт.
        const uint32_t before = app.acquisition().stats().records;
        for (int i = 0; i < 40 && app.acquisition().stats().records == before; ++i) {
            at = double(hal::now()) / hal::kCpuHz + 20e-3 + i * 37.3e-6;
            runFor(app, 40 + double(timebaseNs(tb)) * 60e-6);
        }
        CHECK(app.acquisition().stats().records == before + 1);
        runFor(app, 400);
        CHECK(app.running() && !app.inMemory());                                  // память уже ждёт следующее
        const Measurement seen = app.measurement();
        app.press(KeyRun);
        runFor(app, 1500 + double(timebaseNs(tb)) * 60e-6);
        const Record& r = app.shown();
        CHECK(!app.running() && app.inMemory() && app.timebase() == tb && r.triggered && !r.lost);
        CHECK(app.measurement().valid && std::abs(app.measurement().max - seen.max) <= 6 && std::abs(app.measurement().min - seen.min) <= 6);
        const double span = double(r.length) * r.period / 120;                   // мкс в записи: экран весь
        CHECK(span >= double(timebaseNs(tb)) / 1000 * 10 * 0.99);
        int lo, hi, after = 0, early = 0;
        const int64_t t = r.trigQ16 >> 16, dev = std::max<int64_t>(1, int64_t(timebaseNs(tb)) * 120 / 1000 / r.period);
        r.span(uint32_t(t + dev), lo, hi); after = lo;
        r.span(uint32_t(t - dev), lo, hi); early = hi;
        CHECK(after > 170 * 16 && early < 150 * 16);                              // фронт на своём месте
        app.press(KeyRight); app.press(KeyLeft);                                  // листается
        CHECK(app.inMemory());
        app.longPress(KeyProbe);
        runFor(app, 300);
        choose(app, 1);
        CHECK(files::nextNumber() == 2);
        if (!app.running()) continue;
        app.press(KeyRun);                                                        // и после сохранения оно ещё здесь
        runFor(app, 1500 + double(timebaseNs(tb)) * 60e-6);
        CHECK(!app.running() && app.inMemory() && app.measurement().max >= seen.max - 6);
        openNewest(app);                                                          // файл читается обратно
        app.press(KeyOk);
        CHECK(app.viewing() && app.measurement().max >= seen.max - 6);
    }
}
// Старое событие не должно выскочить там, где на экране уже другое.
static void keptEventIsNeverStale() {
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return t > 0.8 && t < 0.8 + 20e-6 ? 3.0 : 0.0; });
    toTimebase(app, 5);
    levelTo(app, 1'000'000);
    app.press(KeyTrig);
    runFor(app, 1500);
    CHECK(app.measurement().max > 180);
    app.press(KeyTrig);                                                           // Single ждёт своё событие, чужое ему не подставляем
    runFor(app, 500);
    app.press(KeyRun);
    runFor(app, 500);
    CHECK(!app.running() && !app.inMemory());
    app.press(KeyTrig);                                                           // Auto: на экране уже ровная линия
    runFor(app, 800);
    CHECK(app.measurement().max < 140);
    app.press(KeyTrig);
    runFor(app, 800);
    app.press(KeyRun);
    runFor(app, 800);
    CHECK(!app.running() && (!app.inMemory() || app.measurement().max < 140));
}
// Что бы ни делали, пока Normal ждёт, STOP возвращает то же событие в верном масштабе или честно ничего.
static void keptSurvivesTheWait() {
    enum Act { None, Range, Ground, Probe, Slower, Bit, Zero, Fast, Lost, Map, Test, File, Acts };
    static double at, volts, noisy;
    for (Acquire acq : {Acquire::Normal, Acquire::Hd}) for (int tb : {5, 11}) for (int act = 0; act < Acts; ++act) for (int shift : {0, 45}) {
        if (acq == Acquire::Hd && (tb == 5 || (act != None && act != Fast))) continue;
        if (shift && act != None && act != Slower) continue;
        if (act == Fast && tb == 5) continue;                                     // быстрая проверка бывает только на медленных
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        at = noisy = 1e9;
        volts = 3.0;
        static double width;
        width = double(timebaseNs(tb)) * 2e-9;
        sim::setSignal([](double t) { return t >= at && t < at + width ? volts : t >= noisy ? 0.95 + 0.95 * std::sin(6.283185307 * 1.0003e6 * t) : 0.0; });
        if (act == File) {                                                        // настоящий файл, чтобы открыть его потом
            runFor(app, 500);
            app.longPress(KeyProbe);
            runFor(app, 300);
            choose(app, 1);
            runFor(app, 300);
        }
        setAcquire(app, acq);
        toTimebase(app, tb);
        levelTo(app, 2'200'000);
        if (shift) {
            app.press(KeyOk);
            for (int i = 0; i < shift; ++i) app.press(KeyRight);
            app.press(KeyOk); app.press(KeyOk);
        }
        if (act == Lost) setItem(app, MenuPage::Display, MenuItem::Trace, 3);
        app.press(KeyTrig);
        runFor(app, 300);
        const auto fire = [&](double v) {
            volts = v;
            at = double(hal::now()) / hal::kCpuHz + 0.03;
            runFor(app, 300);
        };
        fire(act == Lost ? 3.0 : 2.6);                                            // прежнее событие: выскочить не должно
        fire(3.0);
        CHECK(app.running() && !app.inMemory());
        const auto top = [&] { return double(app.toUv(app.measurement().maxQ4 * 16)) / 1e6; };
        double want = 3.05;                                                       // вместе с шумом; цифры на экране после двух событий подряд могут быть и от первого
        int wantTb = tb;
        switch (act) {
            case Range: app.press(KeyDown); app.press(KeyDown); break;
            case Ground: app.press(KeyOk); for (int i = 0; i < 30; ++i) app.press(KeyDown); break;
            case Probe: {
                const int g = kRanges[app.range()].gain;
                want *= double(kUvPerCodeX10[g]) / kUvPerCode[g];
                app.press(KeyProbe);
                app.press(KeyDown);
                break;
            }
            case Slower: toTimebase(app, tb + 4); break;
            case Bit: toTimebase(app, wantTb = tb + 1); break;
            case Zero: toSystem(app, MenuItem::Zero); app.press(KeyOk); runFor(app, 3000); break;
            case Fast:
                noisy = 0;
                for (int i = 0; i < 6; ++i) { toTimebase(app, tb + 1); runFor(app, 150); toTimebase(app, tb); runFor(app, 150); }
                break;
            case Lost: sim::loseEvery = 500; fire(2.6); sim::loseEvery = 0; break;    // испорченный кадр события не вытесняет
            case Map: if (tb == 11) toTimebase(app, 5); setItem(app, MenuPage::Display, MenuItem::Trace, 2); runFor(app, 300);
                      setItem(app, MenuPage::Display, MenuItem::Trace, 4); break;
            case Test: openSelfTest(app); break;
            case File:
                runFor(app, 700);                                                 // о повторяющемся сигнале не спрашивает
                openNewest(app);
                CHECK(!app.viewing() && app.message());                          // событие пропадёт: спросил
                app.press(KeyOk);
                CHECK(app.viewing());
                app.press(KeyRun);
                toTimebase(app, tb);
                break;
            default: break;
        }
        runFor(app, 300);
        CHECK(app.running());
        while (app.menu().open()) app.press(KeyMenu);
        app.press(KeyRun);
        for (int i = 0; i < 20 && app.running(); ++i) runFor(app, 100);
        CHECK(!app.running());
        const bool gone = act == Map || act == Test || act == File;
        const Record& r = app.shown();
        const bool good = gone ? !app.inMemory()
            : app.inMemory() && r.triggered && !r.lost && app.timebase() == wantTb && std::fabs(top() / want - 1) < 0.04 && !app.measurement().periodic;
        if (!good) std::printf("  acquire %d tb %d act %d shift %d: memory %d tb %d top %.2f of %.2f periodic %d\n", int(acq), tb, act, shift, app.inMemory(), app.timebase(), top(), want, app.measurement().periodic);
        CHECK(good);
        if (act == None) {
            int blank = 0;
            for (const Column c : app.scene().view->col) blank += c.lo > c.hi;
            CHECK(blank <= 1);                                                    // сдвинутый экран тоже покрыт целиком
        }
    }
}
// Второе событие вскоре после первого: цифры реже кадров, но под новой кривой должны стать её собственными.
static void numbersFollowTheLastEvent() {
    static double at, volts;
    for (int trace : {0, 2, 3}) for (int tb : {5, 11}) for (int gap : {60, 120, 200}) {
        if (trace == 2 && gap == 60) continue;                                    // чаще 60 мс Persistence не рисует: на экране и кривая, и цифры первого
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        at = 1e9;
        static double width;
        width = double(timebaseNs(tb)) * 2e-9;
        sim::setSignal([](double t) { return t >= at && t < at + width ? volts : 0.0; });
        if (trace) setItem(app, MenuPage::Display, MenuItem::Trace, trace);
        toTimebase(app, tb);
        levelTo(app, 1'000'000);
        app.press(KeyTrig);
        runFor(app, 1500);
        const auto fire = [&](double v) { volts = v; at = double(hal::now()) / hal::kCpuHz + 5e-3; };
        const uint32_t before = app.acquisition().stats().records;
        fire(3.0);
        runFor(app, gap);
        fire(1.4);
        runFor(app, 700);
        CHECK(app.acquisition().stats().records == before + 2);
        const double real = double(app.toUv(app.measurement().maxQ4 * 16) - app.toUv(app.measurement().minQ4 * 16)) / 1e6;
        if (trace != 3 && (std::fabs(real - 1.4) > 0.25 || std::fabs(shownValue(app, "Vpp") - real) > 0.02)) std::printf("  trace %d tb %d gap %d: %.2f, on screen %.2f\n", trace, tb, gap, real, shownValue(app, "Vpp"));
        CHECK(trace == 3 ? real < 2.7 : std::fabs(real - 1.4) < 0.25);                 // с Average это среднее двух событий
        CHECK(std::fabs(shownValue(app, "Vpp") - real) < 0.02);
        if (!trace && tb == 11) CHECK(onScreen(app, "~"));                        // окно сжато, Rms по нему приблизительный
        int away = 0;                                                             // дорисовали один раз, а не каждые 250 мс
        for (int i = 0; i < 1500; ++i) { runFor(app, 1); away += app.acquisition().state() != Acquisition::State::Search; }
        if (away > 150) std::printf("  trace %d tb %d gap %d: not watching for %d ms\n", trace, tb, gap, away);
        CHECK(away <= 150);
    }
    // STOP, пока второе событие ещё рисуется.
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    at = 1e9;
    sim::setSignal([](double t) { return t >= at && t < at + 20e-6 ? volts : 0.0; });
    toTimebase(app, 5);
    levelTo(app, 1'000'000);
    app.press(KeyTrig);
    runFor(app, 1500);
    volts = 3.0;
    at = double(hal::now()) / hal::kCpuHz + 5e-3;
    runFor(app, 100);
    const uint32_t before = app.acquisition().stats().records;
    volts = 1.4;
    at = double(hal::now()) / hal::kCpuHz + 5e-3;
    for (int i = 0; i < 100 && app.acquisition().stats().records == before; ++i) runFor(app, 1);
    CHECK(app.inMemory());
    app.press(KeyRun);
    runFor(app, 1000);
    CHECK(!app.running() && std::fabs(shownValue(app, "Vpp") - 1.4) < 0.25);
}
// Подстройка нуля меряет сама себя. Под кривой события её цифр быть не должно, и само событие она не стирает.
static void zeroLeavesTheEvent() {
    static double at, width;
    for (int trace : {0, 2}) for (bool stopped : {false, true}) for (int tb : {5, 11}) {
        if (trace && (stopped || tb == 11)) continue;
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        at = 1e9;
        width = double(timebaseNs(tb)) * 2e-9;
        sim::setSignal([](double t) { return t >= at && t < at + width ? 3.0 : 0.0; });
        if (trace) setItem(app, MenuPage::Display, MenuItem::Trace, trace);
        toTimebase(app, tb);
        levelTo(app, 1'000'000);
        app.press(KeyTrig);
        runFor(app, 800);
        at = double(hal::now()) / hal::kCpuHz + 0.01;
        runFor(app, 600);
        if (stopped) { app.press(KeyRun); runFor(app, 600); CHECK(!app.running() && app.inMemory()); }
        toSystem(app, MenuItem::Zero);
        app.press(KeyOk);
        runFor(app, 5000);
        while (app.menu().open()) app.press(KeyMenu);
        runFor(app, 3000);
        CHECK(app.running() && !app.inMemory());
        if (trace) { CHECK(!app.measurement().valid); continue; }                 // мерить нечего: прочерк, а не чужие цифры
        const double vpp = shownValue(app, "Vpp");
        if (std::fabs(vpp - 3.05) > 0.2) std::printf("  stopped %d tb %d: Vpp %.2f\n", stopped, tb, vpp);
        CHECK(std::fabs(vpp - 3.05) < 0.2);
        app.press(KeyRun);
        for (int i = 0; i < 30 && app.running(); ++i) runFor(app, 100);
        CHECK(app.inMemory() && app.shown().triggered && std::fabs(shownValue(app, "Vpp") - 3.05) < 0.2);
    }
}
// Лента, STOP, Normal без событий: STOP возвращает конец ленты на весь экран, и второй раз тоже.
static void tapeComesBackWhole() {
    for (Acquire acq : {Acquire::Normal, Acquire::Peak, Acquire::Hd}) for (int tb : {17, kSlowestTriggered}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) { return 1.0 + 0.8 * std::sin(6.283185307 * t); });
        setAcquire(app, acq);
        toTimebase(app, tb);
        app.press(KeyOk); app.press(KeyOk);
        for (int i = 0; i < 100; ++i) app.press(KeyUp);                          // уровень выше сигнала
        app.press(KeyOk);
        runFor(app, 12 * double(timebaseNs(tb)) * 1e-6);
        app.press(KeyRun);
        runFor(app, 300);
        CHECK(!app.running() && app.inMemory());
        const std::vector<Column> was(app.scene().view->col.begin(), app.scene().view->col.end());
        app.press(KeyTrig);
        for (int again = 0; again < 2; ++again) {
            if (!app.running()) app.press(KeyRun);
            runFor(app, 300);
            CHECK(app.running() && !app.inMemory());
            app.press(KeyRun);
            for (int i = 0; i < 200 && app.running(); ++i) runFor(app, 100);
            CHECK(!app.running() && app.inMemory());
            int blank = 0, off = 0;
            for (int x = 0; x < kWaveW; ++x) {
                const Column& c = app.scene().view->col[x];
                blank += c.lo > c.hi;
                off += c.lo <= c.hi && (c.lo > was[x].hi + 48 || c.hi < was[x].lo - 48);
            }
            if (blank > 2 || off) std::printf("  acquire %d tb %d: blank %d, off %d\n", int(acq), tb, blank, off);
            CHECK(blank <= 2 && !off);
        }
    }
}
// Редкие пути прошлого события: развёртку сменили, пока кадр ещё рисуется, между событием и STOP была лента,
// окно лежит рядом со средним, а быстрый сигнал появился раньше, чем досчитаны цифры.
static void keptOnRarePaths() {
    static double at, noisy, width;
    const auto begin = [](int tb) -> App& {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        at = noisy = 1e9;
        width = double(timebaseNs(tb)) * 2e-9;
        sim::setSignal([](double t) { return t >= at && t < at + width ? 3.0 : t >= noisy ? 0.7 + 0.7 * std::sin(6.283185307 * 1.0003e6 * t) : 0.0; });
        toTimebase(app, tb);
        levelTo(app, 2'200'000);
        app.press(KeyTrig);
        runFor(app, 600);
        return app;
    };
    const auto fire = [] { at = double(hal::now()) / hal::kCpuHz + 0.01; };
    const auto halt = [](App& app) {
        app.press(KeyRun);
        for (int i = 0; i < 150 && app.running(); ++i) runFor(app, 100);
        CHECK(!app.running());
    };
    {
        App& app = begin(7);
        const uint32_t before = app.acquisition().stats().records;
        fire();
        for (int i = 0; i < 200 && app.acquisition().stats().records == before; ++i) runFor(app, 1);
        CHECK(app.inMemory());                                                    // ещё рисуется
        app.press(KeyLeft);
        runFor(app, 600);
        CHECK(app.running() && !app.inMemory() && app.timebase() == 6);
        halt(app);
        app.press(KeyRight);                                                      // на прежней развёртке экран полон
        runFor(app, 300);
        int blank = 0;
        for (const Column c : app.scene().view->col) blank += c.lo > c.hi;
        CHECK(app.inMemory() && app.timebase() == 7 && blank <= 1);
    }
    {
        App& app = begin(11);
        fire();
        runFor(app, 600);
        toTimebase(app, 19);
        app.press(KeyTrig); app.press(KeyTrig);                                   // Auto: лента
        runFor(app, 3000);
        CHECK(app.running() && app.measurement().max < 140);
        app.press(KeyTrig);
        runFor(app, 300);
        halt(app);
        CHECK(!app.inMemory() || !app.shown().triggered);
    }
    for (bool normal : {false, true}) {
        static std::vector<Column> want;
        App& app = withoutPopup(freshApp("square", true, 8, 8));
        setItem(app, MenuPage::Display, MenuItem::Trace, 4);
        toTimebase(app, 11);
        runFor(app, 500);
        app.press(KeyHalf);
        if (normal) app.press(KeyTrig);
        runFor(app, 4000);
        CHECK(app.averaged() >= 16);
        const auto& col = app.scene().view->col;
        if (!normal) { want.assign(col.begin(), col.end()); continue; }
        int off = 0;
        for (int x = 0; x < kWaveW; ++x) off += std::abs(col[x].lo - want[x].lo) > 64 || std::abs(col[x].hi - want[x].hi) > 64;
        if (off > 12) std::printf("  average beside the window: %d columns off\n", off);
        CHECK(off <= 12);                                                         // сами фронты могут сдвинуться на столбец
    }
    {
        App& app = begin(11);
        fire();
        runFor(app, 80);
        fire();                                                                   // цифры второго ещё не посчитаны
        runFor(app, 50);
        noisy = 0;
        for (Key k : {KeyUp, KeyDown, KeyUp, KeyDown}) { app.press(k); runFor(app, 45); }
        runFor(app, 1000);
        CHECK(app.running() && !app.inMemory());
        CHECK(app.measurement().valid && !app.measurement().periodic);
    }
}
static void toFile(App& app, MenuItem what) {              // новейший файл, пункт его меню
    while (app.menu().open()) app.press(KeyMenu);
    app.press(KeyMenu);
    while (app.menu().item(app.menu().row) != MenuItem::OpenFiles) app.press(KeyDown);
    app.press(KeyOk); app.press(KeyOk);
    for (int i = 0; i < 4 && app.menu().item(app.menu().row) != what; ++i) app.press(KeyDown);
}
static void filesSpareTheRoll() {
    for (int acquire : {0, 1, 2}) {
        App& app = freshApp("slow", true, 12);
        runFor(app, 300);
        app.longPress(KeyProbe);
        runFor(app, 600);
        choose(app, 1);
        CHECK(files::nextNumber() == 2);
        if (acquire) setAcquire(app, Acquire(acquire));
        toTimebase(app, kSlowestTriggered + 1);
        runFor(app, 4000);
        const uint32_t before = app.shown().length;
        toFile(app, MenuItem::DeleteFile);
        app.press(KeyOk); app.press(KeyOk);
        CHECK(app.message() && !std::strcmp(app.message(), "Press STOP first"));
        toFile(app, MenuItem::OpenFile);
        app.press(KeyOk);                                  // только спросил
        CHECK(!app.viewing() && app.running() && app.message() && std::strstr(app.message(), "lose record"));
        runFor(app, 300);
        CHECK(app.shown().length > before && app.acquisition().stats().scanGaps == 0 && files::nextNumber() == 2);
        app.press(KeyOk);
        CHECK(app.viewing());
        toFile(app, MenuItem::DeleteFile);                 // остановлен: можно
        app.press(KeyOk); app.press(KeyOk);
        CHECK(files::nextNumber() == 1);
    }
}
static void fileKeepsItsVolts() {
    App& app = freshApp("dc", true, 12);
    app.press(KeyOk); app.press(KeyLeft); app.press(KeyLeft); app.press(KeyOk); app.press(KeyOk);   // своя точка запуска не в центре
    runFor(app, 3000);
    CHECK(app.trigX() != kWaveW / 2);
    app.press(KeyRun);
    runFor(app, 500);
    const int own = app.trigX();
    app.longPress(KeyProbe);
    choose(app, 1);
    Calibration c = loadCalibration();
    for (auto& v : c.volts) v = 100;                       // с тех пор прибор перекалибровали на 10%
    c.probe = 50;
    CHECK(saveCalibration(c));
    reboot(app);
    runFor(app, 300);
    openNewest(app);
    runFor(app, 300);
    auto mean = [&] { return double(app.toUv(int(app.measurement().meanQ8))) / 1e6; };
    const double was = mean();
    CHECK(app.viewing() && std::fabs(was - 1) < 0.05);
    app.press(KeyProbe);
    CHECK(std::fabs(mean() / was - 10) < 0.01);
    app.press(KeyProbe);
    CHECK(mean() == was);
    const int writes = sim::calWrites;
    toSystem(app, MenuItem::Volts);
    app.press(KeyRight);
    app.press(KeyMenu);
    runFor(app, 300);
    CHECK(app.viewing() && mean() == was && sim::calWrites == writes && app.calibration().volts[kRanges[app.range()].gain] == 100);
    while (app.menu().open()) app.press(KeyMenu);
    app.press(KeyOk); app.press(KeyLeft); app.press(KeyLeft);
    app.longPress(KeyHalf);                                // двигали файл, а не свою точку запуска
    app.press(KeyRun);
    CHECK(app.trigX() == own);
}
static void savedOverTheList() {
    App& app = freshApp("sine", true, 12);
    CHECK(store(fileKey(1, FileKind::Raw), noise(300, 1)));
    runFor(app, 300);
    app.press(KeyMenu);
    while (app.menu().item(app.menu().row) != MenuItem::OpenFiles) app.press(KeyDown);
    app.press(KeyOk);
    runFor(app, 500);                                      // кнопку держат полсекунды, захват уже идёт
    app.longPress(KeyProbe);
    runFor(app, 600);
    choose(app, 1);
    CHECK(app.menu().page == MenuPage::Files && app.menu().files == 2 && app.selected() == fileKey(2, FileKind::Raw) && app.running());
    CHECK(onScreen(app, "Saved 2 Raw"));
}
static void settingsDoNotBreakWaiting() {
    // Сменили настройки и ждём одиночный импульс. Когда бы он ни пришёл, доля 100% не должна врать.
    static double at;
    for (bool full : {false, true}) for (int i = 0; i < 6; ++i) {
        App& app = freshApp(nullptr, false, 12);
        at = 1e9;
        sim::setSignal([](double t) { return t > at && t < at + 20e-6 ? 3.0 : 0.0; });
        if (full) {                                        // места нет: перед ожиданием ещё и стирание
            Saved v;
            SettingsStore s;
            s.begin(v);
            while (sim::setSector[63 * 64] == 0xFF) { v.levelUv += 1000; s.offer(v); s.flush(); while (s.working()) { sim::advance(120'000); s.step(); } }
            reboot(app);
        }
        const int writes = sim::setPrograms, erases = sim::setErases;
        toTimebase(app, 8);
        app.press(KeyOk); app.press(KeyOk);
        for (int k = 0; k < 25; ++k) app.press(KeyUp);
        app.press(KeyTrig); app.press(KeyTrig);
        const double from = double(hal::now()) / hal::kCpuHz;
        at = from + 1.95 + i * 5e-2;                       // раньше запись была через 2,1 с
        runFor(app, 1500);
        CHECK(app.watchShown() == 100 && sim::setPrograms == writes + 1 && sim::setErases == erases + full);
        runFor(app, 1200);
        CHECK(!app.running() && app.inMemory());
        CHECK(sim::setPrograms == writes + 1);
        reboot(app);
        CHECK(app.timebase() == 8 && app.mode() == TrigMode::Single);
    }
    App& app = freshApp("dc", false, 12);                  // флеш не пишет: ожидание всё равно начнётся
    sim::flashBroken = true;
    toTimebase(app, 8);
    app.press(KeyTrig); app.press(KeyTrig);
    runFor(app, 2500);
    CHECK(app.running() && app.watchShown() == 100);
}
static void persistenceWatchesAllTheTime() {
    // Кольцо с картой яркости короткое. Мелкими кусками поиск за 15 млн/с не успевает, и прибор видел 58% времени.
    static double at, width;
    for (int busy : {0, 1}) for (int tb : {2, 5, 7}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        at = 1e9;
        width = double(timebaseNs(tb)) * 1e-9;
        static double until;
        until = busy ? 1e9 : 0;                            // сначала частые фронты: после них поиск должен снова ускориться
        sim::setSignal([](double t) { return t < until ? (std::fmod(t * 1e6, 1.0) < 0.5 ? 3.0 : 0.0) : t >= at && t < at + width ? 3.0 : 0.0; });
        setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        toTimebase(app, tb);
        levelTo(app, 1'500'000);
        app.press(KeyTrig);
        runFor(app, 500);
        until = 0;
        runFor(app, 6000);
        const uint32_t before = app.acquisition().stats().records, gaps = app.acquisition().stats().scanGaps;
        if (app.watchShown() != 100) std::printf("  busy %d tb %d: watching %d%%\n", busy, tb, app.watchShown());
        CHECK(app.watchShown() == 100);
        for (int i = 0; i < 10; ++i) {
            at = double(hal::now()) / hal::kCpuHz + 5e-3;
            runFor(app, 700 + i * 13);
        }
        CHECK(app.acquisition().stats().records == before + 10 && app.acquisition().stats().scanGaps == gaps);
    }
}
static void damagedRecordsAreRefused() {
    // Файл цел, но внутри чепуха: любое поле заголовка может быть любым.
    App& app = freshApp("sine", true, 12);
    runFor(app, 300);
    app.press(KeyRun);
    runFor(app, 300);
    CaptureInfo c;
    bool spoiled;
    int opened = 0;
    for (uint32_t i = 0; i < 300; ++i) {
        c = {};
        c.rec = app.shown();
        c.uvPerCode = 1000; c.tb = 11; c.range = 3; c.gain = 2;
        const auto j = noise(16, i);
        const int32_t wild = int32_t(j[0] | j[1] << 8 | j[2] << 16 | uint32_t(j[3]) << 24);
        switch (i % 10) {
            case 0: c.rec.period = uint32_t(wild); break;
            case 1: c.rec.basePeriod = uint32_t(wild); break;
            case 2: c.rec.trigQ16 = int64_t(wild) * 65536; break;
            case 3: c.tb = j[0]; break;
            case 4: c.range = j[0]; break;
            case 5: c.gain = j[0]; break;
            case 6: c.ground = int16_t(wild); break;
            case 7: c.groundPx = int16_t(wild); break;
            case 8: c.uvPerCode = wild; break;
            default: c.trigX = wild; break;
        }
        const uint32_t key = fileKey(500 + i % 4, FileKind::Raw);
        files::erase(key);
        { FileWriter w(key); saveCapture(w, c, 1); CHECK(w.commit()); }
        FileReader r;
        CaptureInfo d;
        CHECK(r.open(key));
        const bool ok = loadCapture(r, d, spoiled);
        CHECK(ok || !spoiled);                             // негодный заголовок не стоит записи в памяти
        opened += ok;
        if (ok) CHECK(d.rec.length == c.rec.length && d.tb < kTimebases && d.range < kRangeCount);
    }
    CHECK(opened > 30 && opened < 200);
}

// ---------------------------------------------------------------- вид линии

static void curveStyles() {
    for (const char* signal : {"sine1m", "square"}) for (int tb : {kFastest, 0, 1, 2}) for (int phosphor : {0, 1}) {
        App& app = freshApp(signal, true, 12);
        if (phosphor) setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        runFor(app, 500);
        app.press(KeyHalf);                                // уровень на середину: фронт посреди экрана
        toTimebase(app, tb);
        runFor(app, 500);
        app.press(KeyRun);
        runFor(app, 300);
        CHECK(app.settings().curve == Curve::Splines && app.scene().time.sppQ16 < 65536);
        const auto splines = app.view();
        setItem(app, MenuPage::Display, MenuItem::Curve, 1);
        settle(app);
        const auto lines = app.view();
        setItem(app, MenuPage::Display, MenuItem::Curve, 1);
        settle(app);
        const auto dots = app.view();
        CHECK(app.settings().curve == Curve::Dots && dots.dot > 0 && !lines.dot && !splines.dot && (app.scene().map != nullptr) == bool(phosphor));
        const Record& r = app.shown();
        const double spp = double(app.scene().time.sppQ16) / 65536;
        std::vector<int> at(kWaveW, -1);                   // какая выборка в каком столбце, посчитано независимо
        int inside = 0;
        for (uint32_t i = 0; i < r.length; ++i) {
            const double x = (double(i) - double(r.trigQ16) / 65536) / spp + app.trigX();
            if (x >= 0 && x < kWaveW) { at[size_t(x)] = int(i); ++inside; }
        }
        CHECK(inside > (tb < 0 ? 9 : 20));
        int shown = 0;
        for (int x = 0; x < kWaveW; ++x) {
            const Column d = dots.col[x], l = lines.col[x];
            shown += d.lo <= d.hi;
            CHECK((d.lo <= d.hi) == (at[size_t(x)] >= 0));
            if (at[size_t(x)] < 0) continue;
            const int q = r.q4(uint32_t(at[size_t(x)]));
            CHECK(d.lo == q && d.hi == q && l.lo <= q && l.hi >= q);
        }
        CHECK(shown == inside);
        // Прямая не выходит за соседние выборки, а сплайн у крутого фронта рисует выброс, которого не мерили.
        int lo = 9999, hi = 0, over = 0;
        for (uint32_t i = 0; i < r.length; ++i) { lo = std::min(lo, r.q4(i)); hi = std::max(hi, r.q4(i)); }
        for (int x = 0; x < kWaveW; ++x) {
            CHECK(lines.col[x].lo >= lo && lines.col[x].hi <= hi);
            over = std::max(over, int(splines.col[x].hi) - hi);
        }
        if (!std::strcmp(signal, "square")) CHECK(over > 16);
        // На экране между точками пусто.
        app.press(KeyDown); app.press(KeyUp);
        settle(app);
        const auto screen = picture();
        int lit = 0;
        for (int x = 0; x < kWaveW; ++x) {
            bool near = false;
            for (int k = std::max(0, x - 1); k <= std::min(kWaveW - 1, x + 1); ++k) near |= at[size_t(k)] >= 0;
            bool any = false;
            for (int y = 60; y < 200; ++y) any |= screen[size_t((kFieldY + y - 20) * 320 + kFieldX + x)] == kDark.trace;
            lit += any;
            CHECK(near || !any);
        }
        CHECK(lit > (tb < 0 ? 8 : 15));
    }
    // Где точек больше, чем столбцов, вид ничего не меняет.
    App& app = freshApp("square", true, 12);
    toTimebase(app, 11);
    runFor(app, 300);
    app.press(KeyRun);
    runFor(app, 300);
    settle(app);
    const auto was = picture();
    for (int i = 0; i < 2; ++i) {
        setItem(app, MenuPage::Display, MenuItem::Curve, 1);
        settle(app);
        CHECK(picture() == was);
    }
}
static void dotsFillThePhosphor() {
    // Запуск попадает в разные места между выборками, поэтому точки за много захватов рисуют форму целиком.
    App& app = freshApp("sine1m", true, 12);
    setItem(app, MenuPage::Display, MenuItem::Trace, 2);
    setItem(app, MenuPage::Display, MenuItem::Persist, 2);
    setItem(app, MenuPage::Display, MenuItem::Curve, 2);
    toTimebase(app, 0);
    runFor(app, 3000);
    CHECK(app.scene().map != nullptr);
    int columns = 0, lit = 0, far = 0;
    const Vertical& v = app.scene();
    const double perPx = double(kTimebaseNs[0]) * kDivsX / kWaveW * 1e-9;
    const double px = 1e6 / kUvPerCode[kRanges[app.range()].gain] * v.pxPerCodeQ12 / 4096;
    for (int x = 0; x < kWaveW; ++x) {
        bool any = false;
        const double y = v.groundY - px * std::sin(6.283185307 * 1e6 * (x + 0.5 - app.trigX()) * perPx);
        for (int row = 0; row < kWaveH; ++row) {
            if (!app.phosphor().level(x, row)) continue;
            any = true;
            ++lit;
            far += std::fabs(row - y) > 6;
        }
        columns += any;
    }
    std::printf("  dots: %d columns of %d, %d pixels, %d far\n", columns, kWaveW, lit, far);
    CHECK(columns > 250 && far < lit / 50);
}
static void curveKeepsThePhosphor() {
    // Смена вида не выбрасывает накопленное: карта живёт до первого захвата в новом виде.
    auto lit = [](const App& app) {
        int n = 0;
        for (int x = 0; x < kWaveW; ++x) for (int y = 0; y < kWaveH; ++y) n += app.phosphor().level(x, y) > 0;
        return n;
    };
    for (int tb : {0, 2, 4, 6}) for (bool stopped : {true, false}) {
        // Меандр виден полторы секунды, затем тишина: в Normal новых захватов нет.
        App& app = freshApp(nullptr, true, 12);
        sim::setSignal([](double t) { return t < 1.5 && std::fmod(t, 50e-6) < 15e-6 ? 3.0 : 0.0; });
        setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        setItem(app, MenuPage::Display, MenuItem::Persist, 2);
        runFor(app, 200);
        app.press(KeyHalf);
        app.press(KeyTrig);
        toTimebase(app, tb);
        runFor(app, 2500);
        if (stopped) app.press(KeyRun);
        runFor(app, 1500);
        const int before = lit(app);
        CHECK(before > 300 && app.scene().map && app.running() == !stopped);
        for (int i = 0; i < 2; ++i) {
            setItem(app, MenuPage::Display, MenuItem::Curve, 1);
            runFor(app, 300);
            CHECK(app.scene().map && lit(app) == before);
        }
    }
    // Новый захват: от сплайнов в карте Dots ничего не остаётся, а где вид не важен, накопленное цело.
    for (int tb : {0, 5}) {
        App& app = freshApp(nullptr, true, 12);            // размах меняется: след прежнего есть только в накопленном
        sim::setSignal([](double t) { return std::fmod(t, 50e-6) < 15e-6 ? (t < 1.2 ? 3.0 : 2.2) : 0.0; });
        setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        setItem(app, MenuPage::Display, MenuItem::Persist, 2);
        runFor(app, 300);
        app.press(KeyHalf);
        toTimebase(app, tb);
        runFor(app, 1500);
        const int before = lit(app);
        setItem(app, MenuPage::Display, MenuItem::Curve, 2);
        runFor(app, 1500);
        CHECK(app.scene().map && (tb ? lit(app) >= before : lit(app) < before));
    }
}
static void curveIsOnlyDrawing() {
    // Смена вида не перезапускает ни ожидание события, ни ленту, и переживает выключение.
    App& wait = freshApp("dc", true, 12);
    toTimebase(wait, 8);
    wait.press(KeyTrig); wait.press(KeyTrig);
    runFor(wait, 4000);
    const auto records = wait.acquisition().stats().records;
    for (int i = 0; i < 2; ++i) { setItem(wait, MenuPage::Display, MenuItem::Curve, 1); runFor(wait, 1200); }
    CHECK(wait.running() && wait.watchShown() == 100 && wait.acquisition().stats().records == records);
    runFor(wait, 3000);
    reboot(wait);
    CHECK(wait.settings().curve == Curve::Dots);

    App& tape = freshApp("slow");
    toTimebase(tape, 20);
    runFor(tape, 4000);
    const uint32_t before = tape.shown().length;
    setItem(tape, MenuPage::Display, MenuItem::Curve, 1);
    runFor(tape, 500);
    CHECK(tape.shown().length > before && tape.acquisition().stats().scanGaps == 0);
}

// ---------------------------------------------------------------- языки

static void russianText() {
    CHECK(!std::strcmp("АЯаяЁё Raw 1"_ru, "\x80\x9F\xA0\xBF\xC0\xC1 Raw 1"));
    App& app = freshApp("sine", true, 12);
    CHECK(!gRussian && !std::strcmp(Menu::label(MenuItem::Language), "Language"));
    toSystem(app, MenuItem::Language);
    app.press(KeyRight);
    CHECK(gRussian && !std::strcmp(Menu::label(MenuItem::Language), "Language"));   // пункт узнаётся на любом языке
    CHECK(!std::strcmp(app.menu().title(), "Система"_ru));
    while (app.menu().open()) app.press(KeyMenu);
    runFor(app, 5000);
    gRussian = false;
    reboot(app);
    CHECK(gRussian && app.settings().russian);
    toSystem(app, MenuItem::Defaults);
    app.press(KeyOk);
    CHECK(gRussian && app.message() && !std::strcmp(app.message(), "Настройки сброшены"_ru));
    freshApp("sine");
    CHECK(!gRussian);
}
static void popupShowsTheValue() {
  for (const PopupSize size : {PopupSize::Small, PopupSize::Large}) {
    App& app = freshApp("sine", true, 12);
    if (size == PopupSize::Large) setItem(app, MenuPage::Display, MenuItem::Popup, 1);
    const bool small = size == PopupSize::Small;
    // Название стоит в окне всегда, а на плашке только у слов: число с единицей понятно и так.
    auto shows = [&](const char* text, const char* caption, bool named = false) {
        runFor(app, 100); drawn(app);
        const Popup* p = app.popup();
        return p && p->small == small && !std::strcmp(p->value, text) && !std::strcmp(p->caption, small && !named ? "" : caption) && wholeFrame(app);
    };
    runFor(app, 500);
    CHECK(!app.popup());
    app.press(KeyUp);
    CHECK(shows("500mV/div", "Sensitivity"));
    app.press(KeyRight);
    CHECK(shows("2ms/div", "Timebase"));
    app.press(KeyProbe);
    CHECK(shows("X10", "Probe"));
    app.press(KeyCoupling);
    CHECK(shows("AC", "Input", true));
    app.press(KeyTrig);
    CHECK(shows("NORMAL", "Trigger mode", true));
    runFor(app, 1200);
    drawn(app);
    CHECK(!app.popup());                                   // само исчезло
    app.press(KeyUp);
    app.press(KeyMenu);
    runFor(app, 100); drawn(app);
    CHECK(!app.popup());                                   // меню окно закрывает
    while (app.menu().open()) app.press(KeyMenu);
    setItem(app, MenuPage::Display, MenuItem::Popup, small ? 2 : 1);
    app.press(KeyUp);
    runFor(app, 100); drawn(app);
    CHECK(app.settings().popup == PopupSize::Off && !app.popup());
    sim::keysDown = 1u << (KeyTrig - 1); runFor(app, 400);
    CHECK(!app.popup());                                   // и подсказки о зажатой кнопке нет
    sim::keysDown = 0; runFor(app, 50);
  }
}
static void popupFits() {
    for (int russian : {0, 1}) for (int large : {0, 1}) {
        App& app = freshApp("sine", true, 12);
        if (large) setItem(app, MenuPage::Display, MenuItem::Popup, 1);
        if (russian) { toSystem(app, MenuItem::Language); app.press(KeyRight); while (app.menu().open()) app.press(KeyMenu); }
        auto check = [&] {
            app.tick(); drawn(app);
            const Popup* p = app.popup();
            CHECK(p && p->x > kFieldX && p->x + p->w < kFieldX + kWaveW && std::strlen(p->value) < sizeof p->value);
        };
        for (int probe = 0; probe < 2; ++probe) {
            app.press(KeyProbe); check();
            for (Key k : {KeyDown, KeyUp}) for (int i = 0; i < kRangeCount; ++i) { app.press(k); check(); }
            for (Key k : {KeyLeft, KeyRight}) for (int i = 0; i < kTimebases; ++i) { app.press(k); check(); }
            app.press(KeyOk); app.press(KeyOk);            // уровень и тип триггера
            for (int type = 0; type < 5; ++type) {
                app.press(KeyRight); check();
                for (int i = 0; i < 45; ++i) { app.press(KeyDown); check(); }
                for (int i = 0; i < 45; ++i) app.press(KeyUp);
            }
            app.press(KeyOk);
        }
    }
}
// Окно не мешает ловить: импульс сразу после нажатия, под окном и после него. Пока окно видно, «вижу 100%» не пишем.
static void popupKeepsSearching() {
    static double at;
    enum { EnterSingle, KeyInSingle, KeyInNormal, KeyAfterEvent };
    for (int tb : {6, 7, 9}) for (int kind : {EnterSingle, KeyInSingle, KeyInNormal, KeyAfterEvent}) for (double wait : {100.0, 500.0, 900.0, 1150.0}) for (int large : {0, 1}) {
        App& app = freshApp(nullptr, true, 12);
        if (large) setItem(app, MenuPage::Display, MenuItem::Popup, 1);
        at = 1e9;
        sim::setSignal([](double t) { return t >= at && t < at + 2e-6 ? 3.0 : 0.0; });
        toTimebase(app, tb);
        app.press(KeyOk); app.press(KeyOk);
        for (int i = 0; i < 20; ++i) app.press(KeyUp);
        runFor(app, 1500);
        app.press(KeyTrig);
        if (kind == EnterSingle || kind == KeyInSingle) app.press(KeyTrig);
        if (kind != EnterSingle) {
            runFor(app, 3000);
            CHECK(app.watchShown() == 100);
            if (kind == KeyAfterEvent) { at = double(hal::now()) / hal::kCpuHz + 0.01; runFor(app, 110); }
            app.press(KeyUp);
        }
        const uint32_t before = app.acquisition().stats().records;
        at = double(hal::now()) / hal::kCpuHz + wait / 1000;
        bool caught = false, promised = false;
        int idle = 0;
        for (int i = 0; i < 1300; ++i) {
            runFor(app, 1);
            caught |= app.acquisition().stats().records > before;
            const auto st = app.acquisition().state();
            if (!caught) idle += st != Acquisition::State::Search && st != Acquisition::State::Tail;
            promised |= !caught && app.popup() && !app.drawing() && app.watchShown() >= 0;
        }
        CHECK(caught && !promised);
        CHECK(idle < 100);                                 // перерисовка после нажатия и одно стирание
        if (!(caught && !promised && idle < 100)) std::printf("  tb %d, case %d, pulse at %.0f ms: caught %d, promised %d, idle %d ms\n", tb, kind, wait, caught, promised, idle);
    }
}
// Первое событие после тишины убирает надпись «вижу 100%». Поле при этом рисуется один раз, как и на следующих:
// на приборе второе рисование съедало импульс, который пришёл через 80 мс.
static void firstEventDrawsOnce() {
    static double at;
    App& app = freshApp(nullptr, true, 12);
    at = 1e9;
    sim::setSignal([](double t) { return t >= at && t < at + 2e-6 ? 3.0 : 0.0; });
    toTimebase(app, 6);
    app.press(KeyOk); app.press(KeyOk);
    for (int i = 0; i < 20; ++i) app.press(KeyUp);
    runFor(app, 1500);
    app.press(KeyTrig);
    runFor(app, 3000);
    CHECK(app.watchShown() == 100);
    int away[3] = {};
    for (int& ms : away) {
        const uint32_t before = app.acquisition().stats().records;
        at = double(hal::now()) / hal::kCpuHz + 0.02;
        for (int i = 0; i < 300; ++i) {
            runFor(app, 1);
            const auto st = app.acquisition().state();
            ms += app.acquisition().stats().records > before && st != Acquisition::State::Search && st != Acquisition::State::Tail;
        }
        CHECK(app.acquisition().stats().records == before + 1);
    }
    CHECK(away[0] > 0 && away[0] <= std::max(away[1], away[2]) + 3);
    if (away[0] > std::max(away[1], away[2]) + 3) std::printf("  capture stopped for %d, %d, %d ms\n", away[0], away[1], away[2]);
}
static void menuRowsFit() {
    // Каждое значение каждого пункта на обоих языках: в строку входит 16 знаков, зазор между словами даёт сама разметка.
    for (int russian : {0, 1}) {
        App& app = freshApp("sine", true, 12);
        if (russian) { toSystem(app, MenuItem::Language); app.press(KeyRight); while (app.menu().open()) app.press(KeyMenu); }
        runFor(app, 500);
        int rows = 0;
        auto check = [&](MenuItem it) {
            char v[24];
            app.menuValue(it, v);
            const size_t n = std::strlen(Menu::label(it)) + std::strlen(v);
            if (n > 16) std::printf("  row too long, russian %d: %s|%s\n", russian, Menu::label(it), v);
            CHECK(n <= 16);
            ++rows;
        };
        for (MenuPage page : {MenuPage::Root, MenuPage::Measure, MenuPage::Trigger, MenuPage::Display, MenuPage::System, MenuPage::File, MenuPage::Save}) {
            Menu m;
            m.go(page);
            CHECK(std::strlen(m.title()) <= 10);           // крупный шрифт, и справа ещё место на флеш или номер файла
            for (int i = 0; i < m.count(); ++i) check(m.item(i));
        }
        for (MenuPage page : {MenuPage::Trigger, MenuPage::Display})
            for (int i = 0; i < 8; ++i) {
                Menu m;
                m.go(page);
                if (i >= m.count()) break;
                for (int k = 0; k < 16; ++k) { setItem(app, page, m.item(i), 1); check(m.item(i)); }
            }
        for (int k = 0; k < 4; ++k) { setItem(app, MenuPage::Root, MenuItem::Acquire, +1); check(MenuItem::Acquire); }
        for (int k = 0; k < 2; ++k) { setItem(app, MenuPage::Root, MenuItem::Fast20, 1); check(MenuItem::Fast20); }
        // Вольты: самые длинные числа, поправка на пределе в обе стороны, все пределы и щупы.
        for (const char* signal : {"dc", "sine"}) for (int probe = 0; probe < 2; ++probe) for (int range = 0; range < kRangeCount; ++range) {
            sim::select(signal);
            if (range == 0) app.press(KeyProbe);          // X1 и X10 чередуются
            while (app.range() < range) app.press(KeyUp);
            while (app.range() > range) app.press(KeyDown);
            runFor(app, 400);
            toSystem(app, MenuItem::Volts);
            for (Key k : {KeyLeft, KeyRight}) for (int i = 0; i < 260; ++i) {
                app.press(k, true);
                if (i % 20 == 19) check(MenuItem::Volts);
            }
            while (app.menu().open()) app.press(KeyMenu);
        }
        CHECK(rows > 200);
    }
}
static void russianKeysAreSafe() {
    // То же, что randomKeysAreSafe, но на русском: другие длины строк, коды букв больше 127.
    uint32_t x = 777;
    auto rnd = [&] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
    sim::offScreen = 0;
    for (const char* s : {"sine", "square", "slow", "dc"}) {
        App& app = freshApp(s);
        toSystem(app, MenuItem::Language);
        app.press(KeyRight);
        bool fits = true;
        for (int i = 0; i < 1500; ++i) {
            const Key k = Key(1 + rnd() % 12);
            if (rnd() % 8 == 0) app.longPress(k); else app.press(k);
            if (rnd() % 4 == 0) runFor(app, 1 + rnd() % 12);
            if (fits && i % 8 == 0) { drawn(app); CHECK(fits = textsFit(app)); }
        }
    }
    CHECK(sim::offScreen == 0);
}

// ---------------------------------------------------------------- батарея

static void batteryScale() {
    // Пороги стока: код выше порога = столько делений по 5%. Наша шкала не должна расходиться больше чем на деление.
    constexpr int stock[] = {2220, 2225, 2230, 2235, 2240, 2246, 2255, 2265, 2275, 2285, 2295, 2300, 2305, 2310, 2315, 2320, 2326, 2330, 2335, 2340};
    int last = -1;
    for (int code = 1800; code <= 3000; ++code) {
        int level = 0;
        for (int t : stock) level += code > t;
        const int p = batteryPercent(code);
        CHECK(p >= last && std::abs(p - level * 5) <= 5);
        last = p;
    }
    CHECK(batteryPercent(2216) == 0 && batteryPercent(2215) == 0 && batteryPercent(2341) == 100);
    CHECK(batteryPercent(0) == kNoBattery && batteryPercent(1799) == kNoBattery && batteryPercent(3001) == kNoBattery);
}
static void batteryOnScreen() {
    App& app = freshApp("sine", true, 12);
    CHECK(app.battery() == batteryPercent(2322));
    sim::batteryCode = 2323;                               // на один процент не дёргается
    runFor(app, 60'000);
    CHECK(app.battery() == batteryPercent(2322));
    sim::batteryCode = 2256;
    runFor(app, 200'000);
    CHECK(std::abs(app.battery() - batteryPercent(2256)) <= 1);
    CHECK(sim::batteryReads > 20 && sim::batteryReads < 30);
    auto icon = [&] {
        settle(app);
        std::vector<uint16_t> v;
        for (int y = 0; y < 17; ++y) v.insert(v.end(), sim::screen + y * 320 + 284, sim::screen + y * 320 + 320);
        return v;
    };
    const auto digits = icon();
    for (int i = 0; i < 40; ++i) { sim::charging = !sim::charging; runFor(app, 900); CHECK(!app.charging()); }   // мигает: не верим
    CHECK(icon() == digits);
    sim::charging = true;
    sim::batteryCode = 2600;
    runFor(app, 3000);
    CHECK(app.charging() && icon() != digits);
    sim::charging = false;
    sim::batteryCode = 2256;
    runFor(app, 3000);
    CHECK(!app.charging() && std::abs(app.battery() - batteryPercent(2256)) <= 1);   // без хвоста от зарядки
    app.press(KeyRun);
    sim::batteryCode = 0;                                  // АЦП молчит
    runFor(app, 25'000);
    CHECK(app.battery() == kNoBattery);
    CHECK(sim::batteryBadReads == 0);
}
static void batteryIsNeverStale() {
    // Включили на зарядке, потом отключили: «зарядный» процент не должен остаться ни в одном режиме.
    for (int mode : {0, 2}) for (int tb : {2, 8, 12, 16, 20}) {
        App& app = freshApp(mode ? "dc" : "sine", true, 12);
        sim::charging = true;
        sim::batteryCode = 2600;
        app = App();
        app.begin(12, 18, 48, true, 12);
        CHECK(app.charging() && app.battery() == kNoBattery);
        toTimebase(app, tb);
        for (int i = 0; i < mode; ++i) app.press(KeyTrig);
        runFor(app, 5000);
        sim::charging = false;
        sim::batteryCode = 2240;
        runFor(app, 5000);
        CHECK(!app.charging() && (app.battery() == kNoBattery || app.battery() == batteryPercent(2240)));
        app.press(KeyRun);
        runFor(app, 1000);
        CHECK(app.battery() == batteryPercent(2240) && sim::batteryBadReads == 0);
    }
    // И наоборот: подключили посреди ленты, замера долго не будет, а прежнего процента уже нет.
    App& tape = freshApp("slow");
    toTimebase(tape, 20);
    runFor(tape, 1000);
    CHECK(tape.battery() == batteryPercent(2322));
    sim::charging = true;
    runFor(tape, 3000);
    CHECK(tape.charging() && tape.battery() == kNoBattery);
    // Долгое ожидание: через пять минут число серое, а первый же новый замер берётся целиком.
    auto gray = [] {                                       // корпус значка: белый, красный или серый
        int n = 0;
        for (int y = 0; y < 17; ++y) for (int x = 284; x < 320; ++x) n += sim::screen[y * sim::kW + x] == kDark.muted;
        return n > 40;
    };
    App& app = freshApp("dc", true, 12);
    sim::batteryCode = 2330;
    toTimebase(app, 14);
    app.press(KeyTrig); app.press(KeyTrig);
    runFor(app, 12'000);
    const int reads = sim::batteryReads;
    sim::batteryCode = 2230;
    runFor(app, 240'000);
    CHECK(!gray() && app.battery() > 80);
    runFor(app, 65'000);
    CHECK(gray() && app.battery() > 80 && sim::batteryReads == reads);
    app.press(KeyRun);
    runFor(app, 1000);
    CHECK(app.battery() == batteryPercent(2230) && !gray());
    for (int i = 0; i < 100; ++i) { runFor(app, 250); CHECK(!gray()); }   // после STOP замеры идут, число всегда свежее
    // Выборка, при которой рисовать нельзя: вместо серого числа один новый замер раз в пять минут.
    // Такой назначаем медленную (drawSafe 5000), иначе симулятор считал бы эти пять минут почти минуту.
    App& fast = freshApp("dc", true, 12);
    fast = App();
    fast.begin(12, 18, 5000, true, 12);
    toTimebase(fast, 14);
    fast.press(KeyTrig); fast.press(KeyTrig);
    runFor(fast, 12'000);
    const int was = sim::batteryReads;
    sim::batteryCode = 2230;
    runFor(fast, 280'000);
    bool flash = false;                                    // серое не мелькает: прерываемся один раз, а не два
    for (int i = 0; i < 15'000; ++i) { runFor(fast, 2); flash |= gray(); }
    CHECK(!flash);
    CHECK(sim::batteryReads == was + 1 && fast.battery() == batteryPercent(2230) && !gray() && sim::batteryBadReads == 0);
}
static void batterySpares(int mode) {
    // Во всех режимах меряем только между захватами. Режимы отдельными тестами: вместе они шли бы дольше всех остальных.
    for (int tb = 0; tb < kTimebases; tb += 2) {
        App& app = freshApp("square", true, 12);
        toTimebase(app, tb);
        for (int i = 0; i < mode; ++i) app.press(KeyTrig);
        runFor(app, 12'000);
        CHECK(sim::batteryReads >= 1 && sim::batteryBadReads == 0);
        CHECK(app.acquisition().stats().lateStops == 0 && app.acquisition().stats().scanGaps == 0);
    }
}
static void batterySparesAuto() { batterySpares(0); }
static void batterySparesNormal() { batterySpares(1); }
static void batterySparesSingle() { batterySpares(2); }
static void batterySparesWaiting() {                            // ленту и ожидание события ради батареи не прерываем
    App& wait = freshApp("dc", true, 12);
    toTimebase(wait, 8);
    wait.press(KeyTrig); wait.press(KeyTrig);
    runFor(wait, 5000);
    const int before = sim::batteryReads;
    runFor(wait, 40'000);
    CHECK(sim::batteryReads == before && wait.watchShown() == 100);
    App& tape = freshApp("slow");
    toTimebase(tape, 20);
    runFor(tape, 30'000);
    CHECK(tape.shown().length > 8'500 && sim::batteryBadReads == 0);
}

// ---------------------------------------------------------------- усреднение и опорная кривая

// Отклонение кривой от лучшей синусоиды частоты hz, в кодах.
static double noiseOf(const App& app, double hz) {
    const double w = 6.283185307 * hz * double(kTimebaseNs[app.timebase()]) * 1e-9 / kDivX;
    double a[3][4] = {};
    std::vector<double> y;
    for (int x = 0; x < kWaveW; ++x) {
        const Column c = app.view().col[x];
        if (c.lo > c.hi) return 1e9;
        y.push_back((c.lo + c.hi) / 32.0);
        const double f[3] = {1, std::sin(w * x), std::cos(w * x)};
        for (int i = 0; i < 3; ++i) { for (int j = 0; j < 3; ++j) a[i][j] += f[i] * f[j]; a[i][3] += f[i] * y.back(); }
    }
    for (int i = 0; i < 3; ++i) for (int k = 0; k < 3; ++k) if (k != i) { const double m = a[k][i] / a[i][i]; for (int j = i; j < 4; ++j) a[k][j] -= m * a[i][j]; }
    double sum = 0;
    for (int x = 0; x < kWaveW; ++x) { const double d = y[size_t(x)] - a[0][3] / a[0][0] - a[1][3] / a[1][1] * std::sin(w * x) - a[2][3] / a[2][2] * std::cos(w * x); sum += std::abs(x - app.trigX()) < 4 ? 0 : d * d; }   // у самого триггера шум не случаен: на нём и сработали
    return std::sqrt(sum / kWaveW);
}
static void averageCutsNoise() {
    // Шум обязан падать как корень из числа кадров, и на быстрой развёртке, и там, где точек больше, чем столбцов.
    struct Case { int tb, acquire; double hz; };
    for (const Case c : {Case{2, 0, 200e3}, Case{8, 0, 2e3}, Case{11, 0, 300}, Case{14, 2, 30}}) {
        double noise[4], vpp[4];
        for (int n : {0, 1, 2, 3}) {
            App& app = freshApp(nullptr, true, 12);
            sim::noiseCodes = 2;                           // больше гистерезиса триггера нельзя: запуски разбегутся
            const double hz = c.hz;
            sim::setSignal([hz](double t) { return 0.2 * std::sin(6.283185307 * hz * t); });
            if (c.acquire) setAcquire(app, Acquire(c.acquire));
            setItem(app, MenuPage::Trigger, MenuItem::Noise, 1);
            if (n) setItem(app, MenuPage::Display, MenuItem::Trace, 2 + n);
            while (app.range() < 6) app.press(KeyUp);
            toTimebase(app, c.tb);
            runFor(app, c.tb == 14 ? 20'000 : 6000);
            CHECK(app.averaged() == kAverages[n]);
            noise[n] = noiseOf(app, hz);
            vpp[n] = app.measurement().maxQ4 / 16.0 - app.measurement().minQ4 / 16.0;
            CHECK(app.acquisition().stats().lateStops == 0);
        }
        std::printf("  tb %d: noise %.2f %.2f %.2f %.2f codes, Vpp %.1f %.1f %.1f %.1f\n", c.tb, noise[0], noise[1], noise[2], noise[3], vpp[0], vpp[1], vpp[2], vpp[3]);
        const double least = c.acquire ? 0.025 : 0;       // HD хранит 1/16 кода, тише этого шага не станет
        CHECK(noise[1] < noise[0] && noise[2] < std::max(noise[1] / 1.6, 2 * least) && noise[3] < std::max(noise[1] / 3, least));   // по теории в 2 и в 4 раза
        const double real = 0.4e6 / kUvPerCode[4];
        CHECK(std::fabs(vpp[3] - real) < real * 0.06 && vpp[0] > vpp[3]);
    }
}
static void averageKeepsFastSignals() {
    // В столбце десятки выборок: усреднение не должно ни терять быстрый сигнал, ни рисовать вместо него медленный.
    auto height = [](const App& app) {                     // обычная высота столбца, кодов
        std::vector<int> h;
        for (const Column c : app.view().col) if (c.lo <= c.hi) h.push_back(c.hi - c.lo);
        std::nth_element(h.begin(), h.begin() + long(h.size() / 2), h.end());
        return h[h.size() / 2] / 16.0;
    };
    auto vpp = [](const App& app) { return (app.measurement().maxQ4 - app.measurement().minQ4) / 16.0; };
    const double full = 4e6 / kUvPerCode[2];
    for (const double hz : {30e3, 59e3, 59.7e3, 119e3, 400e3, 930e3}) for (int noise : {1, 2}) {
        App& app = freshApp(nullptr, true, 12);
        sim::noiseCodes = noise;
        sim::setSignal([hz](double t) { return 2 * std::sin(6.283185307 * hz * t); });
        setItem(app, MenuPage::Display, MenuItem::Trace, 5);
        toTimebase(app, 11);
        runFor(app, 4500);
        // 400 кГц это ровно пять выборок на период: вершина попадает в них не всегда, в среднем видно 94%.
        const double miss = hz == 400e3 ? 0.15 : 0.08;
        const bool ok = app.averaged() == 64 && height(app) > full * 0.85 && std::fabs(vpp(app) - full) < full * miss;
        if (!ok) std::printf("  %.0f Hz, noise %d: %d frames, column %.1f, Vpp %.1f of %.1f\n", hz, noise, app.averaged(), height(app), vpp(app), full);
        CHECK(ok);
        // Среднеквадратичное тоже от настоящего сигнала: у синуса это амплитуда / 1,414.
        const Measurement& m = app.measurement();
        const double mean = m.meanQ8 / 256.0, rms = std::sqrt(std::max(0.0, double(m.meanSqQ8) / 256 - mean * mean));
        CHECK(std::fabs(rms - full / 2.828) < full * 0.05);
    }
    // То же, когда в столбце всего три выборки (5 мкс/дел) и частота близка к пределу.
    for (const double hz : {4.3e6, 6.1e6, 9.1e6}) {
        App& app = freshApp(nullptr, true, 12);
        sim::setSignal([hz](double t) { return 2 * std::sin(6.283185307 * hz * t); });
        setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        setItem(app, MenuPage::Display, MenuItem::Trace, 5);
        toTimebase(app, 4);
        runFor(app, 4500);
        const bool ok = app.averaged() == 64 && height(app) > full * 0.6 && std::fabs(vpp(app) - full) < full * 0.15;
        if (!ok) std::printf("  %.1f MHz: %d frames, column %.1f, Vpp %.1f of %.1f\n", hz / 1e6, app.averaged(), height(app), vpp(app), full);
        CHECK(ok);
    }
    // Короткий импульс на своём месте в каждом периоде виден при любом положении внутри столбца.
    for (int k = 0; k < 8; ++k) {
        App& app = freshApp(nullptr, true, 12);
        const double at = 137e-6 + k * 2.1e-6;
        sim::setSignal([at](double t) { const double p = std::fmod(t, 2e-3); return p < 1e-3 ? (p > at && p < at + 2e-6 ? 3.0 : 2.0) : 0.0; });
        runFor(app, 300);
        app.press(KeyHalf);
        runFor(app, 300);
        setItem(app, MenuPage::Display, MenuItem::Trace, 5);
        toTimebase(app, 10);
        runFor(app, 4500);
        CHECK(app.averaged() == 64 && std::fabs(vpp(app) - 3e6 / kUvPerCode[2]) < 5);
        CHECK(height(app) < 1);                            // а площадки меандра остались тонкой линией
    }
}
static void averageKeepsItsPlace() {
    App& app = freshApp("sine", true, 12);
    setItem(app, MenuPage::Display, MenuItem::Trace, 4);   // 16 кадров
    CHECK(app.settings().average == 2 && !app.settings().phosphor);
    runFor(app, 3000);
    CHECK(app.averaged() == 16);
    app.press(KeyUp);                                      // другой масштаб: копим заново
    CHECK(app.averaged() == 0);
    runFor(app, 3000);
    app.press(KeyRun);
    settle(app);
    app.press(KeyOk); app.press(KeyLeft); app.press(KeyRight); app.press(KeyOk); app.press(KeyOk);   // частота после STOP считается по экрану
    settle(app);
    CHECK(!app.running() && app.averaged() == 16);         // STOP среднего не портит
    const auto was = picture();
    app.longPress(KeyProbe);
    choose(app, 2);
    settle(app);
    CHECK(picture() == was && app.averaged() == 16);       // и сохранение тоже
    openNewest(app, 1);
    CHECK(app.picture() && picture() == was);
    app.press(KeyDown);
    while (app.menu().open()) app.press(KeyMenu);
    app.press(KeyOk); app.press(KeyRight);                 // сдвинули: там среднего нет, показываем последний захват
    CHECK(app.averaged() == 0);
    app.press(KeyLeft); app.press(KeyOk); app.press(KeyOk);
    settle(app);
    CHECK(app.averaged() == 16 && picture() == was);
    openNewest(app);                                       // запись из файла: один захват
    CHECK(app.viewing() && app.averaged() == 0);
    app.press(KeyRun);
    runFor(app, 3000);
    CHECK(app.running() && app.averaged() == 16);
    app.press(KeyTrig); app.press(KeyTrig);                // Single
    runFor(app, 1000);
    CHECK(app.averaged() == 0 && !app.running());
    app.press(KeyTrig);
    setAcquire(app, Acquire::Peak);    // Peak ищет редкое, усреднять его нельзя
    toTimebase(app, 13);
    runFor(app, 3000);
    CHECK(app.shown().store == Store::Peak && app.averaged() == 0);
    toTimebase(app, 4);                                    // на быстрой развёртке Peak ничего не меняет
    runFor(app, 6000);                                    // 50 мкс экрана на 1 кГц: фронт попадает не в каждый захват
    CHECK(app.averaged() == 16);
    sim::select("dc");                                     // триггера нет: показываем кадры как есть
    runFor(app, 3000);
    CHECK(app.averaged() == 0 && filled(app) == kWaveW && std::llabs(app.toUv(app.measurement().maxQ4 * 16) - 1'000'000) < 60'000);
    toTimebase(app, 17);
    runFor(app, 3000);
    CHECK(app.averaged() == 0);                            // лента
    runFor(app, 3000);
    reboot(app);
    CHECK(app.settings().average == 2 && !app.settings().phosphor);
    setItem(app, MenuPage::Display, MenuItem::Trace, 3);   // 64, обычный, люминофор
    CHECK(app.settings().average == 0 && app.settings().phosphor);
}
static uint32_t mixed(uint32_t n) { n *= 2654435761u; n ^= n >> 15; n *= 0x85EBCA6B; return n ^ n >> 13; }
static void averageFollowsTheSignal() {
    // Сигнал сменился: прежнего на экране скоро нет. Без сброса в Dots он исчезал бы секундами.
    static double hz, cell, shift;
    static int kind;
    for (int curve : {0, 2}) for (int trace : {4, 5}) for (int tb : {kFastest, 1, 3, 10}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = 5.0003e6;
        sim::setSignal([](double t) { const double u = std::fmod(t * hz, 1.0) / hz * 1e9, half = 0.5e9 / hz;   // фронты по 40 нс
            return 3.3 * std::clamp(u < half ? u / 40 : 1 - (u - half) / 40, 0.0, 1.0); });
        levelTo(app, 1'600'000);
        if (curve) setItem(app, MenuPage::Display, MenuItem::Curve, curve);
        setItem(app, MenuPage::Display, MenuItem::Trace, trace);
        toTimebase(app, tb);
        runFor(app, 3000);
        CHECK(app.averaged() == (trace == 4 ? 16 : 64));
        hz = tb == 10 ? 2.0003e3 : 1.00037e6;
        runFor(app, tb == 10 ? 500 : 250);
        static Column soon[kWaveW];
        std::copy(app.view().col.begin(), app.view().col.end(), soon);
        runFor(app, 1500);
        int off = 0;
        for (int x = 0; x < kWaveW; ++x) {
            const Column a = soon[x], b = app.view().col[x];
            if (a.lo <= a.hi && b.lo <= b.hi) off += std::abs(int(a.lo) + a.hi - b.lo - b.hi) / 2 > 12 * 16;
        }
        CHECK(off <= kWaveW / 20);
    }
    // А на постоянном, даже случайном, почти не сбрасывается. Изредка случайные данные всё же складываются в «другой сигнал»,
    // и на какой прогон это придётся, зависит от любого сдвига времени. Поэтому прощаем один сброс за прогон, и немногим прогонам.
    int all = 0;
    for (kind = 0; kind < 4; ++kind) for (int curve : {0, 2}) for (int tb : {kFastest, 2, 8}) for (int phase : {0, 1}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::noiseCodes = kind ? 0.7 : 3;
        cell = double(timebaseNs(tb)) * 2e-9;
        shift = phase * 0.37 * cell;
        sim::setSignal([](double now) -> double {
            const double t = now + shift;
            const uint32_t n = mixed(uint32_t(int64_t(t / cell)));
            const double u = std::fmod(t, cell) / cell;
            switch (kind) {
                case 0: return 1.65 + 0.4 * std::sin(6.283185307 * t / cell);   // шум
                case 1: return mixed(uint32_t(int64_t(t / cell * 4))) & 1 ? 3.3 : 0.0;   // данные
                case 2: return u < (n % 10 ? 0.3 : 0.6) ? 3.3 : 0.0;            // каждый десятый импульс другой
                default: return u < (n % 3 ? 0.3 : 0.6) ? 3.3 : 0.0;
            } });
        levelTo(app, 1'650'000);
        if (curve) setItem(app, MenuPage::Display, MenuItem::Curve, curve);
        setItem(app, MenuPage::Display, MenuItem::Trace, 4);
        toTimebase(app, tb);
        runFor(app, 1500);
        int resets = 0, was = 16;
        for (int k = 0; k <= 1500; ++k) {
            const int now = app.averaged();
            resets += now < was;
            was = now;
            runFor(app, 1);
        }
        CHECK(resets <= 1);
        all += resets;
    }
    if (all) std::printf("  average: %d resets in 48 steady runs\n", all);
    CHECK(all <= 6);
}
static double fastWave(int shape, double hz, double t);
static void averageLeavesSevenMegahertz() {
    // На 7 МГц две выборки на период: захваты и так сильно расходятся, а часть столбцов пуста. В Dots смену частоты прибор
    // там не замечал, и старые точки ползли к новому сигналу секундами. Совсем без промахов нельзя: сигналы местами совпадают.
    static double hz;
    int cases = 0, slow = 0;
    for (int tb : {kFastest, 0}) for (double to : {1.00037e6, 3.00111e6, 5.00185e6}) for (int phase = 0; phase < 4; ++phase) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::noiseCodes = 1;
        hz = 1.00037e6;
        sim::setSignal([](double t) { return fastWave(2, hz, t); });
        levelTo(app, 1'650'000);
        setItem(app, MenuPage::Display, MenuItem::Curve, 2);
        setItem(app, MenuPage::Display, MenuItem::Trace, 5);
        toTimebase(app, tb);
        hz = 7.00259e6;
        runFor(app, 1200 + phase * 373);
        CHECK(app.averaged() == 64);
        hz = to;
        bool again = false;
        for (int k = 0; k < 40 && !again; ++k) { runFor(app, 10); again = app.averaged() < 64; }
        ++cases;
        slow += !again;
    }
    if (slow > 3) std::printf("  slow %d of %d\n", slow, cases);
    CHECK(slow <= 3);
}
static double dividedSquare(double mhz, double t) {
    // Меандр как с генератора на ESP32: 80 МГц через делитель с 8 дробными битами, два счёта на период. Фронты стоят на сетке
    // 12,5 нс, поэтому на 7 МГц они дрожат, а на 5 МГц нет. Дальше RC 56 нс. Частоты и форма сняты с прибора.
    const double div = std::floor(40.0 / mhz * 256 + 0.5) / 256, tick = t * 80e6;
    double k = std::floor(tick / div) + 1;
    while (std::floor(k * div) > tick) --k;
    static double lastDiv, lastK, v;                      // напряжение на последнем фронте: соседние выборки часто попадают на тот же
    const auto level = [](double n) { return std::fmod(n, 2) ? 0.0 : 3.38; };
    const auto settle = [](double from, double to, double ticks) { return to + (from - to) * std::exp(-ticks / 80e6 / 56e-9); };
    if (div != lastDiv || k != lastK) {
        const bool near = div == lastDiv && k > lastK && k - lastK < 6;
        if (!near) v = 1.7;
        for (double n = near ? lastK : k - 6; n < k; ++n) v = settle(v, level(n), std::floor((n + 1) * div) - std::floor(n * div));
        lastDiv = div;
        lastK = k;
    }
    return settle(v, level(k), tick - std::floor(k * div));
}
static void averageLeavesTheRealSeven() {
    // Из-за дрожания захваты 7 МГц и сами далеки от среднего, и переход на 5 МГц увеличивает расхождение меньше чем вдвое.
    // На приборе его не замечали 25 раз из 28, и точки ползли к новому сигналу до десяти секунд.
    static double mhz;
    int cases = 0, slow = 0;
    for (int tb : {kFastest, 0}) for (int most : {4, 5}) for (int phase = 0; phase < 4; ++phase) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::noiseCodes = 1;
        mhz = 1;
        sim::setSignal([](double t) { return dividedSquare(mhz, t); });
        levelTo(app, 1'650'000);
        setItem(app, MenuPage::Display, MenuItem::Curve, 2);
        setItem(app, MenuPage::Display, MenuItem::Trace, most);
        toTimebase(app, tb);
        mhz = 7;
        runFor(app, 500 + phase * 137);
        const int full = app.averaged();
        bool steady = true;
        for (int k = 0; k < 200; ++k) { runFor(app, 1); steady &= app.averaged() == full; }
        CHECK(steady && full == (most == 4 ? 16 : 64));
        mhz = 5;
        bool again = false;
        for (int k = 0; k < 400 && !again; ++k) { runFor(app, 1); again = app.averaged() < full; }
        ++cases;
        slow += !again;
    }
    // Промах зависит от мгновения переключения: на 96 мгновениях их было 8...11, поэтому на 16 бывает и три.
    // Прежнее правило промахивалось 9...11 раз из 16.
    if (slow > 5) std::printf("  slow %d of %d\n", slow, cases);
    CHECK(slow <= 5);
}
static void averageForgetsOldDots() {
    // Обратный переход: на 7 МГц выборки ложатся не во все столбцы. Если смену не заметили, точки прежнего сигнала в остальных
    // никто не обновлял, и они оставались навсегда. С шумом среднее меняется от каждой выборки, а нетронутое стоит до бита.
    static double hz;
    for (double from : {1.00037e6, 3.00111e6, 5.00185e6}) for (int most : {4, 5}) for (int wait : {400, 1700}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::noiseCodes = 1;
        hz = from;
        sim::setSignal([](double t) { return fastWave(2, hz, t); });
        levelTo(app, 1'650'000);
        setItem(app, MenuPage::Display, MenuItem::Curve, 2);
        setItem(app, MenuPage::Display, MenuItem::Trace, most);
        toTimebase(app, kFastest);
        runFor(app, wait);
        const uint16_t* const mean = hal::ring + (hal::kArenaBytes - Average::kBytes) / 2;
        std::array<uint16_t, kWaveW> was;
        for (int x = 0; x < kWaveW; ++x) was[size_t(x)] = mean[2 * x];
        CHECK(std::count(was.begin(), was.end(), 0xFFFF) < kWaveW / 2);
        hz = 7.00259e6;
        runFor(app, 1500);
        int old = 0;
        for (int x = 0; x < kWaveW; ++x) old += was[size_t(x)] != 0xFFFF && mean[2 * x] == was[size_t(x)];
        if (old > 10) std::printf("  from %.0f most %d wait %d: old %d\n", from, most, wait, old);
        CHECK(old <= 10);
    }
}
static void averageStartsOnTheEdge() {
    // Шумный синус после смены настройки: размах ещё не измерен, гистерезис мал, и первый захват мог сработать на спаде.
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) {
        const uint32_t n = uint32_t(int64_t(t * 125e3)) * 2654435761u;
        return 1.65 + 1.15 * std::sin(6283.185307 * t) + ((n ^ n >> 15) % 1000 / 1000.0 - 0.5) * 0.8; });
    levelTo(app, 1'650'000);
    toTimebase(app, 9);
    int starts = 0, falling = 0;
    for (int i = 0; i < 40; ++i) {
        setItem(app, MenuPage::Display, MenuItem::Trace, i ? 0 : 3);
        while (app.running()) app.press(KeyRun);           // посреди записи первое нажатие только просит остановиться
        app.press(KeyRun);                                 // копим заново
        CHECK(app.averaged() == 0);
        for (int k = 0; k < 3000 && !app.averaged(); ++k) runFor(app, 1);
        const auto mean = [&](int x) { int s = 0; for (int k = -10; k <= 10; ++k) s += app.view().col[x + k].lo; return s; };
        starts += app.averaged() > 0;
        falling += mean(app.trigX() + 37) < mean(app.trigX() - 37);
        runFor(app, 7 + i % 5);
    }
    std::printf("  average starts %d, on the falling edge %d\n", starts, falling);
    CHECK(starts == 40 && falling <= 3);                   // при переборе длительностей рисования от 0 до 3
}
static void averageSkipsStrayFrames() {
    // Сигнал пропадает на долю секунды: захваты без триггера в среднее не попадают.
    App& app = freshApp(nullptr, true, 12);
    sim::setSignal([](double t) { return std::fmod(t, 0.5) < 0.3 ? 2 * std::sin(6283.185307 * t) : 0.0; });
    setItem(app, MenuPage::Display, MenuItem::Trace, 4);
    toTimebase(app, 9);
    runFor(app, 2000);
    for (int i = 0; i < 40; ++i) {
        runFor(app, 50);
        CHECK(app.averaged() > 1);
        CHECK(std::fabs((app.measurement().maxQ4 - app.measurement().minQ4) / 16.0 - 4e6 / kUvPerCode[2]) < 8);
    }
}
static int worst(const App& app) {                         // наибольшее расхождение опорной кривой с лучом, пикселей
    int bad = 0;
    const Scene& s = app.scene();
    for (int x = 2; x < kWaveW - 2; ++x) {
        Column r, c = app.view().col[x];
        if (!s.ref || !s.ref->column(x, s.refStep, s.time.trigX, r) || c.lo > c.hi) continue;
        bad = std::max({bad, std::abs(s.refScale.rowQ4(r.lo) - s.rowQ4(c.lo)) / 16, std::abs(s.refScale.rowQ4(r.hi) - s.rowQ4(c.hi)) / 16});
    }
    return bad;
}
static int covered(const App& app) {
    int n = 0;
    const Scene& s = app.scene();
    for (int x = 0; x < kWaveW; ++x) { Column r; n += s.ref && s.ref->column(x, s.refStep, s.time.trigX, r); }
    return n;
}
static void referenceStaysPut() {
    App& app = freshApp("sine", true, 12);
    sim::noiseCodes = 0;
    runFor(app, 1000);
    toTimebase(app, 9);
    runFor(app, 1000);
    const auto records = app.acquisition().stats().records;
    setItem(app, MenuPage::Display, MenuItem::Reference, 1);
    settle(app);
    CHECK(app.reference().on && covered(app) == kWaveW && worst(app) <= 2 && app.acquisition().stats().records > records);
    // Тот же сигнал на другой развёртке, пределе, сдвиге и месте триггера: кривые обязаны совпасть.
    app.press(KeyRight);
    settle(app);
    CHECK(covered(app) >= kWaveW * 2 / 5 - 2 && covered(app) <= kWaveW * 2 / 5 + 2 && worst(app) <= 4);
    app.press(KeyLeft); app.press(KeyLeft);
    settle(app);
    CHECK(covered(app) == kWaveW && worst(app) <= 3);
    app.press(KeyUp);
    settle(app);
    CHECK(worst(app) <= 6);
    app.press(KeyDown); app.press(KeyDown);
    app.press(KeyOk);
    for (int i = 0; i < 12; ++i) { app.press(KeyUp); app.press(KeyRight, true); }
    app.press(KeyOk); app.press(KeyOk);
    settle(app);
    CHECK(app.trigX() > kWaveW / 2 + 50 && covered(app) > 100 && worst(app) <= 3);
    app.press(KeyRun);                                     // после STOP двигается вместе с записью
    settle(app);
    app.press(KeyOk); app.press(KeyLeft, true); app.press(KeyOk); app.press(KeyOk);
    settle(app);
    CHECK(worst(app) <= 3);
    app.longPress(KeyProbe);
    choose(app, 1);
    openNewest(app);                                       // и над записью из файла
    settle(app);
    CHECK(app.viewing() && worst(app) <= 3);
    app.press(KeyRun);
    sim::select("dc");
    settle(app);
    CHECK(worst(app) > 10);                                // сигнал другой, опорная прежняя
    toTimebase(app, 17);
    runFor(app, 2000);
    CHECK(app.scene().ref == nullptr && app.reference().on);   // над лентой её нет
    setItem(app, MenuPage::Display, MenuItem::Reference, 1);
    CHECK(!app.reference().on);
}
static void referenceIsOnlyDrawing() {
    // Ожидание события она не прерывает, картинка с ней сохраняется точно, точки соединяются.
    App& wait = freshApp("sine", true, 12);
    toTimebase(wait, 11);
    runFor(wait, 1000);
    sim::select("dc");
    wait.press(KeyTrig);
    runFor(wait, 3000);
    const auto gaps = wait.acquisition().stats().scanGaps;
    CHECK(wait.reference().on == false);
    setItem(wait, MenuPage::Display, MenuItem::Reference, 1);
    runFor(wait, 3000);
    CHECK(wait.watchShown() == 100 && wait.acquisition().stats().scanGaps == gaps);
    App& none = freshApp("dc", true, 12);                  // кривой ещё не было
    none.press(KeyTrig);
    runFor(none, 500);
    setItem(none, MenuPage::Display, MenuItem::Reference, 1);
    CHECK(!none.reference().on || filled(none) > 0);
    for (int trace : {0, 1, 2, 4}) for (int dots : {0, 2}) {
        App& app = freshApp("sine1m", true, 12);
        if (trace) setItem(app, MenuPage::Display, MenuItem::Trace, trace);
        if (dots) setItem(app, MenuPage::Display, MenuItem::Curve, dots);
        toTimebase(app, 1);
        runFor(app, 1000);
        setItem(app, MenuPage::Display, MenuItem::Reference, 1);
        app.press(KeyUp);
        runFor(app, 1000);
        app.press(KeyRun);
        settle(app);
        CHECK(covered(app) > 280);
        const auto screen = picture();
        std::vector<uint16_t> colors = screen;
        std::sort(colors.begin(), colors.end());
        CHECK(std::unique(colors.begin(), colors.end()) - colors.begin() < 220);   // в PNG их 256
        app.longPress(KeyProbe);
        choose(app, 0);
        settle(app);
        CHECK(picture() == screen);
        openNewest(app);
        CHECK(app.picture() && picture() == screen);
    }
}

static void blindPartIsShaded() {
    // Затемнено ровно то, чего АЦП не видит: только на самом грубом пределе, X1 и X10.
    for (int probe : {0, 1}) for (int range = 0; range < kRangeCount; ++range) {
        App& app = freshApp(nullptr, true, 12);
        sim::noiseCodes = 0;
        sim::setSignal([](double t) { return std::fmod(t, 1e-3) < 0.5e-3 ? 100.0 : -100.0; });   // в оба упора
        if (probe) app.press(KeyProbe);
        while (app.range() < range) app.press(KeyUp);
        while (app.range() > range) app.press(KeyDown);
        settle(app);
        const Scene& s = app.scene();
        const RangeInfo& r = kRanges[range];
        const double px = 256.0 * (probe ? kUvPerCodeX10 : kUvPerCode)[r.gain] * kDivY / (probe ? r.uvPerDivX10 : r.uvPerDiv);
        CHECK(std::fabs(s.seenBottom - s.seenTop - std::min<double>(px, kWaveH)) < 2.5);
        CHECK((range == 0) == (s.seenTop > 0) && (range == 0) == (s.seenBottom < kWaveH));
        if (range) continue;
        CHECK(std::abs(s.rowQ4(app.measurement().maxQ4) / 16 - s.seenTop) <= 1 && std::abs(s.rowQ4(app.measurement().minQ4) / 16 - s.seenBottom) <= 1);
        // Пустое место без сетки: другой цвет только за границей.
        auto at = [&](int row) { return sim::screen[(kFieldY + row) * 320 + kFieldX + 41]; };
        CHECK(at(s.seenTop - 2) != kDark.bg && at(s.seenBottom + 2) != kDark.bg && at(s.seenTop + 4) == kDark.bg);
        app.press(KeyOk);                                  // сдвиг нуля двигает сигнал, а не окно АЦП
        for (int i = 0; i < 20; ++i) app.press(KeyUp);
        const int top = s.seenTop;
        settle(app);
        CHECK(std::abs(app.scene().seenTop - top) <= 1);
    }
    // STOP, когда записи ещё не было: границы от нынешнего предела, а не от того, что стоит при включении.
    for (int range : {0, 3, 7}) {
        App& none = freshApp(nullptr, true, 12);
        sim::setSignal([](double) { return 0.0; });
        none.press(KeyTrig);
        while (none.range() > range) none.press(KeyDown);
        while (none.range() < range) none.press(KeyUp);
        settle(none);
        const int top = none.scene().seenTop, bottom = none.scene().seenBottom;
        none.press(KeyRun);
        settle(none);
        CHECK(!none.running() && !none.shown().length && none.scene().seenTop == top && none.scene().seenBottom == bottom);
        CHECK((range == 0) == (top > 0));
    }
    // В Normal без событий затемнение относится к новому пределу, хотя запись снята на прежнем.
    App& app = freshApp("sine", true, 12);
    runFor(app, 500);
    sim::select("dc");
    app.press(KeyTrig);
    while (app.range() > 0) app.press(KeyDown);
    settle(app);
    CHECK(app.scene().seenTop > 30 && app.scene().seenTop < 50);
    while (app.range() < 7) app.press(KeyUp);
    settle(app);
    CHECK(app.scene().seenTop == 0 && app.scene().seenBottom == kWaveH);
    app.press(KeyTrig); app.press(KeyTrig);                // Auto: снять запись и отдалить её после STOP
    settle(app);
    app.press(KeyRun);
    settle(app);
    app.press(KeyDown); app.press(KeyDown); app.press(KeyDown);
    settle(app);
    CHECK(!app.running() && app.scene().seenTop > 0);
}

// ---------------------------------------------------------------- найденное руками на приборе

// Наклон записи у точки триггера: на пологом шумном сигнале видно, не поймали ли обратный склон.
static bool risesAtTrigger(const Record& r, uint32_t each) {
    const int64_t t = r.trigQ16 >> 16;
    int64_t before = 0, after = 0;
    for (int64_t i = 1; i <= int64_t(each); ++i) { before += r.q4(uint32_t(t - i)); after += r.q4(uint32_t(t + i)); }
    return after > before;
}
template <class F> static int eachRecord(App& app, double ms, F f) {   // f получает каждую новую запись
    uint32_t seen = app.acquisition().stats().records;
    int n = 0;
    for (const uint64_t end = hal::now() + uint64_t(ms * 120'000); hal::now() < end;) {
        app.tick();
        if (app.acquisition().stats().records == seen) continue;
        seen = app.acquisition().stats().records;
        ++n;
        f(app.acquisition().record());
    }
    return n;
}
static void levelTo(App& app, int64_t uv) {
    app.press(KeyOk); app.press(KeyOk);
    while (app.levelUv() < uv) app.press(KeyUp);
    app.press(KeyOk);
}
static void strongFilterFollowsTheNoise() {
    // Синус 2,3 В и шум 0,6 В: High обязан держать фазу на любом пределе, и в Auto, и в Normal.
    // Шум не больше: порог 11 кодов, а 0,8 В вместе с шумом АЦП это уже 12, и редкий скачок сошёл бы за фронт.
    for (bool normal : {false, true}) for (int range : {2, 3}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) {                      // шум ступеньками по 1 мкс
            const uint32_t k = uint32_t(uint64_t(t * 1e6) % 65536);
            const double n = double((k * 2654435761u) >> 16 & 0xFFFF) / 65535 - 0.5;
            return 1.65 + 1.16 * std::sin(6.283185307 * 1000 * t) + 0.6 * n; });
        while (app.range() < range) app.press(KeyUp);
        while (app.range() > range) app.press(KeyDown);
        levelTo(app, 1'600'000);
        setItem(app, MenuPage::Trigger, MenuItem::Noise, 1);
        toTimebase(app, 9);
        if (normal) app.press(KeyTrig);
        runFor(app, 300);
        int wrong = 0;
        const int n = eachRecord(app, 1500, [&](const Record& r) { wrong += !r.triggered || !risesAtTrigger(r, 1500); });
        CHECK(n > 20 && wrong == 0);
    }
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));   // сигнал чуть выше уровня: High не должен его потерять в Auto
    sim::setSignal([](double t) { return 2 * std::sin(6.283185307 * 1000 * t); });
    levelTo(app, 1'700'000);
    setItem(app, MenuPage::Trigger, MenuItem::Noise, 1);
    toTimebase(app, 9);
    runFor(app, 300);
    int lost = 0;
    CHECK(eachRecord(app, 1000, [&](const Record& r) { lost += !r.triggered; }) > 10 && lost == 0);
}
static double am(double t) { return 1.63 + 1.55 * (0.55 - 0.45 * std::cos(6.283185307 * 100 * t)) * std::sin(6.283185307 * 6400 * t); }
static void lowTipEndsThePulse() {
    // Вершина, что перешла уровень и не дошла до дальнего порога, это тоже импульс: пауза после неё измеряется.
    TriggerConfig c;                                       // уровень 128, гистерезис 4
    c.type = TrigType::PulseLow; c.cond = WidthCond::Longer; c.width = 5;
    CHECK((events(c, raw({100, 140, 100, 130, 100, 100, 100, 100, 100, 100, 100, 140, 100}), 64) == std::vector<uint64_t>{11}));
    // А для «короче» такая вершина чаще всего шум на пологом фронте: одна сама по себе не срабатывает.
    c.type = TrigType::PulseHigh; c.cond = WidthCond::Shorter; c.width = 3;
    CHECK(events(c, raw({100, 130, 100, 100, 140, 140, 140, 140, 100}), 3).empty());
    c.type = TrigType::PulseLow;
    CHECK(events(c, raw({100, 130, 100, 130, 100, 140, 140}), 64).empty());
    // Паузы между пачками АМ: на спаде огибающей такие вершины есть всегда.
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal(am);
    levelTo(app, 2'900'000);
    setItem(app, MenuPage::Trigger, MenuItem::Type, 4);
    setItem(app, MenuPage::Trigger, MenuItem::Condition, 1);
    setItem(app, MenuPage::Trigger, MenuItem::Width, 5);   // 500 мкс
    app.press(KeyTrig);
    toTimebase(app, 12);
    runFor(app, 300);
    CHECK(eachRecord(app, 1000, [](const Record&) {}) > 10);
}
static void holdoffFindsTheStart() {
    // Пауза на рисование случайная, поэтому и захват начинается где попало. С удержанием 5 мс всегда берём первый переход пачки.
    for (TrigMode mode : {TrigMode::Auto, TrigMode::Normal}) for (uint32_t us : {5000u, 95'000u}) {
        sim::reset();
        sim::noiseCodes = 0;
        sim::setSignal([](double t) { const double u = std::fmod(t, 0.01) * 1e6; return u < 3000 && std::fmod(u, 150) < 75 ? 30.0 : -30.0; });
        Acquisition a;
        CaptureConfig c;
        c.period = 120; c.store = Store::Packed; c.pre = c.post = 10'000; c.pretrigger = 30; c.mode = mode;
        c.holdoffCycles = us * 120;
        a.start(c);
        int good = 0;
        for (int i = 0; i < 24; ++i) {
            CHECK(capture(a, 400));
            const Record& r = a.record();
            CHECK(r.triggered);
            const uint32_t t = uint32_t(r.trigQ16 >> 16);
            bool quiet = true;
            for (uint32_t k = 2; k < std::min(5000u, t); ++k) quiet &= code(r, t - k) < 128;
            good += quiet;
            sim::advance(120ull * (7000 + 1370 * uint32_t(i)));
            a.start(c);
        }
        CHECK(good >= 23);                                 // самый первый кадр ещё может быть случайным
    }
    // Одиночное событие после тишины удержание не съедает.
    sim::reset();
    sim::setSignal([](double t) { return t > 0.05 && t < 0.0501 ? 30.0 : -30.0; });
    Acquisition a;
    CaptureConfig c;
    c.period = 120; c.store = Store::Packed; c.mode = TrigMode::Normal; c.pretrigger = 30; c.holdoffCycles = 5000 * 120;
    a.start(c);
    CHECK(capture(a, 300) && a.record().triggered);
}
static void autosetFindsSlowSignals() {
    static double hz;
    for (double f : {30.0, 12.0, 10.0, 5.0}) for (bool narrow : {false, true}) {
        App& app = freshApp(nullptr, true, 8, 8);
        hz = f;
        if (narrow) sim::setSignal([](double t) { return std::fmod(t * hz + 0.3, 1.0) < 0.04 ? 3.0 : 0.2; });
        else sim::setSignal([](double t) { return std::fmod(t * hz + 0.3, 1.0) < 0.5 ? 3.3 : 0.0; });
        app.press(KeyAuto);
        runFor(app, 5000);
        const double periods = double(kTimebaseNs[app.timebase()]) * 1e-8 * f;
        CHECK(app.measurement().periodic && std::fabs(double(app.measurement().freqMilliHz) / 1000 / f - 1) < 0.02);
        CHECK(periods > 1.99 && periods < 7.6 && app.acquisition().record().triggered);
        if (f == 10) CHECK(kTimebaseNs[app.timebase()] == 50'000'000);
    }
    App& app = freshApp(nullptr, true, 8, 8);              // 2 Гц: лента, а не пустая 1 мс/дел
    sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * 2 * t); });
    app.press(KeyAuto);
    runFor(app, 6000);
    CHECK(kTimebaseNs[app.timebase()] == 200'000'000);
}
static void fastSignalIsNotFaked() {
    // 1 МГц на медленной развёртке: полоса во весь размах и верная частота, а не прямая линия.
    for (bool hold : {false, true}) for (int tb : {14, 16, 18}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) { return std::fmod(t * 1.0003e6, 1.0) < 0.5 ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        if (hold) { setItem(app, MenuPage::Display, MenuItem::Trace, 2); setItem(app, MenuPage::Display, MenuItem::Persist, 2); }
        toTimebase(app, tb);
        runFor(app, tb == 18 ? 3000 : 2500);
        CHECK(app.shown().store == Store::Peak);
        CHECK(std::fabs(double(app.measurement().freqMilliHz) / 1e9 - 1) < 0.01);
        const Column c = app.view().col[250];
        CHECK((c.hi - c.lo) / 16 > 70);
        CHECK(app.settings().acquire == Acquire::Auto);     // выбор пользователя не меняется
        sim::setSignal([](double t) { return std::sin(6.283185307 * 40 * t); });   // сигнал снова медленный
        toTimebase(app, 14);
        runFor(app, 1500);
        CHECK(app.shown().store == Store::Packed && app.shown().length > 20'000 && std::llabs(int64_t(app.measurement().freqMilliHz) - 40'000) < 400);
    }
    App& app = freshApp(nullptr, true, 8, 8);              // рябь на большом медленном сигнале наложением не считается
    sim::setSignal([](double t) { return 3 * std::sin(6.283185307 * 40 * t) + 0.5 * std::sin(6.283185307 * 1.003e6 * t); });
    toTimebase(app, 14);
    runFor(app, 2000);
    CHECK(app.shown().store == Store::Packed && std::llabs(int64_t(app.measurement().freqMilliHz) - 40'000) < 1000);
}
static void rollSurvivesTheShift() {
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return std::sin(6.283185307 * 2 * t); });
    toTimebase(app, 18);
    runFor(app, 1500);
    const uint32_t before = app.shown().length;
    const auto volts = [&] {                               // синус от -1 до 1 В, где бы он ни стоял на экране
        const Measurement& m = app.measurement();
        return std::llabs(app.toUv(m.maxQ4 * 16) - 1'000'000) < 150'000 && std::llabs(app.toUv(m.minQ4 * 16) + 1'000'000) < 150'000;
    };
    CHECK(volts());
    app.press(KeyOk);
    for (int i = 0; i < 30; ++i) app.press(KeyUp);
    runFor(app, 1000);
    CHECK(app.shown().length > before && app.scene().groundY == kWaveH / 2 - 30);
    CHECK(volts());
    CHECK(app.scene().seenTop == 0 || app.scene().seenBottom == kWaveH);
    app.press(KeyRun);                                     // и после STOP
    settle(app);
    CHECK(app.shown().length > before && volts());
    app.press(KeyRun);                                     // новая лента берёт сдвиг уже со входа
    runFor(app, 1500);
    CHECK(app.scene().groundY == kWaveH / 2 - 30 && volts());
    sim::setSignal([](double t) { return 6 * std::sin(6.283185307 * 2 * t); });   // зашкал: нужен настоящий сдвиг
    runFor(app, 1500);
    const uint32_t clipped = app.shown().length;
    app.press(KeyDown);
    runFor(app, 200);
    CHECK(app.shown().length < clipped);
}
static void tapeKeepsTheEnvelope() {
    // 1 кГц при 4 тыс. выборок/с попадал в одни и те же места волны: вместо ровной полосы по ленте ползли две.
    static double hz;
    for (double f : {1000.03, 2000.05, 437.0, 9999.7}) for (int tb : {17, 18, 19, 20}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = f;
        sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * hz * t); });
        toTimebase(app, tb);
        runFor(app, double(kTimebaseNs[tb]) * 1e-5 + 500);
        const double full = 3e6 / kUvPerCode[2];
        int whole = 0;
        for (int x = 5; x < 295; ++x) whole += (app.view().col[x].hi - app.view().col[x].lo) / 16.0 > full * 0.9;
        CHECK(app.shown().store == Store::Peak && whole == 290);
        CHECK(app.measurement().periodic && std::fabs(double(app.measurement().freqMilliHz) / 1000 / f - 1) < 0.01);
        const Measurement& m = app.measurement();
        const double mean = m.meanQ8 / 256.0, rms = std::sqrt(std::max(0.0, double(m.meanSqQ8) / 256 - mean * mean));
        CHECK(std::fabs(rms * 2.828 / full - 1) < 0.08);
        CHECK(app.acquisition().stats().scanGaps == 0);
        sim::setSignal([](double) { return 0.0; });        // сигнал убрали: прежней частоты на экране быть не должно
        runFor(app, double(kTimebaseNs[tb]) * 1.4e-5 + 500);
        CHECK(!app.measurement().periodic);
    }
}
static void autoShowsWhatItCannotTrigger() {
    // Уровень не пересекается, а разбор фронтов 1 МГц отстаёт от DMA: кадр обязан появиться, а AUTO найти сигнал.
    static double hz;
    for (double f : {1e6, 700e3, 500e3}) for (int tb : {10, 11, 13}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = f;
        sim::setSignal([](double t) { return std::fmod(t * hz, 1.0) < 0.5 ? 3.3 : 0.0; });
        toTimebase(app, tb);
        runFor(app, 300);
        CHECK(eachRecord(app, 2000, [](const Record&) {}) >= 5);
        app.press(KeyAuto);
        runFor(app, 5000);
        CHECK(app.acquisition().record().triggered && std::fabs(double(app.measurement().freqMilliHz) / 1000 / f - 1) < 0.01);
        CHECK(kTimebaseNs[app.timebase()] <= 1000);
    }
}
static void strongFilterLetsGo() {
    // Сигнал уменьшился, и порог от прежнего размаха ему уже не достать: Normal обязан вернуться к обычному.
    for (int tb : {5, 9, 11}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * 1000 * t); });
        setItem(app, MenuPage::Trigger, MenuItem::Noise, 1);
        toTimebase(app, tb);
        app.press(KeyTrig);
        runFor(app, 1000);
        sim::setSignal([](double t) { return 0.55 * std::sin(6.283185307 * 1000 * t); });
        runFor(app, 800);
        CHECK(eachRecord(app, 1000, [](const Record&) {}) > 10);
    }
}
static void levelStaysAtTheEdge() {
    // Широкий гистерезис у края шкалы урезается сам и не сдвигает уровень.
    TriggerConfig c;
    c.level = 220; c.hyst = 60;
    Scanner s;
    s.configure(c);
    CHECK(s.config().level == 220);
    CHECK((events(c, raw({100, 180, 200, 210, 219, 221, 255, 100}), 8) == std::vector<uint64_t>{5}));
    c.level = 30; c.type = TrigType::Fall;
    CHECK((events(c, raw({100, 50, 35, 31, 29, 0, 100}), 7) == std::vector<uint64_t>{4}));
}
static void holdoffKeepsTheOnlyEvent() {
    for (uint32_t ms : {100u, 500u}) for (double at : {0.004, 0.06, 0.2, 0.35}) {
        sim::reset();
        static double when;
        when = at;
        sim::setSignal([](double t) { return t > when && t < when + 1e-4 ? 30.0 : -30.0; });
        Acquisition a;
        CaptureConfig c;
        c.period = 120; c.store = Store::Packed; c.pre = c.post = 10'000; c.mode = TrigMode::Normal; c.pretrigger = 30;
        c.holdoffCycles = ms * 1000 * 120;
        a.start(c);
        CHECK(capture(a, 1500) && a.record().triggered && code(a.record(), uint32_t(a.record().trigQ16 >> 16) + 20) > 200);
    }
}
static void holdoffSurvivesBusySignal() {
    // Импульсы каждые 10 мкс, нужные (6 и 8 мкс) приходят пачкой раз в 1 мс. Разбор фронтов чуть медленнее выборки, а удержание
    // не даёт взять замену сразу. После паузы без событий, например от нажатий, прибор берёт запасное: оно обязано уцелеть.
    for (double pause : {20.0, 150.0, 400.0}) for (int pretrigger : {3, 9}) {
        sim::reset();
        sim::setSignal([](double t) {
            const double us = std::fmod(t * 1e6, 1000);
            const int n = int(us / 10);
            return us - n * 10 < (n < 60 ? 2 : n < 85 ? 3 : n < 95 ? 4 : n < 99 ? 6 : 8) ? 30.0 : -30.0; });
        CaptureConfig c;
        c.period = 12; c.live = true; c.pre = c.post = 504; c.pretrigger = pretrigger * 10; c.mode = TrigMode::Normal;
        c.holdoffCycles = 5000 * 120;
        c.trigger.type = TrigType::PulseHigh; c.trigger.cond = WidthCond::Longer; c.trigger.width = 50;
        Acquisition a;
        a.setScanCost(18);
        for (int i = 0; i < 12; ++i) {
            a.start(c);
            const bool caught = capture(a, 200);
            CHECK(caught && a.record().triggered);
            if (!caught) break;
            // Перед триггером импульс длиннее 5 мкс: окно вокруг события цело, а не затёрто.
            const Record& r = a.record();
            const uint32_t t = uint32_t(r.trigQ16 >> 16);
            CHECK(t >= c.pre && r.length >= t + c.post);
            for (uint32_t k = 3; k < 50; ++k) if (code(r, t - k) < 128) { CHECK(!"импульс перед триггером короче 5 мкс"); break; }
            sim::advance(uint64_t(pause * 120'000) + 4'567ull * uint32_t(i));
        }
        CHECK(a.stats().lateStops == 0);
    }
}
// Меандр с периодом us, а раз в 10 мс импульс 8 мкс с тишиной вокруг.
static double rareInBusy(double t, double us) {
    const double u = std::fmod(t * 1e6, 10'007);
    return u < 8 ? 3.0 : u < 12 || u > 10'003 ? 0.0 : std::fmod(u, us) < us / 2 ? 3.0 : 0.0;
}
static void busySignalNeverStopsNormal() {
    // Разбор частых фронтов отстаёт от DMA. Предзапись при этом терять нельзя, иначе кадра не будет никогда.
    static double period;
    uint32_t late = 0, few = 0, total = 0, real = 0, none = 0;
    // Потом с ценами повыше: на приборе рисование и расчёты бывают дольше, чем в симуляторе.
    for (double slower : {1.0, 1.5, 2.5}) for (bool longer : {false, true}) for (double us : {2.0, 1.0}) for (int tb : {8, 9, 10, 12, 14}) {
        App& app = freshApp(nullptr, true, 8, 8);
        sim::slower = slower;
        app = App();
        app.begin(8, 12, 48, true, 8);                     // цена поиска как на приборе
        withoutPopup(app);
        period = us;
        if (longer) sim::setSignal([](double t) { return rareInBusy(t, period); });
        else sim::setSignal([](double t) { return std::fmod(t * 1e6, period * 0.99988) < period / 2 ? 3.0 : 0.0; });
        toTimebase(app, tb);
        levelTo(app, 1'500'000);
        Settings& s = const_cast<Settings&>(app.settings());
        if (longer) { s.type = TrigType::PulseHigh; s.cond = WidthCond::Longer; s.widthNs = 5000; }   // 5 мкс
        s.holdoff = 1;                                     // 100 мкс
        app.press(KeyTrig);
        runFor(app, 300);
        const uint32_t before = app.acquisition().stats().lateStops;
        int good = 0;
        eachRecord(app, 1000, [&](const Record& r) { good += r.triggered; });
        CHECK(good > 0 || slower > 2);
        none += !good;
        total += good;
        few += good < (tb == 14 || slower > 2 ? 3 : 6);
        late += app.acquisition().stats().lateStops - before;
        if (slower == 1) real = late;
    }
    // Зависит от того, как длительность рисования легла на период сигнала. С настоящими ценами поздних остановок нет.
    // С завышенными поиск занял бы больше 100% времени, и 15 млн/с прибор не включил бы: там они бывают, но кадры должны идти.
    // Перебор 27.12.2026, цена куска 740...920 и 36 длительностей рисования, всего 180 прогонов: с настоящими ценами 0, с завышенными
    // до 1,5% кадров, мало кадров до 4 раз из 60, ни одного 3 раза на все прогоны. Без подстройки куска поздних остановок 80%.
    if (late || few) std::printf("  %u late stops in %u frames, few frames %u times, none %u\n", unsigned(late), unsigned(total), unsigned(few), unsigned(none));
    CHECK(real == 0 && late * 100 <= total * 3 && few <= 6 && none <= 1);
}
static void fastSquareIsNotRetaken() {
    // На несколько мегагерц фронтов в разы больше, чем успевает разобрать поиск. Разбег перед разрешённым местом стоил тысяч выборок,
    // и на 50 мкс/дел, где запись занимает почти всё кольцо, снятое затиралось и захват начинался заново.
    static double hz;
    for (const TrigMode mode : {TrigMode::Auto, TrigMode::Normal}) for (int tb : {5, 6, 7, 8})
        for (double mhz : {1.0, 2.0, 2.5, 3.0, 4.0, 5.0, 6.0, 7.0}) {
            App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
            hz = mhz * 1.00023e6;
            sim::setSignal([](double t) { return std::fmod(t * hz, 1.0) < 0.5 ? 3.3 : 0.0; });
            levelTo(app, 1'650'000);
            toTimebase(app, tb);
            if (mode == TrigMode::Normal) app.press(KeyTrig);
            runFor(app, 300);
            const Acquisition::Stats before = app.acquisition().stats();
            int good = 0;
            eachRecord(app, 300, [&](const Record& r) { good += r.triggered; });
            const Acquisition::Stats& s = app.acquisition().stats();
            const unsigned late = s.lateStops - before.lateStops, gaps = s.scanGaps - before.scanGaps;
            if (late || gaps || good < 10) std::printf("  %s %d us, %.1f MHz: %u late, %u gaps, %d frames\n", mode == TrigMode::Auto ? "auto" : "normal", int(kTimebaseNs[tb] / 1000), mhz, late, gaps, good);
            CHECK(!late && !gaps && good >= 10);
        }
}
// Одна волна размахом 2,8 В: синус, треугольник или меандр с фронтами 70 нс, какие даёт щуп X1.
static double fastWave(int shape, double hz, double t) {
    const double u = t * hz - std::floor(t * hz);
    if (shape == 0) return 1.65 + 1.4 * std::sin(6.283185307 * u);
    if (shape == 1) return 0.25 + 2.8 * (u < 0.5 ? 2 * u : 2 - 2 * u);
    const double tau = 32e-9 * hz, a = std::exp(-0.5 / tau), low = a / (1 + a);
    return 0.25 + 2.8 * (u < 0.5 ? 1 - (1 - low) * std::exp(-u / tau) : (1 - low) * std::exp(-(u - 0.5) / tau));
}
static void missedPeriodsAreCounted() {
    // При трёх-четырёх выборках на период в нижнюю четверть размаха попадает не каждая волна. Подъёмы считались через раз:
    // на приборе меандр 6 МГц выглядел как 4,6, а 4,5 как 4,4.
    static double hz;
    static int shape;
    for (int fast20 : {0, 1}) for (shape = 0; shape < 3; ++shape) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::noiseCodes = 1;
        hz = 1e6;
        sim::setSignal([](double t) { return fastWave(shape, hz, t); });
        levelTo(app, 1'650'000);
        if (fast20) setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        for (int tb : {3, 5}) for (double mhz : {2.0, 3.3, 3.9, 4.3, 4.7, 5.2, 5.8, 6.3, 6.9, 7.3}) {
            toTimebase(app, tb);
            hz = mhz * 1.00137e6;
            runFor(app, 700);
            const Measurement& m = app.measurement();
            const double per = 120e6 / hz / app.shown().period;
            const bool right = m.periodic && (m.doubtful || rateIs(app, hz, 0.002)) && (m.noDuty || std::abs(m.dutyPermille - 500) < 60);
            CHECK(m.noDuty == (per < 3.1) && m.doubtful == (per < 2.484));
            if (!right) std::printf("  20M %d shape %d tb %d %.1f MHz, %.2f samples: %s %.3f MHz, duty %d\n", fast20, shape, tb, mhz, per, m.periodic ? "shows" : "hidden", double(m.freqMilliHz) / 1e9, m.dutyPermille);
            CHECK(right);
        }
    }
    // После STOP на экране десяток выборок. Сдвиг картинки не должен прятать частоту.
    for (int tb : {kFastest, 0}) for (double mhz : {4.42, 4.6, 4.75}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        shape = 0;
        hz = mhz * 1e6;
        sim::setSignal([](double t) { return fastWave(shape, hz, t); });
        levelTo(app, 1'650'000);
        toTimebase(app, tb);
        runFor(app, 600);
        app.press(KeyRun);
        settle(app);
        app.press(KeyOk);
        for (int k = 0; k < 24; ++k) {
            app.press(KeyLeft);
            settle(app);
            CHECK(app.measurement().periodic && std::fabs(double(app.measurement().freqMilliHz) / 1000 / hz - 1) < 0.03);
        }
    }
}
static void fastSignalIsNotKilohertz() {
    // 2 мс/дел, запись редкая, частоту даёт быстрая проверка на 15 млн/с. У неё волны тоже терялись, сигнал казался рваным,
    // и на экран попадали килогерцы наложения: синус 4 МГц выглядел как 3,3 кГц.
    // А почти кратные частоте выборки дают в Peak ровные биения: 5 МГц плюс 60 миллионных выглядели как 300 Гц.
    // Точно кратные сюда не входят: выборки стоят на месте, и частота честно пропадает через раз.
    static double hz;
    static int shape;
    for (shape = 0; shape < 3; ++shape) for (double mhz : {1.9, 2.4, 2.50015, 2.6, 2.8, 3.2, 3.7501, 4.0, 4.4, 5.0001, 5.0003, 7.50045}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = mhz * 1e6;
        sim::setSignal([](double t) { return fastWave(shape, hz, t); });
        levelTo(app, 1'650'000);
        toTimebase(app, 12);
        runFor(app, 1500);
        bool right = true;
        for (int k = 0; k < 5; ++k) {
            runFor(app, 300);
            const Measurement& m = app.measurement();
            right &= m.periodic ? std::fabs(double(m.freqMilliHz) / 1000 / hz - 1) < 0.01 : mhz > 4.8;
        }
        if (!right) std::printf("  shape %d, %.1f MHz: %.1f Hz\n", shape, mhz, app.measurement().periodic ? double(app.measurement().freqMilliHz) / 1000 : 0.0);
        CHECK(right);
    }
}
static void singleSurvivesBusyTail() {
    // Событие раньше полной предзаписи, а сразу за ним частые фронты: поиск замены отстаёт, но первое событие терять нельзя.
    static double period;
    for (double us : {2.0, 3.0, 4.0, 5.0}) for (int pretrigger : {2, 5, 9}) {
        sim::reset();
        period = us;
        sim::setSignal([](double t) { const double u = t * 1e6 - 100;
            return u < 0 ? -30.0 : u < 8 ? 30.0 : u < 16 ? -30.0 : std::fmod(u, period) < period / 2 ? 30.0 : -30.0; });
        CaptureConfig c;
        c.period = 12; c.live = true; c.pre = c.post = 504; c.pretrigger = pretrigger * 10; c.mode = TrigMode::Single;
        c.trigger.type = TrigType::PulseHigh; c.trigger.cond = WidthCond::Longer; c.trigger.width = 50;
        Acquisition a;
        a.setScanCost(12);
        a.start(c);
        CHECK(capture(a, 100) && a.record().triggered && a.stats().lateStops == 0);
    }
}
// Место события от 0 до 1. Равный шаг не годится: события шли бы в такт провалам поиска.
static double scattered(uint32_t k) {
    k = (k ^ 61) ^ k >> 16; k *= 9; k ^= k >> 4; k *= 0x27D4EB2D; k ^= k >> 15;
    return double(k) / 4294967296.0;
}
static void watchedShareIsTrue() {
    // Событие надо не только увидеть, но и сохранить с окном до него: доля на экране обещает именно это.
    for (uint32_t pre : {504u, 9000u}) {
        sim::reset();
        sim::noiseCodes = 0;
        sim::setSignal([](double t) {                      // раз в 100 мс в случайном месте, вокруг меандр 200 кГц
            const double us = t * 1e6;
            const uint32_t k = uint32_t(us / 100'000);
            const double u = us - k * 100'000.0 - 3000 - scattered(k) * 90'000;
            return u >= 0 && u < 8 ? 30.0 : u >= -2 && u < 10 ? -30.0 : std::fmod(us, 5) < 2.5 ? 30.0 : -30.0; });
        CaptureConfig c;
        c.period = 12; c.live = true; c.pre = pre; c.post = 504; c.pretrigger = 50; c.mode = TrigMode::Normal;
        c.trigger.type = TrigType::PulseHigh; c.trigger.cond = WidthCond::Longer; c.trigger.width = 50;
        Acquisition a;
        a.setScanCost(12);
        const uint64_t end = 10'000ull * 120'000;
        int caught = 0;
        double shown = 0, time = 0;
        while (hal::now() < end) {
            a.start(c);
            const uint64_t from = hal::now();
            int share = -1;
            while (hal::now() < end && a.poll() != Acquisition::State::Done) share = a.watchPercent();
            caught += a.state() == Acquisition::State::Done;
            if (share >= 0) { shown += share * double(hal::now() - from); time += double(hal::now() - from); }
        }
        CHECK(time > 0 && std::fabs(shown / time - caught) < 15);   // событий сто, поэтому пойманные сразу в процентах
    }
}
static void watchTextDoesNotBlink() {
    // Пачки частых фронтов то мешают поиску, то нет. Надпись не должна прыгать со 100% и обратно: рисование прерывает поиск.
    for (double ms : {130.0, 200.0}) {
        static double every;
        every = ms;
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) { return std::fmod(t * 1e3, every) < 6 && std::fmod(t * 1e6, 1.0) < 0.5 ? 3.0 : 0.0; });
        toTimebase(app, 5);
        levelTo(app, 1'500'000);
        setItem(app, MenuPage::Trigger, MenuItem::Type, 3);
        setItem(app, MenuPage::Trigger, MenuItem::Condition, 1);
        app.press(KeyTrig);
        runFor(app, 3000);
        int stops = 0;
        bool was = false;
        for (const uint64_t end = hal::now() + 6000ull * 120'000; hal::now() < end;) {
            app.tick();
            const auto st = app.acquisition().state();
            const bool idle = st != Acquisition::State::Search && st != Acquisition::State::Tail;
            stops += idle && !was;
            was = idle;
        }
        CHECK(stops <= 4 && app.watchShown() >= 0);
    }
}
static void themeSparesTheCapture() {
    // Смена темы заливает весь экран. Медленный захват в это время идёт, и найденное событие терять нельзя.
    for (int tb : {10, 12, 14}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) { return std::fmod(t * 1000, 1.0) < 0.5 ? 3.3 : 0.0; });
        toTimebase(app, tb);
        levelTo(app, 1'500'000);
        app.press(KeyTrig);
        runFor(app, 500);
        for (int k = 0; k < 20; ++k) {
            setItem(app, MenuPage::Display, MenuItem::Theme, 1);
            runFor(app, 150 + 3.7 * k);
        }
        CHECK(app.acquisition().stats().lateStops == 0);
    }
}
static void secondPressDoesNotFreeze() {
    // Второе нажатие попадает в запись настроек от первого. Ждать, пока выйдет срок в секунду, захват не должен.
    // Нужный миг зависит от того, сколько рисуется экран, поэтому паузы перебираем с запасом.
    for (double gap = 20; gap < 45; gap += 0.25) {
        App& app = withoutPopup(freshApp("dc", false, 12));
        toTimebase(app, 5);
        app.press(KeyTrig);
        runFor(app, 238);
        app.press(KeyRight);
        runFor(app, gap);
        app.press(KeyRight);
        runFor(app, 150);
        CHECK(app.acquisition().state() != Acquisition::State::Idle);
    }
}
static void holdoffIsNotSearched() {
    // Пока идёт удержание, фронты разбирать незачем: иначе поиск отстаёт и пропускает место сразу после него.
    for (uint32_t cost : {12u, 20u, 24u}) {
        sim::reset();
        sim::setSignal([](double t) {
            const double us = std::fmod(t * 1e6, 1000);
            const int n = int(us / 10);
            return us - n * 10 < (n < 60 ? 2 : n < 85 ? 3 : n < 95 ? 4 : n < 99 ? 6 : 8) ? 30.0 : -30.0; });
        CaptureConfig c;
        c.period = 12; c.live = true; c.pre = c.post = 504; c.pretrigger = 50; c.mode = TrigMode::Normal;
        c.holdoffCycles = 20'000 * 120;
        c.trigger.type = TrigType::PulseHigh; c.trigger.cond = WidthCond::Longer; c.trigger.width = 50;
        Acquisition a;
        a.setScanCost(cost);
        uint64_t waited = 0;
        for (uint32_t i = 0; i < 20; ++i) {
            a.start(c);
            const uint64_t from = hal::now();
            CHECK(capture(a, 500));
            waited += hal::now() - from;
            sim::advance(40ull * 120'000 + i * 7919);
        }
        CHECK(waited / 20 < 25ull * 120'000 && a.stats().scanGaps == 0);
    }
    // Импульс начался до места, откуда смотрим: он всё равно длиннее. А короткий остаток длинным не считается.
    TriggerConfig t;
    t.type = TrigType::PulseHigh; t.cond = WidthCond::Longer; t.width = 5;
    CHECK((events(t, raw({200, 200, 200, 200, 200, 200, 200, 100, 100, 200, 200, 100}), 64) == std::vector<uint64_t>{7}));
    CHECK(events(t, raw({200, 200, 200, 100, 100, 200, 200, 100}), 64).empty());
}
static void suddenEdgesSpareTheEvent() {
    // Единственное событие ждёт в запасе, и тут начинаются частые фронты: поиск замедляется сразу, без предупреждения.
    static double quiet;
    for (int i = 0; i < 40; ++i) {
        sim::reset();
        quiet = 1000 + i * 15;
        sim::setSignal([](double t) { const double u = t * 1e6 - 200;
            return u < 0 ? -30.0 : u < 8 ? 30.0 : u < quiet ? -30.0 : std::fmod(u, 1) < 0.5 ? 30.0 : -30.0; });
        CaptureConfig c;
        c.period = 12; c.live = true; c.pre = c.post = 504; c.pretrigger = 50; c.mode = TrigMode::Normal;
        c.holdoffCycles = 5000 * 120;
        c.trigger.type = TrigType::PulseHigh; c.trigger.cond = WidthCond::Longer; c.trigger.width = 50;
        Acquisition a;
        a.setScanCost(i % 2 ? 18 : 12);
        a.start(c);
        CHECK(capture(a, 60) && a.record().triggered);
    }
}
static void aliasIsNotInvented() {
    // Шум без сигнала и короткие пачки ровного периода не имеют: режим не должен ни включаться, ни мигать.
    static uint32_t x;
    for (int kind = 0; kind < 3; ++kind) for (int tb : {13, 15}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        if (kind == 0) sim::noiseCodes = 12;
        if (kind == 0) sim::setSignal([](double) { return 0.0; });
        if (kind == 1) sim::setSignal([](double t) { const double u = std::fmod(t, 1e-3); return u < 50e-6 && std::fmod(u, 5e-6) < 2.5e-6 ? 3.0 : 0.0; });
        if (kind == 2) sim::setSignal([](double) { x = x * 1664525u + 1013904223u; return double(x >> 16) / 65536 * 3; });
        toTimebase(app, tb);
        runFor(app, 300);
        int peaks = 0;
        const int n = eachRecord(app, 4000, [&](const Record& r) { peaks += r.store == Store::Peak; });
        CHECK(n > 5 && peaks == 0);
    }
}
static void lastPulseFollows() {
    // Редкие импульсы и сменившаяся ширина: надпись обязана появиться и обновиться.
    static double width;
    const auto says = [](App& app, const char* a, const char* b) {
        for (int i = 0; i < app.scene().texts; ++i) if (std::strstr(app.scene().text[i].text, a) || std::strstr(app.scene().text[i].text, b)) return true;
        return false;
    };
    for (double every : {1e-3, 0.3}) {
        static double step;
        step = every;
        width = 333e-9;
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) { return std::fmod(t, step) < width ? 0.0 : 3.0; });
        levelTo(app, 1'500'000);
        setItem(app, MenuPage::Trigger, MenuItem::Type, 4);
        setItem(app, MenuPage::Trigger, MenuItem::Condition, 1);
        setItem(app, MenuPage::Trigger, MenuItem::Width, 1);
        app.press(KeyTrig);
        toTimebase(app, 2);
        runFor(app, 6000);
        CHECK(app.watchShown() >= 0 && says(app, "\x04 300ns", "\x04 400ns"));
        width = 733e-9;
        runFor(app, 14'000);
        CHECK(says(app, "\x04 700ns", "\x04 800ns"));
    }
}
static void normalTapeKeepsSamples() {
    // Acquire: Normal. На ленте сами выборки: после STOP видна форма, а не только размах.
    App& tape = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return std::min(1.0, 0.2 + t / 20) * 1.5 * std::sin(6.283185307 * 50 * t); });   // плавный пуск, сеть 50 Гц
    setAcquire(tape, Acquire::Normal);
    toTimebase(tape, 21);                                  // 2 с/дел
    runFor(tape, 26'000);
    CHECK(tape.shown().store == Store::Packed && tape.acquisition().stats().scanGaps == 0);
    const auto height = [&](int x) { return int(tape.view().col[x].hi) - int(tape.view().col[x].lo); };
    CHECK(height(20) * 3 < height(290) * 2);               // нарастание видно
    tape.press(KeyRun);
    settle(tape);
    const Record& r = tape.shown();
    CHECK(r.length > 24'000 && r.period == 120'000);       // 20 точек на период
    reboot(tape);
    CHECK(tape.settings().acquire == Acquire::Normal);

}
// Подпись числа голубая: оно посчитано по всей записи.
static bool byRecord(App& app, const char* name) {
    const Scene& s = app.scene();
    for (int i = 0; i < s.texts; ++i) if (!std::strcmp(s.text[i].text, name)) return s.text[i].color == s.theme->ground;
    CHECK(false);
    return false;
}
// Area: Record. Выброс раз в 300 мкс на экране 1 мкс почти никогда не виден, а в записи около 1 мс он есть всегда.
// Уровень, гистерезис и автонастройка при этом по-прежнему живут по экрану.
static void areaMeasuresTheRecord() {
    for (int lang : {0, 1}) {
        const char* const vpp = "Vpp";
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        const_cast<Settings&>(app.settings()).russian = gRussian = lang;
        sim::setSignal([](double t) { return std::fmod(t, 301e-6) < 0.3e-6 ? 3.0 : 1.5 + 0.4 * std::sin(6.283185307 * 1e6 * t); });
        levelTo(app, 1'500'000);
        toTimebase(app, kFastest);
        // Кадр, где выброс попал на экран, для сравнения не годится.
        const auto calm = [&] {
            for (int k = 0; k < 40; ++k) {
                runFor(app, 300);
                if (app.toUv(app.measurement().max * 256) < 2'200'000) return true;
            }
            return false;
        };
        CHECK(calm() && std::fabs(shownValue(app, vpp) - 0.8) < 0.15 && !byRecord(app, vpp));
        setItem(app, MenuPage::Measure, MenuItem::Area, 1);
        CHECK(app.settings().whole && calm());
        CHECK(std::fabs(shownValue(app, vpp) - 1.9) < 0.2 && byRecord(app, vpp) && byRecord(app, "Rms") && !byRecord(app, lang ? "Част"_ru : "Freq"));
        app.press(KeyRun);                                 // после STOP выбор действует сразу, на ту же запись
        settle(app);
        runFor(app, 300);
        CHECK(!app.running() && std::fabs(shownValue(app, vpp) - 1.9) < 0.2 && byRecord(app, vpp));
        setItem(app, MenuPage::Measure, MenuItem::Area, 1);
        runFor(app, 300);
        CHECK(!app.settings().whole && !byRecord(app, vpp));
        setItem(app, MenuPage::Measure, MenuItem::Area, 1);
        app.press(KeyRun);
        setItem(app, MenuPage::Display, MenuItem::Trace, 3);   // среднее есть только для экрана
        runFor(app, 1500);
        CHECK(app.settings().average && !byRecord(app, vpp) && shownValue(app, vpp) < 1.2);
        runFor(app, 2500);
        reboot(app);
        CHECK(app.settings().whole);
        gRussian = false;
    }
}
// HD усредняет слишком быструю волну в линию. Числа тогда из быстрой проверки, а не из записи: размах настоящий, но подпись обычная.
// С медленным сигналом она снова голубая.
static void areaIsHonestInHd() {
    static double hz;
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    hz = 333;
    sim::setSignal([](double t) { return std::fmod(t * hz, 1.0) < 0.5 ? 3.3 : 0.0; });
    levelTo(app, 1'600'000);
    setAcquire(app, Acquire::Hd);
    setItem(app, MenuPage::Measure, MenuItem::Area, 1);
    toTimebase(app, 14);
    for (double f : {333.0, 1.0003e6, 333.0}) {
        hz = f;
        runFor(app, 2500);
        CHECK(app.shown().store == Store::Hd && says(app, "ALIAS") == (f > 1e6) && byRecord(app, "Vpp") == (f < 1e6));
        CHECK(std::fabs(shownValue(app, "Vpp") - 3.3) < 0.2 && rateIs(app, f));
    }
}
// Цифры второго события подряд меряются с опозданием, по спрятанному окну: записи уже нет, и голубой подписи тоже.
static void areaAdmitsTheLostRecord() {
    static double at;
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    at = 1e9;
    sim::setSignal([](double t) { return (t >= at && t < at + 5e-6) || (t >= at + 0.1 && t < at + 0.1 + 5e-6) ? 2.0 : t >= at + 0.1 + 150e-6 && t < at + 0.1 + 155e-6 ? 3.0 : 0.0; });
    setItem(app, MenuPage::Measure, MenuItem::Area, 1);
    levelTo(app, 1'000'000);
    toTimebase(app, 5);
    app.press(KeyTrig);
    runFor(app, 1500);
    at = double(hal::now()) / hal::kCpuHz + 1e-3;
    runFor(app, 60);
    runFor(app, 1000);
    CHECK(app.measurement().valid && std::fabs(shownValue(app, "Vpp") - 2) < 0.2 && !byRecord(app, "Vpp"));
}
// Десятый пункт не входит в экран: список прокручивается, в заголовке номер. Недорисованных строк не остаётся.
static void longMenuScrolls() {
    App& app = withoutPopup(freshApp("sine", true, 8, 8));
    app.press(KeyMenu); app.press(KeyOk);
    const int n = app.menu().count();
    CHECK(app.menu().page == MenuPage::Measure && n == Menu::kRows);
    app.press(KeyRun);
    settle(app);
    // Прокрутка на строку: в каждой строке теперь то, что было в следующей.
    static uint16_t was[sim::kW * sim::kH];
    for (int i = 0; i < n - 2; ++i) app.press(KeyDown);
    settle(app);
    CHECK(app.menu().top() == 0);
    std::copy(std::begin(sim::screen), std::end(sim::screen), was);
    app.press(KeyDown);
    settle(app);
    CHECK(app.menu().top() == 1);
    bool same = true;
    for (int y = kPlotY + 20; y < kPlotY + 8 * 20; ++y) for (int x = 161; x < 320; ++x) same &= sim::screen[y * sim::kW + x] == was[(y + 20) * sim::kW + x];
    CHECK(same);
    app.press(KeyDown);                                    // по кругу на первый пункт
    for (Key k : {KeyDown, KeyUp}) for (int i = 0; i < n + 2; ++i) {
        app.press(k);
        settle(app);
        const Menu& m = app.menu();
        CHECK(m.line() >= 1 && m.line() < Menu::kRows && m.item(m.line() - 1 + m.top()) == m.item(m.row));
        app.press(KeyOk);                                  // переключение перерисовывает именно свою строку
        settle(app);
        CHECK(wholeFrame(app));
    }
}
static void aliasCheckIsSeparate() {
    // Проверка работает при любом Acquire, на Peak сам переходит только Auto, а выключатель убирает и её, и паузу.
    int records[2] = {};
    for (Acquire acq : kAcquires) for (int off : {0, 1}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) { return std::fmod(t * 1.0003e6, 1.0) < 0.5 ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        setAcquire(app, acq);
        if (off) setItem(app, MenuPage::Root, MenuItem::AliasCheck, 1);
        CHECK(app.settings().aliasCheck == !off);
        toTimebase(app, 14);
        runFor(app, 2500);
        const Store want = acq == Acquire::Hd ? Store::Hd : acq == Acquire::Peak || (acq == Acquire::Auto && !off) ? Store::Peak : Store::Packed;
        CHECK(app.shown().store == want);
        const char* said = nullptr;
        for (int i = 0; i < app.scene().texts; ++i) if (const char* t = std::strstr(app.scene().text[i].text, "ALIAS")) said = t;
        CHECK((said != nullptr) == (!off && acq != Acquire::Peak));
        if (said) CHECK(!std::strcmp(said, "ALIAS") && says(app, "Peak") == (acq == Acquire::Auto));
        const bool right = app.measurement().periodic && std::fabs(double(app.measurement().freqMilliHz) / 1.0003e9 - 1) < 0.01;
        if (!off) CHECK(right);
        if (acq == Acquire::Normal) {
            sim::setSignal([](double t) { return 1.6 + std::sin(6.283185307 * 1000 * t); });
            toTimebase(app, 11);
            runFor(app, 1000);
            records[off] = eachRecord(app, 4000, [](const Record&) {});
        }
        if (off) { runFor(app, 2500); reboot(app); CHECK(!app.settings().aliasCheck && app.settings().acquire == acq && app.settings().popup == PopupSize::Off); }
    }
    CHECK(records[1] > records[0]);
    std::printf("  кадров за 4 с на 1 мс/дел: с проверкой %d, без неё %d\n", records[0], records[1]);
}
static bool says(App& app, const char* word) {
    for (int i = 0; i < app.scene().texts; ++i) if (std::strstr(app.scene().text[i].text, word)) return true;
    return false;
}
// Карта послесвечения укорачивает запись до 3k, и рядом с размером написано почему. Где яркость считается по самой записи, пометки нет.
static void phosphorExplainsTheDepth() {
    for (int lang : {0, 1}) for (bool on : {false, true}) for (int tb : {2, 7, 8}) {
        App& app = withoutPopup(freshApp("square", true, 8, 8));
        if (lang) setItem(app, MenuPage::System, MenuItem::Language, 1);
        if (on) setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        toTimebase(app, tb);
        for (bool stopped : {false, true}) {
            if (stopped) app.press(KeyRun);
            runFor(app, 700);
            const bool map = on && tb <= 7;
            CHECK(app.running() != stopped && std::any_of(app.scene().text, app.scene().text + app.scene().texts, [&](const TextItem& t) { return !std::strcmp(t.text, lang ? "Послесв"_ru : "Persist"); }) == map);
            CHECK(app.capacity() == (map ? 3072 : 15'360) || (stopped && app.capacity() > 0));
        }
    }
}
static bool rateIs(App& app, double want, double tolerance) {
    const Measurement& m = app.measurement();
    const bool ok = m.periodic && std::fabs(double(m.freqMilliHz) / 1000 / want - 1) < tolerance;
    if (!ok) std::printf("    частота %.1f вместо %.1f Гц\n", m.periodic ? double(m.freqMilliHz) / 1000 : 0.0, want);
    return ok;
}
static double volts(App& app) { return double(app.toUv(int(app.measurement().meanQ8))) / 1e6; }
static double acRms(App& app) {
    const Measurement& m = app.measurement();
    const double mean = m.meanQ8 / 256.0;
    return std::sqrt(std::max(0.0, double(m.meanSqQ8) / 256 - mean * mean)) * kUvPerCode[kRanges[app.range()].gain] / 1e6;
}
static void narrowPulsesKeepTheirRate() {
    // Импульс короче точки Peak: в ней сразу и низ, и верх. Каждый такой импульс считаем один раз, в обе стороны.
    static double hz;
    static bool dip;
    for (Acquire acq : {Acquire::Auto, Acquire::Peak}) for (bool down : {false, true}) for (double f : {100.3, 300.7, 1000.9}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = f;
        dip = down;
        sim::setSignal([](double t) { return (std::fmod(t * hz, 1.0) < 20e-6 * hz) != dip ? 3.0 : 0.0; });
        setAcquire(app, acq);
        toTimebase(app, 17);
        runFor(app, 2000);
        CHECK(app.shown().store == Store::Peak && rateIs(app, f));
    }
}
// ALIAS появляется раньше настоящего наложения: на 500 мкс/дел у 1 МГц 2,5 точки на период, и Rms по ним уже занижен.
static void aliasWarnsEarly() {
    for (int tb : {9, 10, 11, 12}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::setSignal([](double t) { return std::fmod(t * 1.0003e6, 1.0) < 0.5 ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        toTimebase(app, tb);
        runFor(app, 1500);
        CHECK(says(app, "ALIAS") == (tb >= 10) && says(app, "Peak") == (tb >= 11));
        CHECK(rateIs(app, 1.0003e6));
    }
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));     // пять точек на период: ещё не предупреждаем
    sim::setSignal([](double t) { return std::sin(6.283185307 * 500.3e3 * t); });
    toTimebase(app, 10);
    runFor(app, 1500);
    CHECK(!says(app, "ALIAS"));
}
// Зашкал не вытесняет вид записи: Peak остаётся строкой ниже.
static void clipKeepsAcquireName() {
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return 100 * std::sin(6.283185307 * 100 * t); });
    setAcquire(app, Acquire::Peak);
    toTimebase(app, 14);
    runFor(app, 1500);
    int clip = -1, peak = -1;
    for (int i = 0; i < app.scene().texts; ++i) {
        const TextItem& t = app.scene().text[i];
        if (!std::strcmp(t.text, "CLIP")) clip = t.y;
        if (!std::strcmp(t.text, "Peak")) peak = t.y;
    }
    CHECK(clip >= 0 && peak > clip);
}
// Надписи поверх графика не накладываются друг на друга и не выходят за поле.
static void textsDoNotOverlap() {
    int widths = 0;
    for (int lang : {0, 1}) for (bool menu : {false, true}) for (bool cursors : {false, true}) for (int trace : {0, 4}) for (int kind : {0, 1, 2, 3, 4, 5, 6, 7}) {
        // 3, 4: быстрый сигнал пропал, а Normal ждёт слишком короткий импульс, 4 ещё и сообщение; 5: ждёт с пропусками, на экране глаз;
        // 6: длинные импульсы кончились, остались частые короткие: глаз, ALIAS и ширина; 7: зашкал, HD с усреднением и ALIAS
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        if (lang) setItem(app, MenuPage::System, MenuItem::Language, 1);
        static double hz;
        const bool lost = kind == 3 || kind == 4;
        hz = kind == 1 || lost || kind >= 6 ? 1.0003e6 : 1e3;
        sim::setSignal([](double t) { return std::fmod(t * hz, 1.0) < 0.5 ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        for (const MenuItem m : {MenuItem::Period, MenuItem::Avg}) setItem(app, MenuPage::Measure, m, 1);
        if (trace) setItem(app, MenuPage::Display, MenuItem::Trace, trace);
        toTimebase(app, kind == 1 || lost || kind == 7 ? 14 : kind == 5 ? 6 : 11);
        if (cursors) app.longPress(KeyOk);
        if (kind == 2) { sim::setSignal([](double) { return 0.0; }); app.press(KeyTrig); }
        if (kind == 5) {
            setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
            sim::setSignal([](double) { return 0.0; });
            app.press(KeyTrig);
        }
        if (kind == 6) {
            static double until;
            until = 1e9;
            sim::setSignal([](double t) { return (t < until && std::fmod(t, 2e-3) < 20e-6) || std::fmod(t * hz, 1.0) < 0.5 ? 3.3 : 0.0; });
            app.press(KeyTrig);
            Settings& set = const_cast<Settings&>(app.settings());
            set.type = TrigType::PulseHigh;
            set.cond = WidthCond::Longer;
            set.widthNs = 20'000;
            setItem(app, MenuPage::Trigger, MenuItem::Holdoff, 1);
            runFor(app, 2000);
            until = 0;
        }
        if (kind == 7) {
            sim::setSignal([](double t) { return std::fmod(t * hz, 1.0) < 0.5 ? 100.0 : -100.0; });
            setAcquire(app, Acquire::Hd);
            const_cast<Settings&>(app.settings()).average = 3;
        }
        if (lost) {
            app.press(KeyTrig);
            runFor(app, 1500);
            sim::setSignal([](double) { return 0.0; });
            Settings& set = const_cast<Settings&>(app.settings());   // 100% не пишем, а на том же месте предупреждение о ширине
            set.type = TrigType::PulseHigh;
            set.cond = WidthCond::Shorter;
            set.widthNs = 200;
            setItem(app, MenuPage::Trigger, MenuItem::Holdoff, 1);
        }
        if (menu && kind != 4) app.press(KeyMenu);
        runFor(app, 3000);
        // Ширина появляется, когда в запись попал импульс, это дело случая. Ждём её, иначе тест зависел бы от любого сдвига времени.
        for (int k = 0; kind == 6 && k < 40 && !says(app, "\x03"); ++k) runFor(app, 100);
        if (kind == 4) {                                        // седьмой замер: прибор ответит сообщением
            setItem(app, MenuPage::Measure, MenuItem::Max, 1);
            if (menu) app.press(KeyMenu);
            runFor(app, 700);
            CHECK(lang || says(app, "6 values"));
        }
        const Scene& s = app.scene();
        if (lost) CHECK(says(app, lang ? "ШИРИНА"_ru : "WIDTH"));
        if (kind == 7) {                                        // при меню рядом с ALIAS число кадров не помещается
            CHECK(says(app, lang ? "ЗАШКАЛ"_ru : "CLIP") && says(app, "ALIAS"));
            CHECK(says(app, "HD") == !(menu && cursors) && says(app, lang ? "Сред "_ru : "Avg ") >= !menu);
        }
        if (kind == 5) CHECK(says(app, "\x08"));
        if (kind == 6) CHECK(says(app, "\x08") && says(app, "ALIAS"));
        widths += kind == 6 && says(app, "\x03");
        for (int i = 0; i < s.texts; ++i) if (s.text[i].text[0] == 8) CHECK(s.text[i].y <= kFieldY + 43);   // ниже место ширины и сообщений
        int rows = 0;
        for (int i = 0; i < s.texts; ++i) {
            const TextItem& a = s.text[i];
            const int aw = textW(a.text, a.font), ah = fontH(a.font);
            rows += a.y > kFieldY + kWaveH / 2;
            CHECK(a.x >= kFieldX && a.x + aw <= kFieldX + kWaveW && a.y >= kFieldY && a.y + ah <= kFieldY + kWaveH);
            for (int j = 0; j < i; ++j) {
                const TextItem& b = s.text[j];
                const bool over = a.x < b.x + textW(b.text, b.font) && b.x < a.x + aw && a.y < b.y + fontH(b.font) && b.y < a.y + ah;
                if (over) std::printf("  lang %d, menu %d, cursors %d, trace %d, kind %d: '%s' over '%s'\n", lang, menu, cursors, trace, kind, a.text, b.text);
                CHECK(!over);
            }
        }
        CHECK(rows >= 6);                                       // замеры внизу
    }
    CHECK(widths);                                              // все строки справа хоть раз были вместе
}
// У предела счёта прибор показывает прочерк, а не треть частоты выборки. AUTO такие сигналы всё равно находит.
// Кварц 8 МГц: на 20 млн/с это 2,5 выборки на период. Частота ещё верна, а заполнение уже нет. Выше 8,05 МГц частота и период
// красные со знаком вопроса.
// Выборки стоят в пяти местах волны, поэтому сигнал точно кратный и с уходом, как у настоящих кварцев.
static void crystalIsShown() {
    static double hz, amp;
    const auto row = [](App& app, const char* name) -> const TextItem& {
        const Scene& s = app.scene();
        for (int i = 0; i + 1 < s.texts; ++i) if (!std::strcmp(s.text[i].text, name)) return s.text[i + 1];
        CHECK(false);
        return s.text[0];
    };
    for (Theme const* theme : {&kDark, &kLight}) for (double a : {1.4, 0.4}) for (double f : {8e6, 8.00016e6, 7.9992e6, 8.1e6}) {
        const bool doubt = f > 8.05e6;
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = f;
        amp = a;
        sim::setSignal([](double t) { return 1.65 + amp * std::sin(6.283185307 * hz * t); });
        levelTo(app, 1'650'000);
        if (theme == &kLight) setItem(app, MenuPage::Display, MenuItem::Theme, 1);
        setItem(app, MenuPage::Measure, MenuItem::Period, 1);
        toTimebase(app, 1);
        runFor(app, 700);
        CHECK(app.measurement().doubtful && std::strchr(row(app, "Freq").text, '?'));            // 15 млн/с: меньше двух выборок, видно отражение
        setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        for (int k = 0; k < 5; ++k) {
            runFor(app, 310);
            CHECK(rateIs(app, f, 0.002) && app.measurement().doubtful == doubt);
            CHECK(!std::strcmp(row(app, "Freq").text, doubt ? "8.10MHz?" : "8.00MHz") && row(app, "Freq").color == (doubt ? theme->bad : theme->text));
            CHECK(!std::strcmp(row(app, "Per").text, doubt ? "123ns?" : "125ns") && row(app, "Per").color == (doubt ? theme->bad : theme->text));
            CHECK(!std::strcmp(row(app, "Duty").text, "--") && row(app, "Vpp").color == theme->text);
        }
        app.press(KeyRun);                                     // после STOP то же по снятой записи
        settle(app);
        CHECK(rateIs(app, f, 0.002) && app.measurement().doubtful == doubt && !std::strcmp(row(app, "Duty").text, "--"));
        app.press(KeyRun);
        hz = 1e6;                                              // пометка не прилипает к нормальному сигналу
        runFor(app, 700);
        CHECK(rateIs(app, 1e6) && !app.measurement().doubtful && !app.measurement().noDuty && !std::strcmp(row(app, "Freq").text, "1.00MHz") && row(app, "Freq").color == theme->text);
    }
}
// На 100 нс/дел в окне два десятка выборок. После STOP частота бралась по ним и ошибалась на проценты, хотя по записи она верна.
static void stopKeepsTheFastRate() {
    static double mhz;
    for (bool fast20 : {false, true}) for (double f : {5.2, 5.9, 6.7, 7.0, 7.3728, 7.9}) {
        if ((f > 6.04) != fast20) continue;
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::noiseCodes = 1;
        mhz = f;
        sim::setSignal([](double t) { return dividedSquare(mhz, t); });
        levelTo(app, 1'650'000);
        if (fast20) setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        toTimebase(app, kFastest);
        const double real = 80e6 / (std::floor(40.0 / f * 256 + 0.5) / 256) / 2;
        for (int k = 0; k < 12; ++k) {
            runFor(app, 300 + k * 7);
            app.press(KeyRun);
            settle(app);
            CHECK(!app.running() && rateIs(app, real, 0.002) && app.measurement().noDuty);
            app.press(KeyRun);
        }
    }
}
// Последний кадр AUTO остаётся на экране, если сразу нажать STOP. Пометки на нём те же, что и всегда.
static void autosetMarksTheLimit() {
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return 1.65 + 1.4 * std::sin(6.283185307 * 8.5e6 * t); });
    app.press(KeyAuto);
    int ms = 0;
    const auto setting = [&app] {
        static remote::Text t;
        t = {};
        app.report(t);
        return std::string(t.data(), t.size()).find("state=SET") != std::string::npos;
    };
    CHECK(setting());
    while (setting() && ++ms < 5000) runFor(app, 1);
    app.press(KeyRun);
    runFor(app, 600);
    CHECK(!app.running() && rateIs(app, 8.5e6) && app.measurement().doubtful && app.measurement().noDuty);
    CHECK(says(app, "8.50MHz?"));
}
static void limitOfCountingIsAdmitted() {
    static double hz;
    for (bool fast20 : {false, true}) for (double f : {4.6e6, 5.53e6, 6.2e6, 7.03e6, 9.03e6}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = f;
        sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * hz * t); });
        if (fast20) setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        app.press(KeyAuto);
        runFor(app, 3000);
        const double rate = fast20 ? 20e6 : 15e6, seen = f < rate / 2 ? f : rate - f;     // быстрее половины выборки: отражение
        CHECK(app.timebase() == kFastest && rateIs(app, seen));
        CHECK(app.measurement().noDuty == (seen > rate / 3.1) && app.measurement().doubtful == (seen > rate * 0.4025));
    }
    for (double f : {2.9e6, 4.1e6, 5.3e6}) {                   // то же у быстрой проверки перед медленной развёрткой: у неё 15 млн/с
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = f;
        sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * hz * t); });
        toTimebase(app, 14);
        runFor(app, 2000);
        CHECK(f < 4.8e6 ? says(app, "ALIAS") && rateIs(app, f) : !app.measurement().periodic);   // выше ALIAS не обещан
    }
}
// STOP, пока Single дописывает запись: пойманное событие остаётся на экране и в памяти.
static void stopKeepsTheCaughtEvent() {
    static double at;
    for (int tb : {14, 16, 19}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        at = 1e9;
        sim::setSignal([](double t) { return t >= at ? 3.0 : 0.0; });
        levelTo(app, 1'500'000);
        toTimebase(app, tb);
        app.press(KeyTrig); app.press(KeyTrig);
        const double window = double(windowCycles(tb)) / hal::kCpuHz;
        runFor(app, window * 700);
        at = double(hal::now()) / hal::kCpuHz;
        runFor(app, window * 200);
        CHECK(app.running());
        app.press(KeyRun);
        runFor(app, 300);
        const Record& r = app.shown();
        CHECK(!app.running() && r.length && r.triggered && !r.lost);
        const uint32_t trig = uint32_t(r.trigQ16 >> 16);
        CHECK(trig > 10 && trig + 10 < r.length && code(r, trig - 5) + 20 < code(r, trig + 5));
    }
    App& app = withoutPopup(freshApp("dc", true, 8, 8));       // события не было: сохранять нечего
    levelTo(app, 3'000'000);
    app.press(KeyTrig); app.press(KeyTrig);
    runFor(app, 300);
    app.press(KeyRun);
    runFor(app, 100);
    CHECK(!app.running());
}
static void tapeForgetsTheOldSignal() {
    // Проверка на ленте одна, при запуске. Если размах стал другим, её частота уже ни о чём не говорит.
    const auto fast = [](double t) { return std::fmod(t * 1.0053e6, 1.0) < 0.5 ? 3.3 : 0.0; };
    const auto mains = [](double t) { return 1.5 * std::sin(6.283185307 * 50 * t) + 0.35 * std::sin(6.283185307 * 100.3e3 * t); };
    const auto pickup = [](double t) { return 0.35 * std::sin(6.283185307 * 100.3e3 * t); };
    for (Acquire acq : {Acquire::Auto, Acquire::Normal, Acquire::Peak, Acquire::Hd}) {
        const bool warns = acq != Acquire::Peak;
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        setAcquire(app, acq);
        sim::setSignal(fast);
        toTimebase(app, 17);
        runFor(app, 2000);
        CHECK(rateIs(app, 1.0053e6) && says(app, "ALIAS") == warns);
        if (acq != Acquire::Hd) {                          // в HD быстрый сигнал сглажен в линию, от постоянного его не отличить
            sim::setSignal([](double) { return 1.0; });
            runFor(app, 2500);
            CHECK(!app.measurement().periodic && !says(app, "ALIAS"));
        }
        App& line = withoutPopup(freshApp(nullptr, true, 8, 8));   // ровно кратен выборке: на ленте прямая, а сигнал на месте
        setAcquire(line, acq);
        sim::setSignal([](double t) { return std::fmod(t * 1e6 + 0.2, 1.0) < 0.5 ? 3.3 : 0.0; });
        runFor(line, 500);
        toTimebase(line, 17);
        runFor(line, 2000);
        CHECK(rateIs(line, 1e6) && says(line, "ALIAS") == warns);
        if (acq == Acquire::Normal) {                      // на приборе кварцы чуть расходятся, и снятый сигнал лента узнаёт
            App& real = withoutPopup(freshApp(nullptr, true, 8, 8));
            setAcquire(real, acq);
            sim::setSignal([](double t) { return std::fmod(t * 1.00002e6, 1.0) < 0.5 ? 3.3 : 0.0; });
            toTimebase(real, 17);
            runFor(real, 2000);
            CHECK(rateIs(real, 1.00002e6) && says(real, "ALIAS"));
            sim::setSignal([](double) { return 0.0; });
            runFor(real, 2500);
            CHECK(!real.measurement().periodic && !says(real, "ALIAS"));
        }
        App& net = withoutPopup(freshApp(nullptr, true, 8, 8));
        setAcquire(net, acq);
        sim::setSignal(mains);
        toTimebase(net, 17);
        runFor(net, 2000);
        CHECK(rateIs(net, 50) && !says(net, "ALIAS"));
        App& late = withoutPopup(freshApp(nullptr, true, 8, 8));   // лента запущена на одной наводке, сеть включили потом
        setAcquire(late, acq);
        sim::setSignal(pickup);
        toTimebase(late, 17);
        runFor(late, 1500);
        sim::setSignal(mains);
        runFor(late, 2500);
        CHECK(rateIs(late, 50) && !says(late, "ALIAS"));
    }
}
static void fewPointsKeepTheRate() {
    // От двух до четырёх точек на период: выборки не каждый раз достают до порога счёта, и часть периодов терялась.
    static double hz, duty;
    struct Case { double hz, duty; };
    for (int average : {0, 3}) for (const Case& c : {Case{97'600, 0}, Case{90'900, 0}, Case{80'100, 0}, Case{71'400, 0.3}, Case{60'300, 0.3}}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = c.hz;
        duty = c.duty;
        sim::setSignal([](double t) { return duty > 0 ? (std::fmod(t * hz, 1.0) < duty ? 3.0 : 0.0) : 1.5 + 1.5 * std::sin(6.283185307 * hz * t); });
        levelTo(app, 1'500'000);
        if (average) setItem(app, MenuPage::Display, MenuItem::Trace, average); else setAcquire(app, Acquire::Normal);
        toTimebase(app, 14);
        runFor(app, 2500);
        CHECK(app.shown().store == Store::Packed && rateIs(app, c.hz));
    }
}
static void averageLeavesPeak() {
    // Auto уже перешёл на Peak, потом выбрали усреднение. Для него нужны выборки, и прибор должен к ним вернуться.
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * 200'300 * t); });
    toTimebase(app, 12);
    runFor(app, 1500);
    CHECK(app.shown().store == Store::Peak);
    setItem(app, MenuPage::Display, MenuItem::Trace, 3);
    runFor(app, 2000);
    CHECK(app.shown().store == Store::Packed && says(app, "Avg "));
}
static void idlePeakWarns() {
    // Выбран Peak, но на 500 мкс/дел складывать ещё нечего: это обычные выборки, и обманывают они так же.
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * 1.9003e6 * t); });
    setAcquire(app, Acquire::Peak);
    toTimebase(app, 10);
    runFor(app, 1500);
    CHECK(app.shown().store == Store::Packed && rateIs(app, 1.9003e6) && says(app, "ALIAS"));
}
static void quickMeanTakesWholePeriods() {
    static double hz;
    for (double f : {3500.7, 3800.3, 4200.9}) for (double lead : {0.0, 60.0, 130.0}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = f;
        sim::setSignal([](double t) { return 1.5 + 1.5 * std::sin(6.283185307 * hz * t); });
        runFor(app, 50 + lead / 1000);
        toTimebase(app, 17);
        runFor(app, 1500);
        CHECK(app.shown().store == Store::Peak && std::fabs(volts(app) - 1.5) < 0.06);
    }
}
static void hdAliasKeepsRms() {
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return std::fmod(t * 1.0003e6, 1.0) < 0.5 ? 3.3 : 0.0; });
    levelTo(app, 1'600'000);
    setAcquire(app, Acquire::Hd);
    toTimebase(app, 14);
    runFor(app, 2500);
    CHECK(app.shown().store == Store::Hd && says(app, "ALIAS") && rateIs(app, 1.0003e6));
    CHECK(std::fabs(acRms(app) / 1.65 - 1) < 0.05);
    CHECK(app.measurement().max - app.measurement().min > 3'000'000 / kUvPerCode[kRanges[app.range()].gain]);
}
static void peakDutyIsMarked() {
    // Заполнение по точкам Peak приблизительное, это видно на экране. Из быстрой проверки и из обычных выборок оно точное.
    static double hz, duty;
    struct Case { double hz, duty; Acquire acq; bool marked; };
    for (const Case& c : {Case{333, 0.000333, Acquire::Peak, true}, Case{333, 0.3, Acquire::Peak, true}, Case{333, 0.3, Acquire::Normal, false},
                          Case{1.0003e6, 0.3, Acquire::Peak, false}, Case{0, 0, Acquire::Peak, false}}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        hz = c.hz;
        duty = c.duty;
        sim::setSignal([](double t) { return hz > 0 && std::fmod(t * hz, 1.0) < duty ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        setAcquire(app, c.acq);
        toTimebase(app, 14);
        runFor(app, 2000);
        const Scene& s = app.scene();
        const char* shown = nullptr;
        for (int i = 0; i + 1 < s.texts; ++i) if (!std::strcmp(s.text[i].text, "Duty")) shown = s.text[i + 1].text;
        CHECK(shown && (shown[0] == '~') == c.marked);
        CHECK(app.measurement().periodic == (c.hz > 0));
        if (shown && !c.hz) CHECK(!std::strcmp(shown, "--"));
    }
}
static const char* measureText(const App& app, const char* name) {
    const Scene& s = app.scene();
    for (int i = 0; i + 1 < s.texts; ++i) if (!std::strcmp(s.text[i].text, name)) return s.text[i + 1].text;
    return "";
}
// Числа на экране, а не внутренние: формула Rms живёт в layoutText, и ошибку в ней измерения сами не покажут.
static double shownVolts(App& app, const char* name) {
    const char* t = measureText(app, name);
    if (*t == '~') ++t;
    char* e;
    const double v = std::strtod(t, &e);
    return *e == 'm' ? v / 1000 : *e == 'u' ? v / 1e6 : v;
}
static App& measuring(int range, int tb, bool average, Acquire acq = Acquire::Auto) {
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    const_cast<Settings&>(app.settings()).measures = MDuty | MVpp | MRms | MAvg | MMax | MMin;
    while (app.range() < range) app.press(KeyUp);
    if (average) setItem(app, MenuPage::Display, MenuItem::Trace, 4);      // 16 кадров
    if (acq != Acquire::Auto) setAcquire(app, acq);
    toTimebase(app, tb);
    return app;
}
static void voltsOnScreen() {
    // Меандр с заполнением 20% и 70%, положение нуля вверху и внизу. Целое число периодов на экране, иначе Rms зависел бы от места.
    static double duty;
    for (double d : {0.2, 0.7}) for (int shift : {0, 20, -20}) {
        App& app = measuring(3, 9, false);
        duty = d;
        sim::setSignal([](double t) { return std::fmod(t * 5000, 1.0) < duty ? 1.5 : -0.5; });
        app.press(KeyOk);
        for (int i = 0; i < std::abs(shift); ++i) app.press(shift > 0 ? KeyUp : KeyDown);
        app.press(KeyOk); app.press(KeyOk);
        levelTo(app, 500'000);
        runFor(app, 1200);
        const double avg = 2 * d - 0.5, rms = std::sqrt(d * 2.25 + (1 - d) * 0.25);
        const bool ok = std::fabs(shownVolts(app, "Rms") / rms - 1) < 0.02 && std::fabs(shownVolts(app, "Avg") - avg) < 0.03
            && std::fabs(shownVolts(app, "Max") - 1.5) < 0.12 && std::fabs(shownVolts(app, "Min") + 0.5) < 0.12
            && std::fabs(shownVolts(app, "Vpp") - 2) < 0.2 && std::fabs(std::atof(measureText(app, "Duty")) - d * 100) < 1;
        if (!ok) std::printf("  duty %.1f shift %d: Rms %s of %.3f, Avg %s of %.3f, Max %s, Min %s, Duty %s\n", d, shift, measureText(app, "Rms"), rms,
                             measureText(app, "Avg"), avg, measureText(app, "Max"), measureText(app, "Min"), measureText(app, "Duty"));
        CHECK(ok);
    }
}
static void weakRmsIsSteady() {
    // Среднее, отброшенное до 1/256 кода, добавляло в Rms до целого кода в квадрате: один шум показывал то 29, то 47 мВ.
    static double amp;
    for (double a : {0.0, 0.05, 0.1, 0.4}) {
        App& app = measuring(3, 9, false);
        amp = a;
        sim::setSignal([](double t) { return amp * std::sin(6.283185307 * 5003 * t); });
        runFor(app, 500);
        const double code = kUvPerCode[2] / 1e6, want = std::sqrt(a * a / 2 + (0.49 + 1 / 12.0) * code * code);
        for (int i = 0; i < 8; ++i) {
            runFor(app, 300);
            const double rms = shownVolts(app, "Rms");
            if (std::fabs(rms / want - 1) >= 0.04) std::printf("  amplitude %.2f: Rms %.4f of %.4f\n", a, rms, want);
            CHECK(std::fabs(rms / want - 1) < 0.04);
        }
    }
}
static void averageKeepsRms() {
    // Усреднение не должно занижать Rms быстрого сигнала ни в HD, где от него осталась линия, ни при трёх выборках на период.
    static double hz;
    struct Case { double hz; int tb; Acquire acq; };
    for (const Case& c : {Case{1000.3, 9, Acquire::Auto}, Case{2.0003e6, 9, Acquire::Auto}, Case{1.8e6, 9, Acquire::Normal}, Case{100.03e3, 13, Acquire::Auto},
                          Case{300.07e3, 14, Acquire::Normal}, Case{20.003e3, 13, Acquire::Hd}, Case{300.07e3, 12, Acquire::Hd}, Case{300.07e3, 13, Acquire::Hd},
                          Case{2.0003e6, 13, Acquire::Hd}, Case{2.0003e6, 14, Acquire::Hd}}) {
        App& app = measuring(3, c.tb, true, c.acq);
        hz = c.hz;
        sim::setSignal([](double t) { return 1.5 * std::sin(6.283185307 * hz * t); });
        runFor(app, 1500);
        for (int i = 0; i < 6; ++i) {
            runFor(app, 300);
            const double rms = shownVolts(app, "Rms"), vpp = shownVolts(app, "Vpp");
            const bool ok = app.averaged() > 1 && std::fabs(rms / 1.0607 - 1) < 0.03 && vpp > 2.5 && vpp < 3.3;
            if (!ok) std::printf("  %.0f Hz, tb %d, acquire %d: %d frames, Rms %.3f, Vpp %.2f\n", hz, c.tb, int(c.acq), app.averaged(), rms, vpp);
            CHECK(ok);
        }
    }
    // А один шум частоты не имеет, хотя фронты в нём находятся: числа по-прежнему от кривой, ради этого и усредняют.
    for (int tb : {9, 11}) {
        App& app = measuring(3, tb, true);
        sim::noiseCodes = 2;
        sim::setSignal([](double) { return 0.0; });
        runFor(app, 2500);
        if (shownVolts(app, "Rms") >= 0.035) std::printf("  noise, tb %d: %d frames, Rms %.3f\n", tb, app.averaged(), shownVolts(app, "Rms"));
        CHECK(app.averaged() == 16 && shownVolts(app, "Rms") < 0.035);           // в самом шуме 0,077 В
    }
}
static void idleModeIsExplained() {
    // HD и Peak на быстрой развёртке ничего не меняют: прибор обязан сказать, откуда они работают.
    App& app = freshApp("sine", true, 8, 8);
    toTimebase(app, 5);
    setAcquire(app, Acquire::Peak);
    CHECK(app.message() && std::strstr(app.message(), "Peak works from 1ms/div"));
    setAcquire(app, Acquire::Hd);
    CHECK(app.message() && std::strstr(app.message(), "HD works from 500\x7Fs/div"));
    runFor(app, 3000);
    toTimebase(app, 14);
    setAcquire(app, Acquire::Peak);
    CHECK(!app.message() && app.settings().acquire == Acquire::Peak);
    // Условие по ширине не подходит: на экране ширина настоящего импульса.
    App& wait = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) { return std::fmod(t, 1e-3) < 333e-9 ? 0.0 : 3.0; });
    levelTo(wait, 1'500'000);
    setItem(wait, MenuPage::Trigger, MenuItem::Type, 4);
    setItem(wait, MenuPage::Trigger, MenuItem::Condition, 1);
    wait.press(KeyTrig);
    toTimebase(wait, 2);
    runFor(wait, 4000);
    bool said = false;
    for (int i = 0; i < wait.scene().texts; ++i) said |= std::strstr(wait.scene().text[i].text, "\x04 300ns") || std::strstr(wait.scene().text[i].text, "\x04 400ns");
    CHECK(wait.watchShown() >= 0 && said);
}

// Самая быстрая развёртка: 100 нс/дел. Её номер -1, потому что остальные уже записаны в настройках и файлах.
static void fastestTimebase() {
    static double hz;
    for (double f : {1.0003e6, 3.0007e6, 5.0011e6}) {
        App& app = freshApp(nullptr, true, 8, 8);
        hz = f;
        sim::setSignal([](double t) { return std::fmod(t * hz, 1.0) < 0.5 ? 3.3 : 0.0; });
        app.press(KeyAuto);
        runFor(app, 3000);
        CHECK(app.timebase() == (f < 2e6 ? 0 : kFastest) && app.shown().triggered);
        setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        toTimebase(app, kFastest);
        app.press(KeyLeft);
        CHECK(app.timebase() == kFastest);                 // быстрее некуда
        runFor(app, 1000);
        CHECK(rateIs(app, f));
        setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        app.press(KeyTrig);
        runFor(app, 1000);
        CHECK(app.mode() == TrigMode::Normal && app.shown().triggered && app.shown().period == 8);
    }
    // Номер переживает и выключение, и файл.
    App& app = freshApp("sine1m", true, 12);
    toTimebase(app, kFastest);
    runFor(app, 4000);
    reboot(app);
    CHECK(app.timebase() == kFastest);
    runFor(app, 500);
    app.press(KeyRun);
    runFor(app, 500);
    app.longPress(KeyProbe);
    choose(app, 1);                                        // Raw
    app.press(KeyRun);
    toTimebase(app, 5);
    runFor(app, 500);
    openNewest(app);
    CHECK(app.viewing() && app.timebase() == kFastest);
}
// Послесвечение включают отдельно: просто люминофор на любой развёртке рисует одну запись полной глубины.
static void afterglowIsSeparate() {
    for (int tb : {kFastest, 2, 6, 7, 8}) for (int trace : {1, 2}) {
        App& app = withoutPopup(freshApp("square", true, 8, 8));
        toTimebase(app, tb);
        setItem(app, MenuPage::Display, MenuItem::Trace, trace);
        CHECK(bool(app.message()) == (trace == 2 && tb > 7));   // копить можно до 50 мкс/дел, дальше прибор говорит об этом
        if (app.message()) CHECK(!std::strcmp(app.message(), "Persistence up to 50\x7Fs/div"));
        runFor(app, 700);
        const bool map = trace == 2 && tb <= 7;
        CHECK((app.scene().map != nullptr) == map && (app.scene().dwell != nullptr) == !map);
        CHECK((app.shown().length > 10'000) == !map);
        runFor(app, 3000);
        reboot(app);
        CHECK(app.settings().phosphor && app.settings().afterglow == (trace == 2));
    }
    // Поиск без пауз невозможен, и в Normal на 20 мкс/дел послесвечения нет: подсказка это учитывает.
    for (bool normal : {false, true}) {
        App& app = withoutPopup(freshApp("square", true, 0, 8));
        runFor(app, 500);
        app.press(KeyHalf);
        toTimebase(app, 8);
        if (normal) app.press(KeyTrig);
        setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        char said[40];
        std::snprintf(said, sizeof said, "%s", app.message() ? app.message() : "");
        int tb = 8;
        while (tb > kFastest && !app.scene().map) { toTimebase(app, --tb); runFor(app, 700); }
        char want[40];
        std::snprintf(want, sizeof want, "Persistence up to %d\x7Fs/div", int(timebaseNs(tb) / 1000));
        if (std::strcmp(said, want)) std::printf("  normal %d: said %s, works up to %s\n", normal, said, want);
        CHECK(!std::strcmp(said, want));
    }
    // Записи прежней версии: люминофор там копил сам, а затуханий было три.
    for (int old : {0, 1, 2}) {
        sim::reset();
        Saved v, r;
        v.set.phosphor = v.set.afterglow = true;
        v.set.persist = 0;
        SettingsStore s;
        s.begin(Saved{});
        s.offer(v);
        for (int i = 0; i < 300; ++i) { sim::advance(hal::kCpuHz / 100); s.step(); }
        uint8_t* const d = sim::setSector + SettingsStore::kSlot;
        d[4 + 7] = uint8_t(old);
        d[4 + 24] = 0;
        const uint32_t c = crc32(d, 60);
        for (int i = 0; i < 4; ++i) d[60 + i] = uint8_t(c >> (8 * i));
        CHECK(SettingsStore().load(r) && r.set.phosphor && r.set.afterglow);
        CHECK(kFadeMs[r.set.persist] == (old == 0 ? 2000 : old == 1 ? 10'000 : 0));
    }
}
// Значений Holdoff стало больше: прежний номер значит прежнее время, а прежняя прошивка понимает новую запись.
static void holdoffKeepsItsTime() {
    constexpr uint32_t kOld[] = {0, 100, 1000, 5000, 20'000, 100'000, 500'000};
    const auto saved = [](const Saved& v) {
        sim::reset();
        SettingsStore s;
        Saved other;
        other.levelUv = 1;
        s.begin(other);
        s.offer(v);
        for (int i = 0; i < 300; ++i) { sim::advance(hal::kCpuHz / 100); s.step(); }
        return sim::setSector + SettingsStore::kSlot;
    };
    Saved v, r;
    for (int i = 0; i < kHoldoffCount; ++i) {
        v.set.holdoff = uint8_t(i);
        v.set.widthNs = 653'333;
        const uint8_t old = saved(v)[4 + 6];
        CHECK(SettingsStore().load(r) && r.set.holdoff == i && r.set.widthNs == 653'333);
        CHECK(old < std::size(kOld) && kOld[old] <= kHoldoffUs[i] && (old + 1 == int(std::size(kOld)) || kOld[old + 1] > kHoldoffUs[i]));
    }
    for (size_t old = 0; old < std::size(kOld); ++old) {
        uint8_t* const d = saved(v);
        d[4 + 4] = 6;                                      // 20 мкс
        d[4 + 6] = uint8_t(old);
        std::fill(d + 4 + 25, d + 4 + 30, uint8_t(0));     // ширины в наносекундах и нового номера ещё не было
        const uint32_t c = crc32(d, 60);
        for (int i = 0; i < 4; ++i) d[60 + i] = uint8_t(c >> (8 * i));
        CHECK(SettingsStore().load(r) && kHoldoffUs[r.set.holdoff] == kOld[old] && r.set.widthNs == 20'000);
    }
}
// Чем реже спад, тем он бледнее, но виден и тот, что бывает в одном периоде из ста.
static void afterglowGradesTheEdges() {
    App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
    sim::setSignal([](double t) {                          // спады через 2, 4 и 8 мкс: 90, 9 и 1%
        const double n = std::floor(t * 1e5), u = t * 1e6 - n * 10;
        const int k = int(int64_t(n) * 37 % 100);
        return u < (k < 90 ? 2 : k < 99 ? 4 : 8) ? 3.3 : 0.0; });
    levelTo(app, 1'600'000);
    setItem(app, MenuPage::Display, MenuItem::Trace, 2);
    setItem(app, MenuPage::Display, MenuItem::Persist, 2);
    toTimebase(app, 3);
    runFor(app, 6000);
    uint8_t alpha[16];
    app.phosphor().alphas(alpha);
    const auto edge = [&](double us) {
        double best = 0;
        const int x = kWaveW / 2 + int(us / 2 * kDivX);
        for (int i = x - 1; i <= x + 1; ++i) {
            double sum = 0;
            for (int y = 40; y < 80; ++y) sum += alpha[app.phosphor().level(i, y)];
            best = std::max(best, sum / 40);
        }
        return best;
    };
    std::printf("  edges: 90%% %.1f, 9%% %.1f, 1%% %.1f of 32, nothing %.1f\n", edge(2), edge(4), edge(8), edge(6));
    CHECK(edge(2) > edge(4) * 1.15 && edge(4) > edge(8) * 1.05 && edge(8) > 6 && edge(6) == 0);
}
// Dots с усреднением: точки не соединяются, шум падает, а форма заполняется по мере захватов.
static void averagedDotsStayDots() {
    for (int tb : {kFastest, 0}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::noiseCodes = 2;
        sim::setSignal([](double t) {                      // фронты по 100 нс: на мгновенных точки ложились бы всегда в одни места
            const double u = std::fmod(t * 1.00037, 1e-6) * 1e6;
            return 3.3 * std::clamp(u < 0.5 ? u * 10 : 6 - u * 10, 0.0, 1.0); });
        levelTo(app, 1'600'000);
        setItem(app, MenuPage::Trigger, MenuItem::Noise, 1);
        setItem(app, MenuPage::Display, MenuItem::Curve, 2);
        setItem(app, MenuPage::Display, MenuItem::Trace, 5);
        toTimebase(app, tb);
        runFor(app, 4000);
        CHECK(app.averaged() == 64 && app.view().dot > 0);
        int filled = 0, tall = 0;
        for (const Column c : app.view().col) { filled += c.lo <= c.hi; tall += c.hi > c.lo; }
        CHECK(filled > 200 && tall == 0);
        app.press(KeyRun);
        runFor(app, 500);
        setItem(app, MenuPage::Display, MenuItem::Curve, 1);   // после STOP линия проходит по накопленным точкам, без разрывов
        runFor(app, 500);
        int gaps = 0;
        for (int x = 10; x < kWaveW - 10; ++x) gaps += app.view().col[x].lo > app.view().col[x].hi;
        CHECK(app.averaged() == 64 && !app.view().dot && gaps == 0);
    }
}
// Рядом с меню длинное сообщение занимает две строки крупным шрифтом, а не одну мелким.
static void messagesAreLarge() {
    for (int russian : {0, 1}) for (Acquire a : {Acquire::Peak, Acquire::Hd}) {
        App& app = withoutPopup(freshApp("sine", true, 8, 8));
        if (russian) setItem(app, MenuPage::System, MenuItem::Language, 1);
        toTimebase(app, 5);
        runFor(app, 300);
        app.press(KeyMenu);
        while (app.menu().item(app.menu().row) != MenuItem::Acquire) app.press(KeyDown);
        while (app.settings().acquire != a) app.press(KeyRight);
        runFor(app, 300);
        int lines = 0;
        std::string all;
        for (int i = 0; i < app.scene().texts; ++i) {
            const TextItem& t = app.scene().text[i];
            if (t.color != app.scene().theme->focus) continue;
            CHECK(t.font == Font::Big && t.x >= kFieldX && t.x + textW(t.text, t.font) <= 161);
            all += (lines++ ? " " : "") + std::string(t.text);
        }
        CHECK(lines == 2 && app.message() && all == app.message());
        while (app.settings().acquire != Acquire::Auto) app.press(KeyRight);
        CHECK(!app.message() || a == Acquire::Peak);       // после Peak по пути идёт HD, у него своя подсказка
    }
}
// 20 млн/с кусками: пропавший импульс раз в 5 мс всё равно стоит в памяти на месте, а не где попался.
// След гаснет за обещанное время, как бы редко ни приходили захваты, а без захватов в Normal остаётся.
static void fadeTakesItsTime() {
    struct Case { double every; int steps; int from, to; };    // раз в столько секунд, нажатий от 10 с, гаснет между from и to мс
    for (const Case c : {Case{1.0, 3, 0, 1100}, Case{0.3, 3, 0, 1000}, Case{0.05, 3, 100, 1300}, Case{0.001, 5, 1000, 5200}}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        static double every, width;
        every = c.every;
        width = 8e-6;
        sim::setSignal([](double t) { return std::fmod(t, every) < width ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        setItem(app, MenuPage::Display, MenuItem::Trace, 2);
        setItem(app, MenuPage::Display, MenuItem::Persist, c.steps);
        toTimebase(app, 3);
        app.press(KeyTrig);
        runFor(app, 4000);
        const auto old = [&] {                             // полка между 4 и 8 мкс после фронта: у короткого импульса её нет
            const int x = kWaveW / 2 + 3 * kDivX, row = kWaveH / 2 - int(3.3 * kDivY);
            int n = 0;
            for (int y = row - 4; y <= row + 4; ++y) for (int i = x - 5; i <= x + 5; ++i) n += app.phosphor().level(i, y) > 0;
            return n;
        };
        CHECK(old() > 5);
        // Меняем ширину посреди паузы, считаем от первого захвата с новой.
        while (std::fmod(double(hal::now()) / hal::kCpuHz, every) < every / 2) app.tick();
        width = 2e-6;
        const uint32_t seen = app.acquisition().stats().records;
        while (app.acquisition().stats().records == seen) runFor(app, 1);
        int ms = 0;
        while (ms < 8000 && old()) { runFor(app, 10); ms += 10; }
        if (ms < c.from || ms > c.to) std::printf("  every %.3f s: gone in %d ms\n", c.every, ms);
        CHECK(ms >= c.from && ms <= c.to);
        sim::setSignal([](double) { return 0.0; });
        runFor(app, 3000);
        CHECK(!app.phosphor().empty());
    }
}
// Интервал неровный: предсказывать нечего, но и терять из-за этого события нельзя.
static void unevenEventIsNotLost() {
    static double spread;
    for (double s : {0.0, 0.03, 0.9}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        spread = s;
        sim::setSignal([](double t) {
            const double n = std::floor(t * 200);
            const double at = double(uint32_t(int64_t(n)) * 2654435761u >> 16) / 65536 * spread * 5e-3;
            return t - n / 200 >= at && t - n / 200 < at + 3e-6 ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        toTimebase(app, 3);
        app.press(KeyTrig);
        runFor(app, 1000);
        const uint32_t before = app.acquisition().stats().records;
        runFor(app, 3000);
        const int n = int(app.acquisition().stats().records - before);
        std::printf("  spread %.0f%%: %d records\n", s * 100, n);
        CHECK(app.shown().triggered && n > 50);       // неровное событие ждёт удачного куска 20 мс, поэтому с ровным не сравниваем
    }
}
static void rareEventStaysInPlace() {
    static double every;
    int all = 0, allOff = 0;
    for (double slower : {1.0, 2.0}) for (double ms : {1.7, 5.01, 11.3}) for (int tb : {3, 5}) {
        App& app = withoutPopup(freshApp(nullptr, true, 8, 8));
        sim::slower = slower;
        every = ms * 1000;
        sim::setSignal([](double t) { const double u = std::fmod(t * 1e6, every); return u < every - 20 && std::fmod(u, 10) < 5 ? 3.3 : 0.0; });
        levelTo(app, 1'600'000);
        setItem(app, MenuPage::Trigger, MenuItem::Type, 4);
        setItem(app, MenuPage::Trigger, MenuItem::Condition, 1);
        setItem(app, MenuPage::Root, MenuItem::Fast20, 1);
        toTimebase(app, tb);
        app.press(KeyTrig);
        runFor(app, 1000);
        uint32_t seen = app.acquisition().stats().records;
        int n = 0, off = 0;
        for (const uint64_t end = hal::now() + 120'000ull * 2000; hal::now() < end;) {
            app.tick();
            if (app.acquisition().stats().records == seen) continue;
            seen = app.acquisition().stats().records;
            const Record& r = app.acquisition().record();
            ++n;
            off += std::fabs(double(r.trigQ16) / 65536 * 100 / r.length - 30) > 0.3;
        }
        if (off || n < 15) std::printf("  every %.2f ms, tb %d, slower %.0f: %d records, %d off\n", ms, tb, slower, n, off);
        CHECK(n >= 15 && app.shown().period == hal::kCpuPeriod);
        all += n;
        allOff += off;
    }
    // Не ноль: при переборе длительностей рисования мимо места встаёт около 1% записей.
    CHECK(allOff * 50 <= all);
    sim::slower = 1;
}

int main(int argc, char** argv) {
    struct T { const char* name; void (*fn)(); };
    const T tests[] = {{"adcBits", adcBits}, {"hysteresisRejectsNoise", hysteresisRejectsNoise},
        {"chunksDoNotMatter", chunksDoNotMatter}, {"pairKeysKeepOrder", pairKeysKeepOrder},
        {"fastSearchMatchesSimple", fastSearchMatchesSimple}, {"cellsMatchSamples", cellsMatchSamples}, {"pulseWidth", pulseWidth},
        {"pretriggerIsExact", pretriggerIsExact}, {"triggerStaysInMemory", triggerStaysInMemory}, {"autoHoldoffStillTriggers", autoHoldoffStillTriggers},
        {"autoNeverFreezes", autoNeverFreezes}, {"rareEventKeepsItsRecord", rareEventKeepsItsRecord}, {"normalOddsAreKept", normalOddsAreKept},
        {"earlyEventFillsTheScreen", earlyEventFillsTheScreen}, {"earlyEventIsKept", earlyEventIsKept},
        {"singleFillsTheRecord", singleFillsTheRecord}, {"singleKeepsTheFirstEdge", singleKeepsTheFirstEdge}, {"depthSurvivesTheMode", depthSurvivesTheMode}, {"phosphorExplainsTheDepth", phosphorExplainsTheDepth}, {"aliasWarnsEarly", aliasWarnsEarly}, {"clipKeepsAcquireName", clipKeepsAcquireName}, {"textsDoNotOverlap", textsDoNotOverlap}, {"limitOfCountingIsAdmitted", limitOfCountingIsAdmitted}, {"crystalIsShown", crystalIsShown}, {"stopKeepsTheFastRate", stopKeepsTheFastRate}, {"autosetMarksTheLimit", autosetMarksTheLimit}, {"stopKeepsTheCaughtEvent", stopKeepsTheCaughtEvent}, {"phosphorFadesSmoothly", phosphorFadesSmoothly}, {"noRareEventMissed", noRareEventMissed},
        {"gapsAreReported", gapsAreReported}, {"lostSamplesAreReported", lostSamplesAreReported},
        {"modes", modes}, {"holdoff", holdoff}, {"triggerPointIsStable", triggerPointIsStable},
        {"timebases", timebases}, {"numbers", numbers}, {"frequency", frequency},
        {"autosetFindsSignals", autosetFindsSignals}, {"autosetFindsPulses", autosetFindsPulses}, {"autosetIgnoresSpikes", autosetIgnoresSpikes},
        {"screenNormal", screenNormal}, {"screenPeak", screenPeak}, {"screenHd", screenHd},
        {"longRecord", longRecord}, {"slowRoll", slowRoll}, {"rollKeepsPulses", rollKeepsPulses}, {"peakCatchesShortPulses", peakCatchesShortPulses},
        {"hdReducesNoise", hdReducesNoise}, {"triggerPointInAllStores", triggerPointInAllStores},
        {"dwellBrightness", dwellBrightness}, {"phosphorKeepsRareEvents", phosphorKeepsRareEvents},
        {"untriggeredDoesNotSmear", untriggeredDoesNotSmear}, {"lostPcDoesNotHang", lostPcDoesNotHang},
        {"heldKeyLendsThePad", heldKeyLendsThePad}, {"heldKeyFineTunes", heldKeyFineTunes}, {"otherKeyCancelsHeld", otherKeyCancelsHeld}, {"menuKeyRefinesTheLast", menuKeyRefinesTheLast}, {"heldKeySurvivesBounce", heldKeySurvivesBounce}, {"probeKeyTakesReference", probeKeyTakesReference}, {"cancelledAutoRestores", cancelledAutoRestores}, {"autoKeepsTheOffset", autoKeepsTheOffset},
        {"keysShortLongRepeat", keysShortLongRepeat}, {"stoppedRecordCanBeBrowsed", stoppedRecordCanBeBrowsed},
        {"shortPressIsNeverMissed", shortPressIsNeverMissed},
        {"stopNeverHangs", stopNeverHangs}, {"singleKeepsTheEvent", singleKeepsTheEvent},
        {"missesAreHonest", missesAreHonest}, {"singleCatchesAll", singleCatchesAll},
        {"fifteenCatchesAll", fifteenCatchesAll}, {"fifteenWhereItFits", fifteenWhereItFits}, {"busySignalIsCaptured", busySignalIsCaptured},
        {"fallbacksCatchAll", fallbacksCatchAll}, {"slowSearchIsAdmitted", slowSearchIsAdmitted}, {"cpuCaptureMeasures", cpuCaptureMeasures},
        {"voltsAreRight", voltsAreRight}, {"probeKeepsTrigger", probeKeepsTrigger}, {"zeroAdjust", zeroAdjust}, {"voltsAdjust", voltsAdjust}, {"calibrationStorage", calibrationStorage},
        {"settingsSurvive", settingsSurvive}, {"defaultsResetCursors", defaultsResetCursors}, {"settingsWhileWaiting", settingsWhileWaiting}, {"settingsStorage", settingsStorage}, {"columnsKeepEveryCode", columnsKeepEveryCode}, {"rmsAndMean", rmsAndMean},
        {"atMostSixMeasures", atMostSixMeasures}, {"stopBeforeFirstRecord", stopBeforeFirstRecord},
        {"impossibleWidthIsAdmitted", impossibleWidthIsAdmitted}, {"selfTestDoesNotSpoilPhosphor", selfTestDoesNotSpoilPhosphor},
        {"interruptedEraseOfSettings", interruptedEraseOfSettings}, {"interruptedEraseOfCalibration", interruptedEraseOfCalibration}, {"failedWriteKeepsStockNumbers", failedWriteKeepsStockNumbers},
        {"slowPeriodIsPrecise", slowPeriodIsPrecise}, {"shotIsTheScreen", shotIsTheScreen}, {"shotKeepsTheRoll", shotKeepsTheRoll}, {"shotAtAnyDrawSpeed", shotAtAnyDrawSpeed}, {"slowShotKeepsEvents", slowShotKeepsEvents}, {"voltsRowFollowsProbe", voltsRowFollowsProbe},
        {"reportFits", reportFits},
        {"fileStorage", fileStorage}, {"filePowerLoss", filePowerLoss}, {"compression", compression},
        {"savedRecordComesBack", savedRecordComesBack}, {"pictureIsTheScreen", pictureIsTheScreen}, {"saveQuestion", saveQuestion},
        {"rareEventInNormal", rareEventInNormal}, {"keptWindowIsTrue", keptWindowIsTrue}, {"normalKeepsTheLastEvent", normalKeepsTheLastEvent}, {"keptEventIsNeverStale", keptEventIsNeverStale}, {"keptSurvivesTheWait", keptSurvivesTheWait}, {"numbersFollowTheLastEvent", numbersFollowTheLastEvent}, {"tapeComesBackWhole", tapeComesBackWhole}, {"zeroLeavesTheEvent", zeroLeavesTheEvent}, {"keptOnRarePaths", keptOnRarePaths}, {"filesSpareTheRoll", filesSpareTheRoll}, {"fileKeepsItsVolts", fileKeepsItsVolts},
        {"savedOverTheList", savedOverTheList}, {"settingsDoNotBreakWaiting", settingsDoNotBreakWaiting},
        {"fileList", fileList}, {"unsavedRecordIsAsked", unsavedRecordIsAsked}, {"damagedRecordsAreRefused", damagedRecordsAreRefused},
        {"russianText", russianText}, {"menuRowsFit", menuRowsFit}, {"popupShowsTheValue", popupShowsTheValue}, {"popupFits", popupFits}, {"popupKeepsSearching", popupKeepsSearching}, {"firstEventDrawsOnce", firstEventDrawsOnce}, {"russianKeysAreSafe", russianKeysAreSafe},
        {"screenAverage", screenAverage}, {"averageCutsNoise", averageCutsNoise}, {"averageKeepsFastSignals", averageKeepsFastSignals}, {"averageKeepsItsPlace", averageKeepsItsPlace}, {"averageSkipsStrayFrames", averageSkipsStrayFrames}, {"averageFollowsTheSignal", averageFollowsTheSignal}, {"averageStartsOnTheEdge", averageStartsOnTheEdge}, {"averageLeavesSevenMegahertz", averageLeavesSevenMegahertz}, {"averageLeavesTheRealSeven", averageLeavesTheRealSeven}, {"averageForgetsOldDots", averageForgetsOldDots},
        {"referenceStaysPut", referenceStaysPut}, {"referenceIsOnlyDrawing", referenceIsOnlyDrawing},
        {"blindPartIsShaded", blindPartIsShaded},
        {"batteryScale", batteryScale}, {"batteryOnScreen", batteryOnScreen}, {"batteryIsNeverStale", batteryIsNeverStale}, {"batterySparesAuto", batterySparesAuto}, {"batterySparesNormal", batterySparesNormal}, {"batterySparesSingle", batterySparesSingle}, {"batterySparesWaiting", batterySparesWaiting},
        {"curveStyles", curveStyles}, {"dotsFillThePhosphor", dotsFillThePhosphor}, {"curveIsOnlyDrawing", curveIsOnlyDrawing}, {"curveKeepsThePhosphor", curveKeepsThePhosphor},
        {"strongFilterFollowsTheNoise", strongFilterFollowsTheNoise}, {"lowTipEndsThePulse", lowTipEndsThePulse}, {"holdoffFindsTheStart", holdoffFindsTheStart},
        {"autosetFindsSlowSignals", autosetFindsSlowSignals}, {"fastSignalIsNotFaked", fastSignalIsNotFaked}, {"rollSurvivesTheShift", rollSurvivesTheShift},
        {"voltsOnScreen", voltsOnScreen}, {"weakRmsIsSteady", weakRmsIsSteady}, {"averageKeepsRms", averageKeepsRms}, {"idleModeIsExplained", idleModeIsExplained}, {"normalTapeKeepsSamples", normalTapeKeepsSamples}, {"aliasCheckIsSeparate", aliasCheckIsSeparate}, {"areaMeasuresTheRecord", areaMeasuresTheRecord}, {"areaAdmitsTheLostRecord", areaAdmitsTheLostRecord}, {"areaIsHonestInHd", areaIsHonestInHd}, {"longMenuScrolls", longMenuScrolls}, {"eyeWaitsForTheEvent", eyeWaitsForTheEvent}, {"infoLeavesOnlyWarnings", infoLeavesOnlyWarnings},
        {"narrowPulsesKeepTheirRate", narrowPulsesKeepTheirRate}, {"tapeForgetsTheOldSignal", tapeForgetsTheOldSignal}, {"fewPointsKeepTheRate", fewPointsKeepTheRate}, {"averageLeavesPeak", averageLeavesPeak}, {"idlePeakWarns", idlePeakWarns}, {"quickMeanTakesWholePeriods", quickMeanTakesWholePeriods}, {"hdAliasKeepsRms", hdAliasKeepsRms}, {"peakDutyIsMarked", peakDutyIsMarked},
        {"tapeKeepsTheEnvelope", tapeKeepsTheEnvelope}, {"autoShowsWhatItCannotTrigger", autoShowsWhatItCannotTrigger}, {"strongFilterLetsGo", strongFilterLetsGo},
        {"levelStaysAtTheEdge", levelStaysAtTheEdge}, {"holdoffKeepsTheOnlyEvent", holdoffKeepsTheOnlyEvent}, {"holdoffSurvivesBusySignal", holdoffSurvivesBusySignal},
        {"busySignalNeverStopsNormal", busySignalNeverStopsNormal}, {"persistenceWatchesAllTheTime", persistenceWatchesAllTheTime}, {"fastSquareIsNotRetaken", fastSquareIsNotRetaken}, {"missedPeriodsAreCounted", missedPeriodsAreCounted}, {"fastSignalIsNotKilohertz", fastSignalIsNotKilohertz}, {"singleSurvivesBusyTail", singleSurvivesBusyTail}, {"watchedShareIsTrue", watchedShareIsTrue}, {"watchTextDoesNotBlink", watchTextDoesNotBlink}, {"secondPressDoesNotFreeze", secondPressDoesNotFreeze}, {"themeSparesTheCapture", themeSparesTheCapture}, {"holdoffIsNotSearched", holdoffIsNotSearched}, {"suddenEdgesSpareTheEvent", suddenEdgesSpareTheEvent},
        {"aliasIsNotInvented", aliasIsNotInvented}, {"lastPulseFollows", lastPulseFollows},
        {"fastestTimebase", fastestTimebase}, {"afterglowIsSeparate", afterglowIsSeparate}, {"afterglowGradesTheEdges", afterglowGradesTheEdges},
        {"averagedDotsStayDots", averagedDotsStayDots}, {"messagesAreLarge", messagesAreLarge}, {"rareEventStaysInPlace", rareEventStaysInPlace},
        {"fadeTakesItsTime", fadeTakesItsTime}, {"unevenEventIsNotLost", unevenEventIsNotLost},
        {"partialFrameIsWhole", partialFrameIsWhole}, {"closedMenuLeavesNothing", closedMenuLeavesNothing}, {"beamAloneIsCheap", beamAloneIsCheap}, {"quietWaitIsNotRedrawn", quietWaitIsNotRedrawn}, {"stopAfterSilenceIsAlive", stopAfterSilenceIsAlive}, {"persistenceMeasuresTheLast", persistenceMeasuresTheLast}, {"stillPartSeesEverything", stillPartSeesEverything}, {"widthLineMoves", widthLineMoves}, {"holdoffKeepsItsTime", holdoffKeepsItsTime}, {"settingsBeforeWaiting", settingsBeforeWaiting},
        {"pcDeletesFiles", pcDeletesFiles}, {"pcResetIsDefaults", pcResetIsDefaults}, {"pcCalibrates", pcCalibrates}, {"oldProbeTrimIsKept", oldProbeTrimIsKept}, {"pcPressIsNotLost", pcPressIsNotLost}, {"curveIsTheScreen", curveIsTheScreen}, {"curveSparesTheCapture", curveSparesTheCapture},
        {"randomKeysAreSafe", randomKeysAreSafe}};
    for (const T& t : tests) {
        if (argc > 1 && !std::strstr(argv[1], t.name)) continue;   // можно назвать нужные тесты
        const int before = failures;
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        t.fn();
        std::printf("%s %s\n", failures == before ? "ok  " : "FAIL", t.name);
    }
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
