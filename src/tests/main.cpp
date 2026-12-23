// Тесты ядра. Каждый проверяет обещание, на которое полагается пользователь прибора.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/acquisition.hpp"
#include "core/adc_code.hpp"
#include "core/app.hpp"
#include "core/remote.hpp"
#include "core/hal.hpp"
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
    for (uint32_t minP : {12u, 15u, 20u, 24u})
        for (uint32_t pack : {48u, 60u, 72u})
            for (Acquire acq : {Acquire::Normal, Acquire::Peak, Acquire::Hd})
                for (bool ph : {false, true})
                    for (int i = 0; i < kTimebases; ++i) {
                        const SamplePlan f = planTimebase(i, {minP, pack, acq, ph, true});
                        const bool cpu = f.period == hal::kCpuPeriod;
                        CHECK(cpu == (kTimebaseNs[i] <= (ph ? 10'000u : 20'000u)));
                        if (cpu) {
                            const uint32_t need = uint32_t(f.sppQ16 * kWaveW >> 16) + 8;
                            CHECK(f.store == Store::Raw && f.map == ph);
                            CHECK(need <= (f.map ? hal::kSmallRing : hal::kCpuRing) * 3 / 4);
                        }
                        const SamplePlan all = planTimebase(i, {minP, pack, acq, ph, false, true});
                        if (kTimebaseNs[i] >= 50'000) CHECK(all.store != Store::Raw && all.period >= pack);
                        if (all.store != Store::Raw) CHECK(uint32_t(all.sppQ16 * kWaveW >> 16) >= 399);
                        for (uint32_t live : {12u, 24u}) {
                            const SamplePlan l = planTimebase(i, {minP, pack, acq, ph, false, true, live});
                            const SamplePlan on = planTimebase(i, {minP, pack, acq, ph, true, true, live});
                            CHECK((on.period == hal::kCpuPeriod) == cpu && !(cpu && on.live));
                            if (!cpu) CHECK(on.period == l.period && on.live == l.live);
                            const uint32_t points = uint32_t(l.sppQ16 * kWaveW >> 16) + 8;
                            if (l.store == Store::Raw) CHECK(l.live == (l.period >= std::max(live, minP)));
                            if (l.live) CHECK((points >= 24 + 8 || l.period == minP) && points <= (l.map ? hal::kSmallRing : hal::kRingSize) * 3 / 4);
                            if (kTimebaseNs[i] >= 500) CHECK(l.live || l.store != Store::Raw);
                        }
                        const SamplePlan p = planTimebase(i, {minP, pack, acq, ph});
                        CHECK(p.period >= minP && (p.period < 24 || p.period % 12 == 0));
                        CHECK(p.store == Store::Raw || p.period >= pack);
                        const uint32_t points = uint32_t(p.sppQ16 * kWaveW >> 16) + 8;
                        const uint32_t cap = p.map ? hal::kSmallRing : storeCapacity(p.store);
                        CHECK(points <= (p.store == Store::Raw ? cap * 3 / 4 : cap - 512));
                        const double ns = double(p.sppQ16) / 65536 * p.period * p.decim / 0.12 * kDivX;
                        CHECK(std::fabs(ns / kTimebaseNs[i] - 1) < 0.001);
                        const bool slow = windowCycles(i) > uint64_t(pack) * 20'000;
                        CHECK((p.decim > 1) == (acq != Acquire::Normal && slow));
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
        std::printf("  %s: tb %u ns, %d uV/div, f %.1f Hz\n", k.name, kTimebaseNs[app.timebase()],
                    kRanges[app.range()].uvPerDiv, double(m.freqMilliHz) / 1000);
        CHECK(m.periodic && std::fabs(double(m.freqMilliHz) / 1000 / k.freq - 1) < 0.02);
        CHECK(m.max < 255 && m.min > 0);
        const double divs = double(m.max - m.min) * kUvPerCode[kRanges[app.range()].gain] / kRanges[app.range()].uvPerDiv;
        CHECK(divs > 1.2 && divs < 7.5);                   // виден целиком и не слишком мал
        CHECK(app.acquisition().record().triggered);
    }
}

static App& freshApp(const char* signal, bool cpu20 = false, uint32_t live = 0) {
    static App app;
    sim::reset();
    if (signal) sim::select(signal);
    app = App();
    app.begin(12, 18, 48, cpu20, live);
    return app;
}
static void runFor(App& app, double ms) {
    const uint64_t end = hal::now() + uint64_t(ms * 120'000);
    while (hal::now() < end) app.tick();
}
static int filled(const App& app) {
    int n = 0;
    for (const Column& c : app.view().col) n += c.lo <= c.hi;
    return n;
}
static void keysShortLongRepeat() {
    App& app = freshApp("sine");
    auto hold = [&](Key k, double ms) {
        sim::keysDown = uint16_t(1u << (k - 1)); runFor(app, ms);
        sim::keysDown = 0; runFor(app, 40);
    };
    hold(KeyTrig, 50);
    CHECK(app.mode() == TrigMode::Normal && !app.menu().open());
    hold(KeyTrig, 800);                                    // долгое: меню, режим не меняется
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
            CHECK(ratio > 23 && ratio < 24);                  // коэффициенты стока, а не ровно 10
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
struct Odds { int tb; bool cpu20; uint32_t live; bool fast; int shots; bool normal = false; };
static void singleOdds(const Odds& o, double& caught, double& shown) {
    static double at;
    int got = 0, sum = 0;
    for (int n = 0; n < o.shots; ++n) {
        App& app = freshApp(nullptr, o.cpu20, o.live);
        at = 1e9;
        if (o.fast) setItem(app, MenuPage::Trigger, MenuItem::Fast20, 1);
        sim::setSignal([](double t) { return t >= at && t < at + 2e-6 ? 3.0 : 0.0; });
        while (app.timebase() > o.tb) app.press(KeyLeft);
        while (app.timebase() < o.tb) app.press(KeyRight);
        while (app.levelUv() < 1'000'000) { app.press(KeyOk); app.press(KeyOk); for (int i = 0; i < 40 && app.levelUv() < 1'000'000; ++i) app.press(KeyUp); }
        app.press(KeyTrig);                                     // Auto -> Normal
        if (!o.normal) app.press(KeyTrig);                      // -> Single
        runFor(app, 150);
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
    std::printf("  %s %s, %u us/div, 20M %d, live %u: caught %.0f%%, shown %.0f%%\n", o.normal ? "normal" : "single",
                o.fast ? "20M on" : "20M off", kTimebaseNs[o.tb] / 1000, int(o.cpu20), o.live, caught, shown);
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
    app.press(KeyTrig); app.press(KeyTrig);
    runFor(app, 300);
    CHECK(app.running() && app.watchShown() > 40 && app.watchShown() < 100);
    CHECK(app.acquisition().stats().scanGaps > 0);
}
static void cpuCaptureMeasures() {
    App& app = freshApp("sine1m", true);
    app.press(KeyAuto);
    runFor(app, 3000);
    CHECK(app.acquisition().record().basePeriod == hal::kCpuPeriod);
    CHECK(app.acquisition().record().triggered);
    CHECK(app.measurement().periodic && std::fabs(double(app.measurement().freqMilliHz) / 1e9 - 1) < 0.01);
    CHECK(app.watchShown() == -1);                              // в Auto надписи нет
}
static void zeroAdjust() {
    auto start = [](App& app) {
        app.press(KeyMenu);
        for (int i = 0; i < 3; ++i) app.press(KeyDown);
        app.press(KeyOk); app.press(KeyOk);
        runFor(app, 1500);
    };
    App& app = freshApp(nullptr);
    sim::setSignal([](double) { return 0.0; });
    sim::offsetCodes = 6;
    start(app);
    for (int g = 0; g < 5; ++g) CHECK(app.zeroTrim(g) == 6);
    CHECK(std::llabs(app.toUv(int(app.measurement().meanQ8))) < 10'000);
    CHECK(app.levelUv() == 0 && app.running());
    App& bad = freshApp("sine");                           // сигнал на входе: отказ
    sim::offsetCodes = 6;
    start(bad);
    for (int g = 0; g < 5; ++g) CHECK(bad.zeroTrim(g) == 0);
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
    for (int i = 0; i < kMeasureCount; ++i) {
        const MenuItem it = app.menu().item(app.menu().row);
        if (!(app.settings().measures >> (int(it) - int(MenuItem::Freq)) & 1)) app.press(KeyOk);
        app.press(KeyDown);
    }
    CHECK(__builtin_popcount(app.settings().measures) == kMeasureShown);
}
// Выставить пункт меню, нажимая «вправо» нужное число раз.
static void setItem(App& app, MenuPage page, MenuItem item, int times) {
    app.press(KeyMenu);
    for (int i = 0; app.menu().page == MenuPage::Root && i < 8; ++i) {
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
static void screenNeverDelaysCapture(int acquire, bool phosphor) {
    // Во всех режимах отрисовка не должна мешать захвату.
    for (int tb = 0; tb < kTimebases; ++tb) {
        App& app = freshApp("square");
        if (acquire) setItem(app, MenuPage::Root, MenuItem::Acquire, acquire);
        if (phosphor) setItem(app, MenuPage::Display, MenuItem::Trace, 1);
        toTimebase(app, tb);
        runFor(app, tb < 12 ? 300 : 700);
        const auto& s = app.acquisition().stats();
        CHECK(app.timebase() == tb);
        CHECK(s.records > 1 || tb >= 15);
        CHECK(s.lateStops == 0 && s.scanGaps == 0);
    }
}
static void screenNormal() { screenNeverDelaysCapture(0, false); screenNeverDelaysCapture(0, true); }
static void screenPeak() { screenNeverDelaysCapture(1, false); screenNeverDelaysCapture(1, true); }
static void screenHd() { screenNeverDelaysCapture(2, true); }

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
        if (peak) setItem(app, MenuPage::Root, MenuItem::Acquire, 1);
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
static void phosphorKeepsRareEvents() {
    // Каждый 100-й импульс вдвое выше. В Hold он остаётся на экране, в Short гаснет.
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
        setItem(app, MenuPage::Display, MenuItem::Trace, 1);
        setItem(app, MenuPage::Display, MenuItem::Persist, hold ? 1 : 2);   // начинаем с Long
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
        CHECK(lit > 5 && (!hold || vanished == 0));        // в Hold увиденное не пропадает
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
    setItem(app, MenuPage::Display, MenuItem::Trace, 1);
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
            App& app = freshApp(nullptr, true, 12);
            width = kWidths[w] * 0.6e-9;
            sim::setSignal([](double t) { return std::fmod(t, width * 7.3) < width ? 3.0 : 0.0; });
            app.press(KeyOk); app.press(KeyOk);
            while (app.levelUv() < 1'000'000) app.press(KeyUp);
            app.press(KeyOk);
            setItem(app, MenuPage::Trigger, MenuItem::Type, 3);     // Pulse high
            app.longPress(KeyTrig);
            while (app.menu().item(app.menu().row) != MenuItem::Width) app.press(KeyDown);
            for (int i = app.settings().width; i > w; --i) app.press(KeyLeft);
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
static void selfTestDoesNotSpoilPhosphor() {
    for (bool stopped : {false, true}) {
        App& app = freshApp("sine1m", true, 12);
        setItem(app, MenuPage::Display, MenuItem::Trace, 1);
        setItem(app, MenuPage::Display, MenuItem::Persist, 1);      // Hold: мусор сам не погаснет
        toTimebase(app, 2);
        runFor(app, 500);
        if (stopped) { app.press(KeyRun); runFor(app, 200); }
        CHECK(app.scene().map != nullptr);
        const int before = litAbove(app.phosphor(), kWaveH);
        app.longPress(KeyMenu);
        runFor(app, 500);
        if (stopped) CHECK(app.scene().map == nullptr);
        else CHECK(app.scene().map != nullptr && litAbove(app.phosphor(), kWaveH) < before * 2);
    }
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
static void randomKeysAreSafe() {
    // Случайные нажатия на разных сигналах: прибор не падает, не рисует мимо экрана и оживает.
    uint32_t x = 12345;
    auto rnd = [&] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
    sim::offScreen = 0;
    for (const char* s : {"sine", "square", "glitch", "slow", "sine1m"}) {
        App& app = freshApp(s);
        for (int i = 0; i < 1500; ++i) {
            const Key k = Key(1 + rnd() % 12);
            const uint32_t how = rnd() % 8;
            if (how == 0) app.longPress(k); else app.press(k, how == 1);
            if (rnd() % 4 == 0) runFor(app, 1 + rnd() % 12);
            CHECK(app.timebase() >= 0 && app.timebase() < kTimebases && app.range() >= 0 && app.range() < kRangeCount);
            CHECK(!app.menu().open() || app.menu().item(app.menu().row) != MenuItem::None);
        }
        app.press(KeyAuto);
        runFor(app, 1500);
        CHECK(app.running() && app.acquisition().stats().records > 0);
    }
    CHECK(sim::offScreen == 0);
}

int main(int argc, char** argv) {
    struct T { const char* name; void (*fn)(); };
    const T tests[] = {{"adcBits", adcBits}, {"hysteresisRejectsNoise", hysteresisRejectsNoise},
        {"chunksDoNotMatter", chunksDoNotMatter}, {"pulseWidth", pulseWidth},
        {"pretriggerIsExact", pretriggerIsExact}, {"noRareEventMissed", noRareEventMissed},
        {"gapsAreReported", gapsAreReported}, {"lostSamplesAreReported", lostSamplesAreReported},
        {"modes", modes}, {"holdoff", holdoff}, {"triggerPointIsStable", triggerPointIsStable},
        {"timebases", timebases}, {"numbers", numbers}, {"frequency", frequency},
        {"autosetFindsSignals", autosetFindsSignals},
        {"screenNormal", screenNormal}, {"screenPeak", screenPeak}, {"screenHd", screenHd},
        {"longRecord", longRecord}, {"peakCatchesShortPulses", peakCatchesShortPulses},
        {"hdReducesNoise", hdReducesNoise}, {"triggerPointInAllStores", triggerPointInAllStores},
        {"dwellBrightness", dwellBrightness}, {"phosphorKeepsRareEvents", phosphorKeepsRareEvents},
        {"untriggeredDoesNotSmear", untriggeredDoesNotSmear}, {"lostPcDoesNotHang", lostPcDoesNotHang},
        {"keysShortLongRepeat", keysShortLongRepeat}, {"stoppedRecordCanBeBrowsed", stoppedRecordCanBeBrowsed},
        {"shortPressIsNeverMissed", shortPressIsNeverMissed},
        {"stopNeverHangs", stopNeverHangs}, {"singleKeepsTheEvent", singleKeepsTheEvent},
        {"missesAreHonest", missesAreHonest}, {"singleCatchesAll", singleCatchesAll},
        {"fallbacksCatchAll", fallbacksCatchAll}, {"slowSearchIsAdmitted", slowSearchIsAdmitted}, {"cpuCaptureMeasures", cpuCaptureMeasures},
        {"voltsAreRight", voltsAreRight}, {"probeKeepsTrigger", probeKeepsTrigger}, {"zeroAdjust", zeroAdjust}, {"rmsAndMean", rmsAndMean},
        {"atMostSixMeasures", atMostSixMeasures}, {"stopBeforeFirstRecord", stopBeforeFirstRecord},
        {"impossibleWidthIsAdmitted", impossibleWidthIsAdmitted}, {"selfTestDoesNotSpoilPhosphor", selfTestDoesNotSpoilPhosphor},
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
