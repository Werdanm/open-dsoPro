#include "core/app.hpp"
#include "core/version.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>

#include "core/hal.hpp"
#include "core/screenshot.hpp"

namespace dso {
namespace {
constexpr uint64_t kMs = hal::kCpuHz / 1000;
constexpr int kAutoSlow = 15, kAutoLast = 16;   // AUTO: где меряем размах и где кончаем искать период, 20 и 50 мс/дел
constexpr int kRollFrom = 17;               // с 100 мс/дел в Auto показываем ленту
// Послесвечение и среднее: копим захваты, экран обновляем реже. Полный кадр рисуется больше 30 мс, и всё это время захват стоит.
constexpr uint64_t kFrame = 60 * kMs;
constexpr uint64_t kBatteryEvery = 10'000 * kMs;
constexpr uint64_t kBatteryForget = 30'000 * kMs;   // после такого перерыва прошлый замер в среднее не берём
constexpr uint64_t kBatteryOld = 300'000 * kMs;     // а после такого число уже не похоже на правду
constexpr uint64_t kFinestZoom = 2048;      // после STOP не меньше 1/32 отсчёта на пиксель
constexpr int kMenuX = 161, kMenuW = 320 - kMenuX, kRowH = 20;
constexpr int kTopH = 17, kBottomY = 222, kBottomH = 18;
constexpr int kZeroCode[2] = {32, 224};     // между ними меряем ход ЦАП: края шкалы АЦП не трогаем
constexpr int kMemX = 130, kMemW = 74;

constexpr bool isPad(Key k) { return k == KeyUp || k == KeyDown || k == KeyLeft || k == KeyRight; }
constexpr uint32_t kCalmPeriod = 12;                      // 10 млн/с
constexpr bool hasLong(Key k) { return k == KeyOk; }
constexpr bool lendsPad(Key k) { return k == KeyTrig || k == KeyHalf || k == KeyAuto || k == KeyProbe || k == KeyMenu; }   // пока зажата, у стрелок другая работа
constexpr int kLongMs = 600, kLongTrigMs = 800;
// Палец, занятый стрелкой, нажимает слабее, и контакт на миг размыкается. Отпусканием считаем только долгий разрыв.
// Короткое нажатие этого не ждёт: иначе частые нажатия подряд сливались бы в одно.
constexpr int kGoneMs = 100;
constexpr int kLendMs = 200;                              // короткое нажатие подсветку не трогает
template <class T> T step(T v, int dir, int count) { return T((int(v) + (dir < 0 ? count - 1 : 1)) % count); }
constexpr int nextCell(int v, int dir, int cell) {        // ближайшая линия сетки в ту сторону
    const int down = (v >= 0 ? v : v - cell + 1) / cell * cell;
    return dir > 0 ? down + cell : down == v ? v - cell : down;
}
constexpr const char* kTrigIcon[] = {"\x01 ", "\x02 ", "\x01\x02 ", "\x03 ", "\x04 "};
constexpr const char* modeName(TrigMode m) { return m == TrigMode::Auto ? "AUTO" : m == TrigMode::Normal ? "NORMAL" : "SINGLE"; }
const char* eraseQuestion() { return tr("OK again: erase sector", "OK ещё раз: стереть"_ru); }
char* fileName(char* out, const FileInfo& f) {
    return put(si(out, f.number(), 0, ""), f.kind() == FileKind::Png ? " PNG" : " Raw");
}
}  // namespace

// ---------------------------------------------------------------- захват

void App::begin(uint32_t minPeriod, uint32_t scanCost, uint32_t drawSafe, bool cpu20, uint32_t livePeriod) {
    cpu20_ = cpu20;
    livePeriod_ = livePeriod;
    minPeriod_ = minPeriod;
    drawSafe_ = drawSafe;
    packFrom_ = 48;                         // пятая часть времени остаётся на экран и кнопки
    while (scanCost * 5 / 4 >= packFrom_) packFrom_ += 12;
    acq_.setScanCost(scanCost);
    cal_ = loadCalibration();
    Saved s;
    if (store_.load(s)) restore(s);
    gRussian = set_.russian;
    charging_ = hal::charging();
    measureBattery();
    store_.begin(toSave());
    if (store_.disabled()) toast(tr("Not saved: use Defaults", "Не сохраняю: нужен сброс"_ru));
    recUv_ = uvPerCode(recGain_);
    view_.clear();
    applyFrontEnd();
    redrawAll();
    startDrawing();
    startAfterDraw_ = true;
}

Saved App::toSave() const {
    if (!viewing_) return {set_, tb_, range_, mode_, ac_, x10_, groundPx_, runTrigX_, int32_t(levelUv_)};
    Saved s = before_;                                    // масштаб открытого файла не наш
    s.set = set_;
    s.mode = mode_;
    s.trigX = runTrigX_;
    return s;
}
void App::restore(const Saved& s) {
    set_ = s.set;
    tb_ = s.tb;
    range_ = s.range;
    mode_ = s.mode;
    ac_ = s.ac;
    x10_ = s.x10;
    groundPx_ = s.groundPx;
    trigX_ = runTrigX_ = s.trigX;
    levelUv_ = s.levelUv;
}

// Запись во флеш прерывает быстрый захват. Поэтому перед ожиданием события настройки пишем
// сразу: через две секунды это был бы разрыв, о котором доля наблюдения не знает.
bool App::settingsWritten(uint64_t t) {
    if (!touched_ || mode_ == TrigMode::Auto || auto_ != Auto::Off || plan().period >= drawSafe_) return true;
    // Каждый раз, а не только первый: нажатие во время записи снова отложило бы её на две секунды.
    store_.offer(toSave());
    store_.flush();
    if (!flushFrom_) flushFrom_ = t | 1;
    if (store_.working() && t < flushFrom_ + 1000 * kMs) return false;   // микросхема молчит: ждать вечно не станем
    flushFrom_ = 0;
    touched_ = false;
    return true;
}

int App::groundCode() const {
    // На ходу важно, что стоит на входе: ленту могли сдвинуть только на экране.
    const int64_t uv = int64_t(running_ ? hwGroundPx_ : groundPx_) * uvPerDiv() / kDivY;
    return std::clamp(128 + int(uv / uvPerCode()), 8, 247);
}
int App::levelCode() const { return std::clamp(zeroCode() + int(levelUv_ / uvPerCode()), 12, 243); }
int App::levelY() const {
    const int64_t px = levelUv_ * kDivY / uvPerDiv();
    return kWaveH / 2 - groundPx_ - int(std::clamp<int64_t>(px, -1000, 1000));
}

void App::markRecord() {
    recGain_ = kRanges[range_].gain;
    recUv_ = uvPerCode();
    recGround_ = zeroCode();
    recSaved_ = false;
}

// Коды АЦП от щупа не зависят, меняется только их цена в вольтах. Уровень триггера
// пересчитываем, чтобы он остался на том же месте сигнала.
void App::toggleProbe() {
    const int64_t before = viewing_ ? recUv_ : uvPerCode();
    x10_ = !x10_;
    if (viewing_) {                                       // у файла своя калибровка, нынешняя к нему не относится
        const int64_t uv = x10_ == fileX10_ ? fileUv_ : x10_ ? int64_t(fileUv_) * 10 : std::max<int64_t>(1, fileUv_ / 10);
        recUv_ = int32_t(std::min<int64_t>(uv, INT32_MAX));
    } else {
        recUv_ = uvPerCode(recGain_);
    }
    levelUv_ = levelUv_ * (viewing_ ? recUv_ : uvPerCode()) / before;
    if (running_) applyFrontEnd();                        // нуль стоит на экране, а код у него другой
    dirty_ |= PProbe | PVolt | PTrigger;
    redrawVolts();                                        // у щупа своя поправка
    settingChanged(false);
}

void App::applyFrontEnd() {
    hwGroundPx_ = inputGroundPx();
    hal::setZeroLine(cal_.offset, cal_.scale);
    hal::setGain(kRanges[range_].gain);
    hal::setGroundCode(groundCode());
    hal::setAcCoupling(ac_);
}

bool App::tape() const { return mode_ == TrigMode::Auto && tb_ >= kRollFrom && auto_ == Auto::Off; }

SamplePlan App::plan() const { return plan(auto_ >= Auto::Zero ? 11 : tb_); }

SamplePlan App::plan(int tb) const {
    const bool usual = auto_ == Auto::Off;  // автонастройке хватает обычного захвата
    // 20 млн/с снимает процессор: выборка чаще, но запись вдвое короче и с паузами. Решает настройка, одна на все режимы,
    // иначе при смене режима прыгала бы глубина. Автонастройке нужна сама частота, она берёт 20 всегда.
    const bool waits = usual && mode_ != TrigMode::Auto;
    // Поиск по ширине всё время ожидания разбирает каждый фронт. На 15 млн/с на частом сигнале ему не хватило бы
    // времени, поэтому через DMA он берёт не больше 10. И Normal с Single тоже, если за 15 поиск не успевает.
    const bool calm = set_.type >= TrigType::PulseHigh || (waits && livePeriod_ != hal::kFastDmaPeriod);
    const uint32_t least = calm ? kCalmPeriod : 0;
    // Размах на медленной развёртке ищем в Peak: он не теряет импульсы короче точки записи.
    // Сигнал быстрее выборки показал бы ложную картинку, Peak честно рисует его размах полосой.
    const Acquire acquire = usual ? (alias_ ? Acquire::Peak : set_.acquire) : auto_ == Auto::Slow ? Acquire::Peak : Acquire::Normal;
    return planTimebase(tb,
                        {std::max(minPeriod_, least), packFrom_, acquire, usual && set_.afterglow,
                         cpu20_ && (!usual || set_.fast20), waits, livePeriod_ ? std::max(livePeriod_, least) : 0,
                         usual && set_.type < TrigType::PulseHigh,   // разбор каждого фронта на частом сигнале отстал бы от DMA
                         tape() && !alias_});
}

// На пологом шумном сигнале обычного гистерезиса мало: триггер ловит и фронт, и спад, и среднее
// сплющивается. Размах известен, поэтому берём его четверть, но так, чтобы сигнал до порога доставал.
// Только в Auto: в Normal неудачный порог означал бы вечное ожидание.
// Noise rej.: High делает то же сам, берёт треть и работает ещё и в Normal. Там порог не больше клетки,
// а если событий нет, поиск сам возвращается к обычному (relaxed).
// Постоянных десяти кодов мало: шум в вольтах один, а кодов в нём на 1 В/дел вдвое больше, чем на 2 В/дел.
int App::hysteresis() const {
    const int own = kNoise[set_.noise];
    const bool strong = set_.noise == 2;
    if (auto_ != Auto::Off || remeasure_ || !meas_.valid || set_.type > TrigType::Fall) return own;
    if (!strong && (!averaging() || mode_ != TrigMode::Auto)) return own;
    const int room = set_.type == TrigType::Rise ? levelCode() - meas_.min : meas_.max - levelCode();
    if (strong) {
        const int third = std::min((meas_.max - meas_.min) / 3, room * 2 / 3);
        return std::max(own, mode_ == TrigMode::Auto ? third : std::min(third, int(uvPerDiv() / uvPerCode())));
    }
    return std::max(own, std::min((meas_.max - meas_.min) / 4, room / 2));
}

CaptureConfig App::captureConfig(const SamplePlan& plan) const {
    CaptureConfig c;
    c.period = plan.period;
    c.decim = plan.decim;
    c.store = plan.store;
    c.live = plan.live;
    c.ring = plan.map ? hal::kSmallRing : plan.period == hal::kCpuPeriod ? hal::kCpuRing : hal::kRingSize;
    c.pre = uint32_t((uint64_t(runTrigX_) * plan.sppQ16) >> 16) + 4;
    c.post = uint32_t((uint64_t(kWaveW - runTrigX_) * plan.sppQ16) >> 16) + 4;
    c.pretrigger = auto_ == Auto::Off ? set_.pretrigger * 10 : -1;
    c.mode = auto_ != Auto::Off ? TrigMode::Auto : mode_;
    c.roll = tape();
    c.holdoffCycles = kHoldoffUs[set_.holdoff] * hal::kCyclesPerUs;
    c.trigger.type = set_.type;
    c.trigger.level = uint8_t(levelCode());
    c.trigger.hyst = uint8_t(hysteresis());
    if (mode_ == TrigMode::Normal && c.trigger.hyst > kNoise[set_.noise]) c.relaxed = kNoise[set_.noise];
    c.trigger.cond = set_.cond;
    c.trigger.width = uint32_t(std::max<uint64_t>(1, uint64_t(set_.widthNs) * hal::kCyclesPerUs / 1000 / plan.period));
    return c;
}

// Ровно ли идут периоды. У шума и коротких пачек частота по первому и последнему фронту тоже есть, но она ничего не значит.
// Меньше пяти выборок на период: гистерезис пропускал бы часть волн, как и в measure(), и ровный сигнал казался бы рваным.
static bool steady(const Record& r, const Measurement& m) {
    const bool fast = m.freqMilliHz * 5 * r.period > hal::kCpuHz * 1000ull;
    const int mid = (m.min + m.max) / 2, low = fast ? mid - 1 : mid - (m.max - m.min) / 4;
    bool armed = false;
    uint32_t first = 0, last = 0, least = ~0u, most = 0;
    for (uint32_t i = 0; i < r.length; ++i) {
        const int c = r.q4(i) / 16;
        if (c <= low) armed = true;
        if (!armed || c < mid) continue;
        armed = false;
        if (first) { least = std::min(least, i - last); most = std::max(most, i - last); } else first = i + 1;
        last = i;
    }
    hal::spent(r.length * 12);
    return most && most <= least + least / 4 + 2 && (last - first) * 2 > r.length;
}

// Ближе к двум выборкам на период измерение уже может не заметить и часть спадов, поэтому выше этого предела частоте не верим.
static bool tooFewToCount(const Measurement& m, uint32_t period) {
    return m.periodic && m.freqMilliHz * 31 * period > hal::kCpuHz * 10'000ull;          // меньше 3,1 выборки
}

// На медленной развёртке выборка редкая. Быстрый сигнал притворился бы медленным или постоянным, а при нескольких точках
// на период они попадали бы всё в одни места волны, и по экрану ползли бы полосы. Поэтому перед захватом коротко смотрим
// на вход быстрой выборкой. Начало кольца свободно: запись лежит в хранилище. В Single не смотрим: там дорого каждое мгновение.
// Проверка идёт при любом Acquire, но сам на Peak переходит только Auto. Кому важны и эти миллисекунды, выключит её в меню.
void App::lookFaster() {
    const uint32_t key = uint32_t(tb_ - kFastest) | uint32_t(mode_) << 8 | uint32_t(set_.acquire) << 12 | uint32_t(set_.type) << 16;
    const bool fresh = key != lookKey_ || tape();         // лента проверяется один раз, второго мнения не будет
    lookKey_ = key;
    if (fresh) { verdict_ = looked_ = Look::Fine; quick_ = {}; }
    alias_ = stale_ = swung_ = false;
    const SamplePlan slow = plan();
    if (!set_.aliasCheck || auto_ != Auto::Off || mode_ == TrigMode::Single || slow.store == Store::Raw) {
        lookKey_ = ~0u;
        verdict_ = Look::Fine;
        quick_ = {};
        return;
    }
    const int swing = meas_.valid && !remeasure_ ? meas_.max - meas_.min : 0;
    // 0,27 мс, 8 и 82 мс. Долгие только там, где экран длится от половины секунды и от двадцати.
    // На 20 мс/дел помощь нужна уже с 8 кГц, и там первая длится 0,4 мс: иначе в неё не попало бы и трёх периодов.
    const uint32_t kLooks[] = {tb_ < 15 ? hal::kFastDmaPeriod : 12u, 240, 2400};
    const int looks = tb_ >= 21 ? 3 : tb_ >= 16 ? 2 : 1;
    Look now = Look::Fine;
    Measurement found;
    Record r;
    acq_.stop();
    for (int i = 0; i < looks && !found.valid; ++i) {
        r = {};
        r.period = r.basePeriod = std::max(minPeriod_, kLooks[i]);
        r.capacity = hal::kSmallRing;
        r.start = Acquisition::kWarmup;
        r.length = r.capacity - r.start;
        hal::samplerStart(r.period, true, r.capacity);
        const uint64_t from = hal::now();
        while (hal::samplerRunning() && hal::now() - from < 2ull * r.capacity * r.period) {}
        const bool whole = !hal::samplerRunning();
        hal::samplerStop();
        r.lost = hal::samplerLost();
        if (!whole || r.lost) continue;
        const Measurement m = measure(r, 0, r.length);
        // Рябь на большом медленном сигнале не в счёт: быстрое должно занимать хотя бы половину размаха.
        if (m.valid && m.periodic && m.max - m.min >= 16 && (m.max - m.min) * 2 >= swing && steady(r, m)) found = m;
    }
    if (found.valid) {
        const auto fewer = [&](uint32_t points, uint32_t period) { return found.freqMilliHz * points * period > hal::kCpuHz * 1000ull; };
        if (fewer(8, slow.period * slow.decim)) now = Look::Coarse;
        // Peak размах не теряет, неверной в нём бывает только частота. HD такой сигнал усреднил бы до прямой линии.
        // А где Peak выбран, но складывать ещё нечего, это обычные выборки.
        if (!(set_.acquire == Acquire::Peak && slow.store == Store::Peak)) {
            // От двух до четырёх точек частота ещё настоящая, но выборки уже не достают до вершин: размах и Rms занижены.
            // Точка Peak собрана из многих выборок, ей хватает и двух на период.
            if (slow.store != Store::Peak && fewer(4, slow.period * slow.decim)) now = Look::Few;
            if (fewer(2, slow.store == Store::Peak ? slow.period : slow.period * slow.decim)) now = Look::Fake;
        }
        if (now != Look::Fine) {
            // Среднее по нецелому числу периодов зависело бы от того, с какого места волны начали.
            const uint64_t cycle = std::max<uint64_t>(256, hal::kCpuHz * 256'000ull / found.freqMilliHz / r.period);   // Q8
            const uint64_t whole = (uint64_t(r.length) << 8) / cycle * cycle >> 8;
            const Measurement even = measure(r, 0, int64_t(whole), nullptr, false);
            if (even.valid) { found.meanQ8 = even.meanQ8; found.meanQ16 = even.meanQ16; found.meanSqQ8 = even.meanSqQ8; }
        }
        if (tooFewToCount(found, r.period)) found.periodic = false;   // размах и среднее верны и тогда
    }
    // Одна проверка могла попасть на край пачки. Без второй такой же режим мигал бы от кадра к кадру.
    if (fresh || now == looked_) verdict_ = now;
    looked_ = now;
    if (verdict_ == Look::Fine) quick_ = {}; else if (verdict_ == now) quick_ = found;
    // Ленте в обычном режиме Peak нужен в любом случае, для совсем быстрых сигналов ещё и с полной частотой выборки.
    // Разбор каждого фронта такого сигнала по ширине не успел бы и за Peak.
    // Усреднению нужны сами выборки, а не крайние значения: несколько точек на период оно переживёт. Смотрим на настройку,
    // а не на прошлую запись: она уже могла быть Peak, и прибор остался бы в нём навсегда.
    const bool samples = set_.average && !set_.phosphor;
    alias_ = set_.acquire == Acquire::Auto && (tape() ? verdict_ == Look::Fake
        : (verdict_ == Look::Fake || (verdict_ != Look::Fine && !samples)) && set_.type < TrigType::PulseHigh);
}

// Автонастройке хватает и такой частоты: ей надо знать лишь то, что периодов на экране достаточно.
// На 20 и 15 млн/с быстрее уже не снять, а ровную волну вроде кварца 8 МГц (2,5 выборки на период) счёт ещё берёт верно.
// На приборе меандр до 8 МГц на 20 млн/с верен до 0,1%, а с 8,1 МГц показания иногда занижены: там частота остаётся, но с пометкой.
// Важно лишь, сколько выборок пришлось на период, поэтому на 15 млн/с граница в той же доле, 6,04 МГц.
// Заполнение гуляет уже на 2,5 выборки.
void App::hideDoubtful() {
    if (auto_ != Auto::Off || borrowed_ || last_.store == Store::Peak || !tooFewToCount(meas_, last_.period)) return;
    if (last_.period > hal::kFastDmaPeriod) { meas_.periodic = false; return; }
    meas_.noDuty = true;
    meas_.doubtful = meas_.freqMilliHz * last_.period > 8'050'000'000ull * (hal::kCpuHz / 20'000'000);
}

// Частота из быстрой проверки, если по самой записи её не узнать.
void App::trueFrequency() {
    borrowed_ = false;
    measStore_ = last_.store;
    measQuick_ = quick_.valid;
    if (viewing_ || !quick_.valid) return;
    const int seen = meas_.max - meas_.min, was = quick_.max - quick_.min;
    const bool peak = last_.store == Store::Peak, hd = last_.store == Store::Hd;
    // Сигнал, кратный частоте выборки, всё время попадает в одно место волны. Такая ровная линия не значит, что его убрали,
    // если только лента уже не показала его полный размах: значит, кратен он не точно.
    // Быстрая проверка знает частоту с точностью до выборки на 4 тысячи, это 1/4000, и ещё немного на разницу кварцев.
    const auto locked = [&] {
        const uint64_t rate = hal::kCpuHz * 1000ull / last_.period, over = quick_.freqMilliHz % rate;
        return std::min(over, rate - over) <= quick_.freqMilliHz / 2500;
    };
    // На ленте сигнал с тех пор мог смениться. Peak сам видит, что волна стала медленной. Вне ленты проверка была только что,
    // и медленная волна в Peak это биения: на 5 МГц выходили сотни герц. Обычным выборкам частоту доверять нельзя,
    // наложение и даёт в них ложную, поэтому сравниваем размах. HD сглаживает быструю волну не меньше чем на треть.
    const bool other = peak ? (tape() && meas_.periodic) || seen * 2 < was
                     : hd ? seen > was * 2 || (meas_.periodic && seen * 4 > was * 3) : seen > was * 2 || (seen * 2 < was && (swung_ || !locked()));
    swung_ |= tape() && seen * 2 >= was && last_.period == plan().period * plan().decim;   // прежняя запись не в счёт
    stale_ = tape() && other;
    if (stale_ || (peak && other)) return;
    // С четырёх точек на период запись точнее: она длиннее. А при двух-трёх выборки не каждый раз достают до порога счёта.
    if (!peak && quick_.freqMilliHz * 4 * last_.period <= hal::kCpuHz * 1000ull) return;
    borrowed_ = true;
    meas_.periodic = quick_.periodic;
    meas_.freqMilliHz = quick_.freqMilliHz;
    meas_.periodPs = quick_.periodPs;
    meas_.dutyPermille = quick_.dutyPermille;
    // Среднее по одним крайним значениям завышало бы Rms. Если размах тот же, верное взяли из быстрой выборки.
    if (last_.store == Store::Peak && std::abs(seen - was) * 8 <= was) {
        meas_.meanQ8 = quick_.meanQ8;
        meas_.meanQ16 = quick_.meanQ16;
        meas_.meanSqQ8 = quick_.meanSqQ8;
        whole_.meanQ8 = quick_.meanQ8;
        whole_.meanQ16 = quick_.meanQ16;
        whole_.meanSqQ8 = quick_.meanSqQ8;
    }
    if (hd) {                                             // в записи от быстрой волны осталась линия, её размах ничего не значит
        meas_ = quick_;
        wholeOk_ = false;
    }
}

// Пункт листают дальше: подсказка к прежнему значению уже неверна.
void App::dropHint() {
    if (toast_ != note_) return;
    toast_ = nullptr;
    textDirty_ = fieldDirty_ = true;
}

// Peak и HD складывают несколько выборок АЦП в точку. На быстрых развёртках складывать нечего, и режим ничего не меняет.
void App::acquireHint() {
    dropHint();
    if (set_.acquire != Acquire::Peak && set_.acquire != Acquire::Hd) return;
    const auto works = [&](int tb) { return planTimebase(tb, {minPeriod_, packFrom_, set_.acquire}).decim > 1; };
    int tb = 0;
    while (tb < kRollFrom && !works(tb)) ++tb;
    if (tb_ >= tb) return;
    si(put(put(note_, set_.acquire == Acquire::Peak ? "Peak " : "HD "), tr("works from ", "работает от "_ru)), timebaseNs(tb), -9, "s/div");
    toast(note_);
}

// Карта яркости вмещает только короткую запись. На медленной развёртке послесвечения нет, и прибор говорит, где оно есть.
void App::afterglowHint() {
    dropHint();
    if (!set_.afterglow || plan().map) return;
    int tb = kFastest;
    while (plan(tb + 1).map) ++tb;
    si(put(note_, tr("Persistence up to ", "Послесвечение до "_ru)), timebaseNs(tb), -9, "s/div");
    toast(note_);
}

// Запись остановленной ленты: события в ней нет, а на экране был её конец.
static bool tapeEnd(const Record& r) { return !r.triggered && r.trigQ16 == int64_t(r.length) << 16; }

// Прячем событие, которое сейчас на экране: иначе после STOP вернулось бы другое. Окно всегда вокруг триггера, даже если запись
// пролистали: без триггера внутри её не принял бы обратно loadCapture().
void App::keepShown() {
    if (average_.frames() && last_.lost) return;          // такой кадр в среднее не взяли и не показали: прежний ценнее
    kept_.clear();
    // Подстройка нуля начинается, когда last_ ещё событие. Свои записи она сама сюда не пускает.
    if (!recLive_ || mode_ != TrigMode::Normal || (auto_ != Auto::Off && auto_ < Auto::Zero) || mapOn_ || !last_.length) return;
    const uint64_t from = hal::now();
    kept_.keep(last_, (windowCycles(viewTb_) << 16) / kWaveW / last_.period, tapeEnd(last_) ? kWaveW : runTrigX_, set_.average || average_.frames());
    keptUs_ = uint32_t((hal::now() - from) / hal::kCyclesPerUs);
    keptTb_ = viewTb_;
    keptGain_ = recGain_;
    keptGround_ = recGround_;
    keptQuick_ = quick_;
    keptSaved_ = recSaved_;
}

bool App::bringBack() {
    if (mode_ != TrigMode::Normal || kept_.empty()) return false;
    last_ = kept_.restore();
    recGain_ = keptGain_;
    recGround_ = keptGround_;
    recUv_ = uvPerCode(recGain_);                         // щуп и поправку могли сменить, пока ждали
    quick_ = keptQuick_;
    recSaved_ = keptSaved_;
    dimmed_ = last_.lost != 0;
    mapOn_ = mapShown_ = false;
    // Развёртку тоже могли сменить. Если на новой от записи осталась бы чёрточка или пара точек, возвращаем её собственную.
    if (spp() < kFinestZoom || kWaveW * spp() > uint64_t(last_.length) << 17) { tb_ = keptTb_; dirty_ |= PTime; }
    trigX_ = tapeEnd(last_) ? kWaveW : clampPan(runTrigX_);
    held();
    rebuild();
    return true;
}

void App::restart(bool shown) {
    if (shown && (recLive_ || tape())) keepShown();       // до всего, что пишет в общую память
    if (hwGroundPx_ != inputGroundPx()) applyFrontEnd();  // ленту двигали только на экране, теперь можно и вход
    lookFaster();
    const SamplePlan plan = this->plan();
    const CaptureConfig c = captureConfig(plan);
    trigX_ = runTrigX_;
    // Самый короткий видимый импульс длится одну выборку, поэтому «короче» начинается с двух.
    const bool blind = auto_ == Auto::Off && !c.roll && set_.type >= TrigType::PulseHigh &&
                       set_.cond == WidthCond::Shorter && c.trigger.width < 2;
    minWidthNs_ = blind ? (plan.period * 2000 + hal::kCyclesPerUs - 1) / hal::kCyclesPerUs : 0;
    if (plan.map) { average_.clear(); kept_.clear(); }   // карта займёт их память
    if (plan.map && !mapOn_) phosphor_.clear();       // раньше здесь лежали отсчёты
    mapOn_ = plan.map;
    if (!mapOn_) mapShown_ = false;
    if (hal::now() - lastBattery_ > kBatteryEvery) {   // между захватами: сэмплер всё равно стоит
        acq_.stop();
        measureBattery();
    }
    acq_.start(c);
    showPlan(plan, c);
    fast_ = plan.period < drawSafe_;
    pending_ = startAfterDraw_ = false;
    recLive_ = false;                       // DMA уже пишет поверх прошлой записи
}

void App::showPlan(const SamplePlan& plan, const CaptureConfig& c) {
    showCapture(plan.store == Store::Packed ? plan.period * plan.decim : plan.period, plan.period * plan.decim, Acquisition::depth(c));
}

// Во время работы: сколько поместится. После STOP: сколько записано на самом деле.
// adcPeriod: тактов на выборку АЦП, period: на точку записи.
void App::showCapture(uint32_t adcPeriod, uint32_t period, uint32_t points) {
    capCycles_ = uint64_t(points) * period;
    if (adcPeriod != capPeriod_) { capPeriod_ = adcPeriod; dirty_ |= PTrigger; }
    if (points != capPoints_) {
        capPoints_ = points;
        dirty_ |= PTrigger;
        textDirty_ = true;                                // вместе с числом меняется и название режима наверху
        if (!running_) fieldDirty_ = true;                // на ходу startDrawing узнаёт число раньше захвата
    }
}

void App::run() {
    leaveFile();
    running_ = true;
    stopping_ = false;
    lookKey_ = ~0u;
    trigX_ = runTrigX_;
    average_.clear();
    applyFrontEnd();
    pending_ = remeasure_ = true;
    dirty_ |= PState | PMemory;
}

// Останавливаемся на целой записи, чтобы её можно было листать. Если экранная уже затёрта,
// ждём следующую, но недолго: потом Normal возвращает спрятанное окно, а в других режимах остаётся последний кадр.
void App::stop() {
    if (recLive_) { held(); return; }
    if (rolling()) {
        last_ = acq_.rollStop();
        markRecord();
        trigX_ = kWaveW;
        held();
        rebuild();
        return;
    }
    // Single уже поймал событие и дописывает запись: показываем её такой, какая есть, а не выбрасываем.
    if (mode_ == TrigMode::Single && !startAfterDraw_ && !pending_ && acq_.finishNow()) { onRecord(); return; }
    if (stopping_ || startAfterDraw_ || mode_ == TrigMode::Single) {
        acq_.stop();
        if (bringBack()) return;
        running_ = stopping_ = pending_ = startAfterDraw_ = false;
        dirty_ |= PState | PMemory;
        return;
    }
    stopping_ = true;
    stopAt_ = hal::now() + std::max(windowCycles(tb_), capCycles_) + 300 * kMs;   // дописывается вся запись, а не только экран
}

void App::held() {
    acq_.stop();
    running_ = stopping_ = pending_ = startAfterDraw_ = false;
    recLive_ = true;
    if (last_.length) showCapture(last_.basePeriod ? last_.basePeriod : last_.period, last_.period, last_.length);
    dirty_ |= PState | PMemory;
}

void App::measured() {
    textDirty_ = true;
    redrawVolts();                                        // там среднее
}
void App::redrawVolts() {
    if (menu_.item(menu_.row) == MenuItem::Volts) dirty_ |= PMenu0 << menu_.line();
}

// Картинка и измерения из записи, пока она цела в буфере.
bool App::measureDue() const {
    return !running_ || stopping_ || auto_ != Auto::Off || textDirty_ || remeasure_ || hal::now() - lastRead_ > 250 * kMs;
}

// Измерения окна экрана: запись last_, вид spp точек на столбец, from это его левый край.
void App::measureShown(uint64_t s, int64_t from, Acquisition* feed, bool part) {
    meas_ = measure(last_, from >> 16, (from + int64_t(kWaveW * s)) >> 16, feed, !running_);
    // По всей записи частота точнее. После STOP важнее то, что выбрали на экране. Но у предела счёта на экране 100 нс/дел всего
    // десятка два выборок, и один неточный фронт сдвигает частоту на проценты. Предел проверяем по всей записи: частота окна
    // могла оказаться занижена и выглядеть допустимой.
    const Measurement all = measure(last_, 0, last_.length, feed);
    if (running_ || set_.whole || !meas_.periodic || tooFewToCount(all, last_.period)) {
        meas_.periodic = all.periodic;
        meas_.freqMilliHz = all.freqMilliHz;
        meas_.periodPs = all.periodPs;
        meas_.dutyPermille = all.dutyPermille;
    }
    whole_ = all;
    wholeOk_ = all.valid && !avgShown_ && !part;          // среднее по кадрам копится только для экрана
    trueFrequency();
    // В HD числа быстрого сигнала взяты из быстрой проверки: в усреднённой кривой, как и в записи, от него осталась линия.
    // У шума частота тоже бывает, поэтому волна должна идти ровно: слабый сигнал в шуме меряем по кривой, ради этого и усредняют.
    const bool line = borrowed_ && last_.store == Store::Hd;
    const bool fast = avgShown_ && !line && meas_.periodic && meas_.freqMilliHz * (2 * s >> 16) * last_.period > hal::kCpuHz * 1000ull
                      && (borrowed_ || steady(last_, all));
    hideDoubtful();
    if (avgShown_ && !line) average_.measure(meas_, view_, fast);
}

// Кадр показали, а цифры нет, и следующий так и не пришёл: иначе под новой кривой остались бы цифры прошлого события.
// Мерить сразу каждый кадр нельзя: всё это время прибор не ждёт событие. В Normal меряем спрятанное окно, запись уже затёрта.
void App::measureLate() {
    lateText_ = false;
    if (!running_) { rebuild(); return; }
    if (mapOn_ || afterSilence_) { measured(); fieldDirty_ = true; return; }   // измерено вместе с кадром
    const Record rec = last_;
    const Measurement quick = quick_;
    last_ = kept_.peek();
    quick_ = keptQuick_;
    const uint64_t s = (windowCycles(viewTb_) << 16) / kWaveW / last_.period;
    measureShown(s, last_.trigQ16 - int64_t(viewTrigX_) * int64_t(s), startAfterDraw_ ? nullptr : &acq_, true);
    last_ = rec;
    quick_ = quick;
    measured();
    fieldDirty_ = true;
}

void App::rebuild() {
    if (recLive_) {
        const uint64_t s = spp();
        const int64_t from = last_.trigQ16 - int64_t(trigX_) * int64_t(s);
        // После STOP среднее есть только для того места записи, где его копили.
        avgShown_ = average_.frames() && avgTb_ == tb_ && avgTrigX_ == trigX_;
        if (avgShown_) average_.show(view_, set_.curve); else view_.build(last_, {s, trigX_, set_.curve});
        viewTb_ = tb_;
        viewTrigX_ = trigX_;
        afterSilence_ &= running_;                        // после STOP откладывать незачем: measureLate снова пришла бы сюда, и так без конца
        lateText_ = afterSilence_ || !measureDue();       // цифры реже кадров
        // С картой яркости окно не спрятать, зато запись короткая: меряем сразу, а выводим в свой срок.
        if (lateText_ && (mapOn_ || afterSilence_) && mode_ == TrigMode::Normal) measureShown(s, from, nullptr);
        if (lateText_) { dirty_ |= PMemory; fieldDirty_ = true; return; }
        measureShown(s, from, nullptr);
        remeasure_ = false;
        measured();
    }
    dirty_ |= PMemory;
    fieldDirty_ = true;
}

// Масштаб записи и экрана для пересчёта кодов в строки.
void App::setScale() {
    scene_.pxPerCodeQ12 = int32_t(int64_t(recUv_) * kDivY * 4096 / uvPerDiv());
    scene_.ground = recGround_;
    scene_.groundY = kWaveH / 2 - groundPx_;
}

void App::accumulate() {
    const uint64_t t = hal::now();
    if (last_.lost) return;
    if (!last_.triggered) {
        // Кадр без триггера размазал бы картинку. Пока триггер есть, пропускаем такие кадры,
        // а если его нет давно, показываем каждый отдельно.
        if (lastTrig_ && t - lastTrig_ < 400 * kMs) return;
        phosphor_.clear();
    }
    // Шаги копим до 20 мс: проход по карте стоит одинаково, сколько бы их ни было.
    if (const uint32_t ms = kFadeMs[set_.persist]; ms && t - lastFade_ >= 20 * kMs) {
        const uint64_t step = ms * kMs / (kFadeLevels * Phosphor::kFadeSteps), due = (t - lastFade_) / step;
        // Редкий захват отдаёт весь накопленный долг, иначе след держался бы дольше обещанного.
        if (due >= 15 * Phosphor::kFadeSteps) phosphor_.clear();      // за это время гаснет и самый яркий
        else for (int left = int(due); left > 0; left -= Phosphor::kFadeSteps) phosphor_.fade(left);
        lastFade_ += due * step;
    }
    // Другой вид линии: старую карту держим до первого захвата в новом, иначе накопленное пропало бы зря.
    if (mapCurve_ != set_.curve && spp() < 65536) phosphor_.clear();
    mapCurve_ = set_.curve;
    setScale();
    phosphor_.add(last_, {spp(), trigX_, set_.curve}, scene_);
    mapShown_ = true;
}

// В Peak от выборок остались только крайние значения: усреднив их, мы стёрли бы короткие импульсы,
// ради которых Peak и включают. В Single захват один.
bool App::averaging() const {
    return set_.average && !set_.phosphor && mode_ != TrigMode::Single && last_.store != Store::Peak;
}

bool App::addToAverage() {
    const uint64_t t = hal::now();
    if (last_.lost || !last_.triggered) {                 // как у люминофора: давно нет триггера, показываем как есть
        if (average_.frames() && t - lastAvg_ < windowCycles(tb_) * 2 + 400 * kMs) return false;
        average_.clear();
        return true;
    }
    // Размах в новом масштабе ещё не измерен, и захват шёл с малым гистерезисом: на шумном сигнале он мог сработать на спаде.
    // Такой кадр только показываем и меряем по нему размах.
    if (remeasure_ && mode_ == TrigMode::Auto && set_.type <= TrigType::Fall) {
        average_.clear();
        return true;
    }
    lastAvg_ = t;
    kept_.averageStarts();
    average_.add(last_, {spp(), trigX_, set_.curve}, kAverages[set_.average]);
    avgTb_ = tb_;
    avgTrigX_ = trigX_;
    return true;
}

void App::onRecord() {
    last_ = acq_.record();
    recLive_ = true;
    // Цифры меняют поле целиком, это 35 мс без поиска. Второе событие часто идёт сразу за первым, поэтому они подождут.
    // Но не в ровной серии: события раз в 270 мс попадали бы точно на отложенное рисование, и терялось бы каждое второе.
    const bool waiting = afterSilence_ && lateText_;      // цифры прошлого события ещё не вывели
    afterSilence_ = fast_ && running_ && !stopping_ && auto_ == Auto::Off && mode_ == TrigMode::Normal && last_.triggered && !remeasure_ && !textDirty_ &&
                    meas_.valid && hal::now() - lastTrig_ > 1000 * kMs;
    if (last_.triggered) lastTrig_ = hal::now();
    if (auto_ >= Auto::Zero) {
        meas_ = measure(last_, 0, last_.length);
        wholeOk_ = false;
        recLive_ = false;                                 // это не сигнал: спрятанному событию такая запись не замена
        if (auto_ == Auto::Zero) zeroStep();
        else {
            if (meas_.valid && !last_.lost) {
                voltsMeanQ8_ = uint16_t(meas_.meanQ8);
                voltsMin_ = uint8_t(meas_.min);
                voltsMax_ = uint8_t(meas_.max);
                if (!++voltsSeen_) voltsSeen_ = 1;
            }
            restart();
        }
        lateText_ = true;                                 // кривая на экране не от подстройки, цифры вернём ей
        if (kept_.empty()) meas_ = {};
        return;
    }
    markRecord();
    dimmed_ = last_.lost != 0;
    bool fresh = true;
    if (mapOn_) accumulate();
    else if (auto_ == Auto::Off && averaging()) fresh = addToAverage();
    else average_.clear();
    if (mapOn_ || average_.frames()) {                    // кадры копим чаще, чем рисуем
        const bool keep = stopping_ || (mode_ == TrigMode::Single && last_.triggered);
        if (!keep && !dirty_ && !fieldDirty_ && !textDirty_ && !remeasure_ && hal::now() - lastFrame_ < kFrame) {
            // На карте это событие уже есть, и выведем её вместе с отложенными цифрами: пусть они будут от него.
            if (waiting && mapOn_ && last_.triggered) {
                const uint64_t s = spp();
                measureShown(s, last_.trigQ16 - int64_t(trigX_) * int64_t(s), nullptr);
                afterSilence_ = true;
            }
            restart(false);
            return;
        }
        lastFrame_ = hal::now();
    }
    if (fresh) rebuild();
    if (auto_ != Auto::Off) { autosetStep(); return; }
    updateState(hal::now());                              // надпись о наблюдении убираем до рисования, иначе поле рисовалось бы дважды
    startDrawing();
    if (stopping_ || (mode_ == TrigMode::Single && last_.triggered)) held();
    // Быстрый захват не должен страдать от экрана, а люминофор рисуется по самой записи.
    // Снимку для ПК тоже нужна целая запись. Без этой остановки он мог не дождаться своего мига никогда:
    // если кадр всякий раз дорисовывается во время добора, просвета между захватами нет.
    // Медленный захват ради снимка не бросаем: он идёт и во время передачи.
    else if (fast_ || scene_.dwell || (shotAt_ && !slowSampling())) startAfterDraw_ = true;
    else restart();
}

static constexpr int kAutoFast = 6;                       // 20 мкс/дел: здесь ещё возможны 20 млн выборок/с

// Размах записи без редких крайних значений: rare точек сверху и столько же снизу не в счёт.
static void usualSwing(const Record& r, uint32_t rare, int& lo, int& hi) {
    for (int side = 0; side < 2; ++side) {
        uint16_t count[256] = {};                         // точек в записи не больше 24576
        for (uint32_t i = 0; i < r.length; ++i) {
            if (i % 1024 == 0) hal::spent(1024 * 20);
            int p, q;
            r.span(i, p, q);
            ++count[side ? q / 16 : p / 16];
        }
        uint32_t seen = 0;
        int c = side ? 255 : 0;
        while (c != (side ? 0 : 255) && (seen += count[c]) <= rare) c += side ? -1 : 1;
        (side ? hi : lo) = c;
    }
}

// Автонастройка. Время перебираем от быстрых развёрток к медленным: так сигнал выше
// половины частоты выборки не притворится низкочастотным.
void App::autosetStep() {
    if (auto_ == Auto::Fast) {
        // Размах смотрим на двух скоростях: сигнал, кратный частоте выборки, выглядит на ней
        // постоянным напряжением, а быстрый захват слишком короток, чтобы застать редкий импульс.
        const Measurement all = measure(last_, 0, last_.length);
        autoMin_ = all.min;
        autoMax_ = all.max;
        // Частый сигнал достаёт до своих пиков в каждой четверти записи (50 мкс), случайный выброс нет.
        autoLo_ = 0;
        autoHi_ = 255;
        for (int64_t i = 0; i < 4; ++i) {
            const Measurement part = measure(last_, last_.length * i / 4, last_.length * (i + 1) / 4, nullptr, false);
            autoLo_ = std::max<int>(autoLo_, part.min);
            autoHi_ = std::min<int>(autoHi_, part.max);
        }
        auto_ = Auto::Slow;
        tb_ = kAutoSlow;
    } else if (auto_ == Auto::Slow) {
        const Measurement all = measure(last_, 0, last_.length);
        autoMin_ = std::min<int>(autoMin_, all.min);
        autoMax_ = std::max<int>(autoMax_, all.max);
        // Редкий выброс помехи не должен решать за сам сигнал: ни предел, ни уровень.
        int lo, hi;
        usualSwing(last_, last_.length / 500, lo, hi);
        autoLo_ = autoAll_ ? autoMin_ : std::min(autoLo_, lo);
        autoHi_ = autoAll_ ? autoMax_ : std::max(autoHi_, hi);
        bool moved = autosetRange();
        if (const int usual = autoHi_ - autoLo_; !moved && !autoAll_ && usual < 16 && autoMax_ - autoMin_ > 2 * usual + 8) {
            // Без выбросов остался один шум: значит, они и есть сигнал. Начинаем заново, уже с ними.
            autoAll_ = moved = true;
            autoBack_ = false;
            range_ = 0;
        }
        auto_ = moved ? Auto::Fast : Auto::Time;
        applyFrontEnd();                                  // размах известен: дальше ноль там, где его оставили
        tb_ = moved ? kAutoFast : kFastest;
    } else {
        const uint64_t window = uint64_t(timebaseNs(tb_)) * kDivsX;
        // Шум на пологом участке медленного сигнала тоже «периодичен»: сверяем размах.
        const bool full = int64_t(meas_.max - meas_.min) * uvPerCode() * 2 >= autoPpUv_;
        // На экране не меньше двух периодов. На медленных с запасом: ровно два там легко принять за полтора.
        const bool enough = full && meas_.periodic && meas_.freqMilliHz * (window / 100) >= (tb_ >= kAutoSlow ? 22'000'000'000ull : 20'000'000'000ull);
        // Медленнее 10 мс/дел ищем, только если на входе не один шум: каждая попытка там длится до полусекунды.
        const bool swings = autoHi_ - autoLo_ >= 16;
        if (enough) {
            auto_ = Auto::Off;
        } else if (++tb_ > (swings ? kAutoLast : 14)) {
            // Размах есть, а двух периодов нет и за полсекунды: такой сигнал удобнее смотреть лентой.
            tb_ = swings && full ? kRollFrom + 1 : 11;
            auto_ = Auto::Off;
        }
        // Последний кадр AUTO измерен без этой проверки, а его цифры остаются на экране, особенно если сразу нажать STOP.
        if (auto_ == Auto::Off) { dirty_ |= PBars; hideDoubtful(); }
    }
    restart();
}

// Предел по размаху autoLo_...autoHi_. На 10 В/дел сигнал 2,5 В занимает всего 14 кодов, и шум или сдвиг нуля
// в пару кодов меняют выбор. Поэтому на каждой новой ступени размах меряем заново: true значит «ступень сменилась».
bool App::autosetRange() {
    const int g = zeroCode(), was = range_;
    // Размах меряем с нулём посередине, иначе на 10 В/дел сдвинутый ноль упёрся бы в край АЦП. А места ищем столько,
    // сколько есть вокруг сдвинутого: вверх и вниз его разное. Совсем у края оставляем немного на шум.
    const int up = std::max(1, autoHi_ - g), down = std::max(1, g - autoLo_);
    const int roomUp = std::max(85 - groundPx_, 10), roomDown = std::max(85 + groundPx_, 10);
    const auto finest = [&](int upCodes, int downCodes) {
        const int64_t upUv = int64_t(upCodes) * uvPerCode(), downUv = int64_t(downCodes) * uvPerCode();
        int found = -1, roomiest = 0;
        int64_t most = -1;
        for (int i = 0; i < kRangeCount; ++i) {
            const int perCode = uvPerCode(kRanges[i].gain);
            const int zero = std::clamp(128 + int(int64_t(groundPx_) * uvPerDiv(i) / kDivY / perCode), 8, 247);
            if (upUv / perCode <= std::max(243 - zero, 4) && downUv / perCode <= std::max(zero - 13, 4) &&
                upUv * kDivY / uvPerDiv(i) <= roomUp && downUv * kDivY / uvPerDiv(i) <= roomDown) found = i;
            const auto seen = [&](int64_t uv, int px, int codes) {
                return std::min({uv, int64_t(px) * uvPerDiv(i) / kDivY, int64_t(codes) * perCode});
            };
            const int64_t part = seen(upUv, kWaveH / 2 - groundPx_, 254 - zero) + seen(downUv, kWaveH / 2 + groundPx_, zero - 1);
            if (part >= most) { most = part; roomiest = i; }
        }
        // С запасом не вошло нигде. Самый грубый предел тут не лучший: сдвиг на нём больше всего вольт, и ноль упирается
        // в край АЦП. Берём тот, где сигнала видно больше.
        return found >= 0 ? found : roomiest;
    };
    int best = 0;
    if (autoLo_ <= 0 || autoHi_ >= 255) {                 // обрезано: настоящий размах отсюда не виден
        best = was;
        while (best > 0 && kRanges[best].gain == kRanges[was].gain) --best;
    } else {
        best = finest(up, down);
        // Несколько кодов это может быть один шум, а у края и он не помещается. Меряем ступенью точнее, прежде чем верить.
        if (!autoBack_ && kRanges[best].gain == kRanges[was].gain) {
            const int hope = finest(up <= 8 ? 1 : up, down <= 8 ? 1 : down);
            for (int i = was + 1; i <= hope; ++i)
                if (kRanges[i].gain != kRanges[was].gain) { best = i; break; }
        }
    }
    // Один раз отступив к грубому пределу, к точному не возвращаемся: иначе на границе ходили бы по кругу.
    if (best < was) autoBack_ = true;
    else if (autoBack_) best = was;
    autoPpUv_ = int64_t(autoHi_ - autoLo_) * uvPerCode();
    // С уровнем посередине размаха узкий импульс попадает на экран по триггеру, а не случайно.
    levelUv_ = int64_t((autoLo_ + autoHi_) / 2 - g) * uvPerCode();
    range_ = best;
    return kRanges[best].gain != kRanges[was].gain;
}

// Подстройка нуля: вход замкнут или отключён. Сначала, как сток, меряем характеристику ЦАП,
// который сдвигает ноль: какой его код даёт АЦП 32, какой 224. Потом на каждой ступени
// смотрим, куда попал ноль на самом деле.
void App::zeroProbe() {
    hal::setGain(zeroAt_ < 2 ? 0 : zeroAt_ - 2);
    if (zeroAt_ < 2) hal::setZeroDac((dacLo_ + dacHi_) / 2);
    else hal::setGroundCode(128);
}

void App::zeroStep() {
    const int off = int((meas_.meanQ8 + 128) >> 8) - 128;
    bool bad = !meas_.valid || last_.lost || meas_.max - meas_.min > 12;
    if (!bad && zeroAt_ < 2) {                            // деление пополам: код АЦП растёт вместе с кодом ЦАП
        const int mid = (dacLo_ + dacHi_) / 2;
        if (int(meas_.meanQ8) >= kZeroCode[zeroAt_] * 256) dacHi_ = mid; else dacLo_ = mid;
        if (dacHi_ - dacLo_ <= 1) {
            dacFound_[zeroAt_++] = dacHi_;
            dacHi_ = 4095;
        }
        if (zeroAt_ == 2) {
            constexpr int kSpan = kZeroCode[1] - kZeroCode[0];
            const int scale = ((dacFound_[1] - dacFound_[0]) * 1000 + kSpan / 2) / kSpan;
            const int offset = dacFound_[0] - (scale * kZeroCode[0] + 500) / 1000;
            bad = offset < 0 || scale < 0 || !plausible(uint32_t(offset), uint32_t(scale));
            newCal_.offset = uint16_t(offset);
            newCal_.scale = uint32_t(scale);
            newCal_.line = true;
            if (!bad) hal::setZeroLine(newCal_.offset, newCal_.scale);
        }
    } else if (!bad) {
        bad = std::abs(off) > 25;
        newCal_.trim[zeroAt_++ - 2] = int8_t(off);
    }
    if (bad || zeroAt_ == 7) {
        auto_ = Auto::Off;
        zeroEnd_ = ZeroEnd::Signal;
        if (bad) toast(tr("Remove the signal first", "Сначала снимите сигнал"_ru));
        else { cal_ = newCal_; zeroEnd_ = saveCal(tr("Zero adjusted", "Ноль подстроен"_ru), calForce_) ? ZeroEnd::Done : ZeroEnd::NotSaved; }
        recUv_ = uvPerCode(recGain_);
        applyFrontEnd();
    } else {
        zeroProbe();
    }
    restart();
}

void App::startZero() {
    menu_.go(MenuPage::Closed);
    run();
    auto_ = Auto::Zero;
    zeroEnd_ = ZeroEnd::None;
    zeroAt_ = 0;
    dacLo_ = 0;
    dacHi_ = 4095;
    newCal_ = cal_;
    hal::setAcCoupling(false);
    zeroProbe();
}

// ---------------------------------------------------------------- калибровка с ПК

// Настройки прибора не трогаем: ступень и ноль ставим прямо на входе, а в конце cancelAuto возвращает свои.
void App::watchVolts(int gain) {
    voltsAsked_ = uint32_t(hal::now() >> 20);
    if (auto_ == Auto::Volts && voltsGain_ == gain) return;   // повтор после сбоя связи
    closePopup();
    if (picture_) closePicture();
    cancelAuto();
    menu_.go(MenuPage::Closed);
    run();
    auto_ = Auto::Volts;
    voltsGain_ = uint8_t(gain);
    voltsSeen_ = 0;
    hal::setAcCoupling(false);
    hal::setGain(gain);
    hal::setGroundCode(128 + cal_.trim[gain]);
    dirty_ |= PBars | PMenuAll;
}

const char* App::writeVolts(const int32_t (&v)[6]) {
    for (const int32_t x : v) if (x < -kVoltsLimit || x > kVoltsLimit) return "range";
    if (calibrationForeign()) return "foreign";           // стереть чужое разрешает человек: об этом спрашивает Zero adjust в меню
    for (int i = 0; i < 5; ++i) cal_.volts[i] = int16_t(v[i]);
    cal_.probe = int16_t(v[5]);
    if (!viewing_) recUv_ = uvPerCode(recGain_);          // у файла своя калибровка
    const bool saved = saveCal(tr("Volts saved", "Вольты записаны"_ru));
    if (running_ && auto_ == Auto::Off) applyFrontEnd();
    redrawVolts();
    settingChanged(false);
    return saved ? nullptr : "flash";
}

const char* App::adjustZero() {
    if (auto_ == Auto::Zero) return nullptr;              // повтор после сбоя связи
    if (calibrationForeign()) return "foreign";
    closePopup();
    if (picture_) closePicture();
    cancelAuto();
    calForce_ = false;
    startZero();
    dirty_ |= PBars | PMenuAll;
    return nullptr;
}

void App::reportCalibration(remote::Text& t) {
    char name[4] = "v0";
    for (const int16_t v : cal_.volts) { t.add(name, v); ++name[1]; }
    t.add("probe", cal_.probe);
    name[0] = 'u'; name[1] = '0';
    for (const int32_t uv : kUvPerCode) { t.add(name, uv); ++name[1]; }
    t.add("x10", kProbeX10);
    t.add("zero", auto_ == Auto::Zero ? "busy" : zeroEnd_ == ZeroEnd::Done ? "done" : zeroEnd_ == ZeroEnd::Signal ? "signal" :
                  zeroEnd_ == ZeroEnd::NotSaved ? "flash" : zeroEnd_ == ZeroEnd::Canceled ? "canceled" : "none");
    const bool on = auto_ == Auto::Volts;
    t.add("gain", on ? voltsGain_ : -1);
    if (!on) return;
    voltsAsked_ = uint32_t(hal::now() >> 20);
    t.add("seen", voltsSeen_);
    t.add("mean_q8", int(voltsMeanQ8_) - (128 + cal_.trim[voltsGain_]) * 256);
    t.add("min", voltsMin_);
    t.add("max", voltsMax_);
}

bool App::saveCal(const char* done, bool force) {
    calDirty_ = false;
    acq_.stop();                                          // запись идёт десятки миллисекунд, поток всё равно порвался бы
    const bool saved = saveCalibration(cal_, force);
    toast(saved ? done : !force && calibrationForeign() ? tr("NOT SAVED: Zero adjust", "Сперва Подстройка нуля"_ru) : tr("Set, but NOT SAVED", "Задано, НЕ ЗАПИСАНО"_ru));
    if (running_) pending_ = true;
    return saved;
}

// ---------------------------------------------------------------- кнопки

void App::settingChanged(bool viewMoved) {
    if (running_) { pending_ = remeasure_ = true; average_.clear(); }
    mapShown_ = false;
    if (mapOn_ && running_) phosphor_.clear();
    // Старая кривая в новом масштабе времени была бы неправдой. В Auto её тут же сменит новая.
    if (viewMoved && running_ && mode_ != TrigMode::Auto) { view_.clear(); meas_ = {}; lateText_ = false; }
    fieldDirty_ = textDirty_ = true;
}

// Ленте триггер не нужен. Перезапуск стёр бы её, а на медленных развёртках это минуты записи.
void App::triggerChanged() {
    if (rolling() && !pending_) fieldDirty_ = textDirty_ = true;
    else settingChanged(false);
}

void App::setMode(TrigMode m) {
    leaveFile();
    mode_ = m;
    remember(Topic::Mode);
    dirty_ |= PMode;
    if (m != TrigMode::Auto && tb_ > kSlowestTriggered) {
        tb_ = kSlowestTriggered;
        dirty_ |= PTime;
        view_.clear();                                    // лента снята в другом масштабе времени
        meas_ = {};
        toast(tr("500ms/div at most", "Не больше 500ms/div"_ru));
    }
    if (m == TrigMode::Single || !running_) run();
    else settingChanged(false);
}

void App::cancelAuto() {
    if (auto_ == Auto::Off) return;
    if (auto_ == Auto::Zero) zeroEnd_ = ZeroEnd::Canceled;
    if (auto_ < Auto::Zero) {                             // пробные масштаб и развёртка никому не нужны
        restore(before_);
        acq_.stop();
        recLive_ = false;                                 // и запись, снятая с ними, тоже
        view_.clear();
        meas_ = {};
    }
    auto_ = Auto::Off;
    applyFrontEnd();
    dirty_ |= PBars;
    settingChanged(false);
}

void App::press(Key k, bool repeat) {
    if (repeat && !isPad(k)) return;
    touched_ = true;
    closePopup();
    if (picture_) { closePicture(); return; }
    if (menu_.page == MenuPage::Save && !isPad(k) && k != KeyOk && k != KeyMenu) { menu_.go(MenuPage::Closed); fieldDirty_ = true; }
    cancelAuto();
    textDirty_ = true;
    if (menu_.open() && (isPad(k) || k == KeyOk || k == KeyMenu)) { menuKey(k); return; }
    switch (k) {
        case KeyMenu: menu_.go(MenuPage::Root); dirty_ |= PMenuAll; fieldDirty_ = true; break;
        case KeyRun: running_ ? stop() : run(); break;
        case KeyTrig: popup(Pop::Mode); setMode(step(mode_, 1, 3)); break;   // сообщение из setMode окно заменит
        case KeyProbe: toggleProbe(); popup(Pop::Probe); break;
        case KeyCoupling:
            ac_ = !ac_;
            dirty_ |= PCoupling;
            popup(Pop::Coupling);
            if (running_) applyFrontEnd();
            settingChanged(false);
            break;
        case KeyHalf:
            if (meas_.valid) levelUv_ = toUv((meas_.min + meas_.max) * 128);
            popup(Pop::Level);
            dirty_ |= PTrigger;
            triggerChanged();
            break;
        case KeyAuto:
            leaveFile();
            menu_.go(MenuPage::Closed);
            before_ = toSave();
            auto_ = Auto::Fast;
            mode_ = TrigMode::Auto;
            set_.type = TrigType::Rise;
            range_ = 0;                                   // ноль и точка срабатывания остаются, их сбрасывает долгое
            autoBack_ = autoAll_ = false;
            tb_ = kAutoFast;
            run();
            break;
        case KeyOk:
            if (focus_ == Focus::Cursor && cursor_ % 2 == 0) { ++cursor_; }
            else if (focus_ == Focus::Level && cursors_) { focus_ = Focus::Cursor; cursor_ = 0; }
            else focus_ = focus_ == Focus::Cursor ? Focus::Scale : step(focus_, 1, 3);
            dirty_ |= PTime | PVolt | PMemory | PTrigger;
            fieldDirty_ = true;
            break;
        default: steer(k, repeat);
    }
}

void App::longPress(Key k) {
    touched_ = true;
    closePopup();
    if (picture_) { closePicture(); return; }
    if (menu_.open() && k == KeyOk) { press(k); return; }
    cancelAuto();
    textDirty_ = fieldDirty_ = true;
    switch (k) {
        case KeyOk:
            cursors_ = !cursors_;
            focus_ = cursors_ ? Focus::Cursor : Focus::Scale;
            cursor_ = 0;
            dirty_ |= PTime | PVolt | PMemory | PTrigger;
            break;
        case KeyTrig: menu_.go(MenuPage::Trigger); dirty_ |= PMenuAll; break;
        case KeyHalf:
            groundPx_ = 0;
            levelUv_ = 0;
            trigX_ = kWaveW / 2;
            if (!viewing_) runTrigX_ = trigX_;
            dirty_ |= PTrigger | PMemory;
            if (running_) applyFrontEnd(); else rebuild();
            settingChanged(true);
            break;
        case KeyAuto:
            leaveFile();                                  // до сброса: он возвращает прежний сдвиг
            groundPx_ = 0;
            runTrigX_ = kWaveW / 2;
            press(k);
            break;
        case KeyProbe: askSave(); break;
        default: break;
    }
}

void App::selfTest() {
    leaveFile();
    acq_.stop();
    recLive_ = false;
    average_.clear();
    kept_.clear();
    mapOn_ = mapShown_ = false;             // проверка DMA пишет поверх карты яркости
    drawX_ = 320;                           // недорисованный кадр брал данные оттуда же
    hal::selfTest();
    applyFrontEnd();
    redrawAll();
    forgetKeys();
    if (running_) pending_ = true;
}

// Стрелки с зажатой кнопкой, когда крестовина и так в её режиме.
void App::steerFine(Key k, bool repeat) {
    using I = MenuItem;
    const int dir = (k == KeyUp || k == KeyRight) ? 1 : -1;
    const bool vertical = k == KeyUp || k == KeyDown;
    // На краю списка ничего не трогаем: перезапуск сбросил бы усреднение и прервал ожидание.
    const auto move = [&](I item, int at, int count) { if (at + dir >= 0 && at + dir < count) menuAction(item, dir); };
    if (heldKey_ == KeyMenu && topic() != Topic::Trigger) {
        steerTopic(k, repeat);
    } else if (heldKey_ == KeyProbe && !vertical) {
        if (!repeat) menuAction(I::Acquire, dir);
        popup(Pop::Acquire);
    } else if (heldKey_ == KeyProbe) {                    // вверх запоминает кривую заново, вниз убирает
        if (!repeat && ref_.on) menuAction(I::Reference, 1);
        if (!repeat && dir > 0) menuAction(I::Reference, 1);
        fieldDirty_ = true;
        popup(Pop::Reference);
    } else if (heldKey_ == KeyAuto) {
        if (!repeat) menuAction(vertical ? I::Curve : I::Trace, dir);   // по кругу: с автоповтором нужное не поймать
        popup(vertical ? Pop::Curve : Pop::Trace);
    } else if (set_.type >= TrigType::PulseHigh) {
        // Вверх всегда «длиннее», вниз всегда «короче», а не по очереди: можно нажимать не глядя.
        if (!vertical) steerWidth(-dir, repeat);
        else if ((set_.cond == WidthCond::Longer) != (dir > 0)) menuAction(I::Condition, dir);
        popup(Pop::Width);
    } else {
        if (!vertical) move(I::Holdoff, set_.holdoff, kHoldoffCount);
        else move(I::Noise, set_.noise, int(std::size(kNoise)));
        popup(vertical ? Pop::Noise : Pop::Holdoff);
    }
}

int App::triggerX() const {
    return running_ ? (rolling() ? -100 : runTrigX_) : std::clamp(trigX_, -100, kWaveW + 100);
}

// Граница ширины ходит по столбцам, как курсор: куда стрелка, туда и линия. Отсчёт от точки срабатывания, поэтому влево шире (dir > 0).
// Где её на экране не видно, шаг как в меню: иначе на быстрой развёртке до 10 мс пришлось бы идти минутами.
void App::steerWidth(int dir, bool repeat) {
    const int64_t div = timebaseNs(tb_);
    const SamplePlan p = plan();
    const int64_t sample = (int64_t(p.period) * 1000 + hal::kCyclesPerUs - 1) / hal::kCyclesPerUs;
    const int least = int((sample * kDivX + div - 1) / div);   // мельче выборки прибор ширину не различает
    const int step = std::max(repeat ? 6 : 1, least), x = triggerX();
    const int64_t now = (int64_t(set_.widthNs) * kDivX + div / 2) / div, next = now + dir * step;
    const bool seen = next > 0 && x - next >= 0 && x - next < kWaveW;
    const uint32_t ns = seen ? uint32_t(std::clamp<int64_t>(next * div / kDivX, kWidthMin, kWidthMax)) : nextWidth(set_.widthNs, dir);
    remember(Topic::Trigger);
    if (ns == set_.widthNs) return;
    set_.widthNs = ns;
    dirty_ |= PTrigger;
    triggerChanged();                                      // действует сразу: видно, что условие уже ловит, а что нет
}

// Стрелки с зажатой MENU: влево и вправо то, что меняли последним, вверх и вниз его уточнение.
// Триггер уточняется так же, как с зажатой TRIG, это в steerFine.
void App::steerTopic(Key k, bool repeat) {
    using I = MenuItem;
    const int dir = (k == KeyUp || k == KeyRight) ? 1 : -1;
    const bool vertical = k == KeyUp || k == KeyDown;
    const auto move = [&](I item, int at, int count) { if (at + dir >= 0 && at + dir < count) menuAction(item, dir); };
    if (topic() == Topic::Mode) {
        const bool holdoff = vertical && mode_ == TrigMode::Normal;   // Single ждёт одно событие, пауза после него ни к чему
        if (holdoff) move(I::Holdoff, set_.holdoff, kHoldoffCount);
        else if (!vertical) move(I::Pretrigger, set_.pretrigger - 1, 9);
        popup(holdoff ? Pop::Holdoff : Pop::Pretrigger);
    } else if (topic() == Topic::Acquire) {
        if (!vertical) { if (!repeat) menuAction(I::Acquire, dir); }
        else if (!repeat && (!cpu20_ || set_.fast20 != (dir > 0))) menuAction(I::Fast20, dir);
        popup(vertical ? Pop::Fast20 : Pop::Acquire);
    } else if (!vertical) {
        if (!repeat) menuAction(I::Trace, dir);
        popup(Pop::Trace);
    } else if (set_.afterglow) {
        move(I::Persist, set_.persist, kFadeCount);
        popup(Pop::Fade);
        afterglowHint();                                  // на медленной развёртке послесвечения нет: скажет вместо плашки
    } else if (set_.average) {
        move(I::Trace, set_.average - 1, 3);              // 4, 16, 64, на краю остаётся усреднение
        popup(Pop::Trace);
    } else {
        if (!repeat) menuAction(I::Curve, dir);
        popup(Pop::Curve);
    }
}

// Крестовина на главном экране.
void App::steer(Key k, bool repeat) {
    const int dir = (k == KeyUp || k == KeyRight) ? 1 : -1;
    const bool vertical = k == KeyUp || k == KeyDown;
    const bool coarse = fine() && heldKey_ == KeyHalf;    // положение по клеткам, а запись целыми экранами
    if (fine() && !coarse) { steerFine(k, repeat); return; }
    switch (active()) {
        case Focus::Scale:
            popup(vertical ? Pop::Volt : Pop::Time);      // и на краю: видно, что дальше некуда
            if (vertical) {                               // вверх = чувствительнее
                range_ = std::clamp(range_ + dir, 0, kRangeCount - 1);
                dirty_ |= PVolt;
                if (running_) applyFrontEnd();            // после STOP масштаб только рисуется
                settingChanged(false);
            } else {
                const int old = tb_;
                tb_ = std::clamp(tb_ + dir, kFastest, mode_ == TrigMode::Auto ? kTimebases - 1 : kSlowestTriggered);
                if (tb_ == old) break;
                if (!running_) {                          // середина экрана остаётся на месте
                    if (!recLive_) { tb_ = old; break; }  // листать нечего
                    const uint64_t s = spp();
                    tb_ = old;                            // дальше целой записи отдалять незачем
                    const bool whole = kWaveW * spp() >= uint64_t(last_.length) << 16;
                    if (s < kFinestZoom || (dir > 0 && whole)) break;
                    tb_ = old + dir;
                    const int64_t off = int64_t(trigX_ - kWaveW / 2) * timebaseNs(old) / timebaseNs(tb_);
                    trigX_ = clampPan(off + kWaveW / 2);
                    rebuild();
                }
                dirty_ |= PTime | PMemory;
                settingChanged(true);
            }
            break;
        case Focus::Position:
            if (vertical) {
                groundPx_ = std::clamp(coarse ? nextCell(groundPx_, dir, kDivY) : groundPx_ + dir * (repeat ? 5 : 1), -95, 95);
                // Ленту сдвигаем только на экране: вход остаётся прежним, и записанное не пропадает. Обрезанному
                // сигналу это не помогло бы, ему нужен настоящий сдвиг, а с ним и новая лента.
                const bool clipped = meas_.valid && (meas_.min == 0 || meas_.max == 255);
                if (rolling() && !pending_ && !clipped) { fieldDirty_ = textDirty_ = true; break; }
                if (running_) applyFrontEnd();
                settingChanged(false);
            } else if (running_) {
                runTrigX_ = std::clamp(coarse ? nextCell(runTrigX_, dir, kDivX) : runTrigX_ + dir * (repeat ? 10 : 2), 0, kWaveW - 1);
                dirty_ |= PMemory;
                if (rolling()) triggerChanged(); else settingChanged(true);
            } else if (recLive_) {
                trigX_ = clampPan(int64_t(trigX_) + dir * (coarse ? kWaveW : repeat ? 20 : 2));
                mapShown_ = false;
                rebuild();
            }
            break;
        case Focus::Level:
            if (vertical) {
                const int64_t lim = int64_t(kWaveH / 2) * uvPerDiv() / kDivY;
                const int64_t zero = int64_t(groundPx_) * uvPerDiv() / kDivY;
                levelUv_ = std::clamp(levelUv_ + dir * (repeat ? 3 : 1) * int64_t(uvPerDiv() / 20),
                                      -lim - zero, lim - zero);
            } else {
                set_.type = step(set_.type, dir, 5);
                remember(Topic::Trigger);
            }
            popup(vertical ? Pop::Level : Pop::Type);
            dirty_ |= PTrigger;
            triggerChanged();
            break;
        case Focus::Cursor: {
            const int d = repeat ? 6 : 1, i = cursor_ % 2;
            cursor_ = vertical ? i + 2 : i;               // стрелка сама выбирает ось
            // Активность в сцене: 0,1 вертикальные линии, 2,3 горизонтальные.
            if (vertical) curY_[i] = std::clamp(curY_[i] - dir * d, 0, kWaveH - 1);
            else curX_[i] = std::clamp(curX_[i] + dir * d, 0, kWaveW - 1);
            fieldDirty_ = true;
            break;
        }
    }
}

// После STOP середина экрана не выходит за края записи.
int App::clampPan(int64_t x) const {
    const int64_t s = int64_t(spp());
    const int64_t before = last_.trigQ16 / s, after = ((int64_t(last_.length) << 16) - last_.trigQ16) / s;
    return int(std::clamp<int64_t>(x, kWaveW / 2 - after, kWaveW / 2 + before));
}

void App::lendPad() {
    if (heldShown_) return;
    const Focus was = active();
    heldShown_ = true;
    if (widthLent()) fieldDirty_ = true;
    if (active() == was) return;
    dirty_ |= PTime | PVolt | PMemory | PTrigger;
    fieldDirty_ = true;
}
void App::hint(Pop p) {
    // Долгое действие уже готово, об этом надо знать. Сообщение к этому времени прочитано.
    if (p != Pop::Lend && toast_ && set_.popup != PopupSize::Off && !menu_.open()) { toast_ = nullptr; textDirty_ = true; }
    popup(p);
    if (isHint(pop_)) popUntil_ = ~0ull;
}
void App::releaseHeld() {
    const Focus was = active();
    if (widthLent()) fieldDirty_ = true;                  // линия границы уходит
    heldKey_ = 0;
    if (isHint(pop_)) closePopup();
    if (active() == was) return;
    dirty_ |= PTime | PVolt | PMemory | PTrigger;
    fieldDirty_ = true;
}
void App::letGo() {
    const Key k = Key(heldKey_);
    const bool used = heldUsed_, held = heldLong_;
    releaseHeld();
    if (used) padStale_ = true;
    else if (held) longPress(k);
    else press(k);
}
void App::forgetKeys() {
    keys_ = hal::keys();
    longDone_ = padStale_ = true;
    releaseHeld();
}

void App::pollKeys() {
    const uint64_t t = hal::now();
    if (t - lastKeys_ < 10 * kMs) return;
    lastKeys_ = t;
    // Реагируем с первого опроса: следующий может случиться только после расчёта кадра.
    // Помеху отсекают три чтения подряд, дребезг контактов: пауза в 10 мс между опросами.
    uint16_t stable = hal::keys();
    for (int i = 0; i < 2 && stable != keys_; ++i) {
        for (const uint64_t from = hal::now(); hal::now() - from < 100 * hal::kCyclesPerUs;) {}
        if (hal::keys() != stable) stable = keys_;
    }
    if (const uint16_t bit = heldKey_ ? uint16_t(1u << (heldKey_ - 1)) : 0; stable & bit) {
        goneAt_ = 0;
    } else if (bit) {
        constexpr uint16_t kPad = 1u << (KeyUp - 1) | 1u << (KeyDown - 1) | 1u << (KeyLeft - 1) | 1u << (KeyRight - 1);
        const bool other = stable & ~keys_ & ~kPad;       // нажали другую кнопку: эту точно отпустили, ждать нечего
        const uint16_t ms = uint16_t(t / kMs) | 1;
        const bool tap = !goneAt_ && !heldUsed_ && uint32_t(t) - heldAt_ <= kLendMs * kMs;
        if (!goneAt_) goneAt_ = ms;
        if (other || tap || uint16_t(ms - goneAt_) >= kGoneMs) {
            keys_ &= uint16_t(~bit);
            letGo();
        } else {
            stable |= bit;
        }
    }
    const uint16_t fresh = stable & ~keys_, gone = keys_ & ~stable;
    keys_ = stable;
    // Сначала они: стрелку могли нажать в тот же опрос, и она уже должна знать, что крутить.
    for (const Key k : {KeyTrig, KeyHalf, KeyAuto, KeyProbe, KeyMenu})
        if (!heldKey_ && (fresh >> (k - 1) & 1)) {        // вторая при зажатой первой не считается
            heldKey_ = k;
            heldAt_ = uint32_t(t);
            goneAt_ = 0;
            heldShown_ = heldUsed_ = heldLong_ = false;
        }
    for (int i = 0; i < 12; ++i) {
        const Key k = Key(i + 1);
        const bool lend = heldKey_ && !menu_.open() && !picture_;
        const bool settled = heldKey_ && uint32_t(t) - heldAt_ > kLendMs * kMs;
        // Другая кнопка отменяет зажатую. Но не сразу: при быстрых нажатиях внахлёст короткое действие пропадать не должно.
        if (settled && k != heldKey_ && !isPad(k) && (fresh >> i & 1)) {
            heldUsed_ = true;
            if (isHint(pop_)) closePopup();
            if (k == KeyOk) { longDone_ = true; continue; }   // только отменяет
            if (k == KeyRun && heldKey_ == KeyTrig && lend) {
                touched_ = textDirty_ = true;
                cancelAuto();
                popup(Pop::Mode);
                setMode(TrigMode::Single);
                continue;
            }
        }
        if (lendsPad(k)) {
            if (k == heldKey_ && !goneAt_) {
                if (lend && settled && !heldShown_) {
                    lendPad();
                    if (!heldUsed_) hint(Pop::Lend);
                }
                // Действие ждёт отпускания: иначе, пока думаешь, куда крутить, всё прыгнуло бы в центр.
                // У MENU долгого действия нет: меню откроется, сколько её ни держи.
                if (k != KeyMenu && !heldUsed_ && !heldLong_ && uint32_t(t) - heldAt_ > (k == KeyTrig ? kLongTrigMs : kLongMs) * kMs) {
                    heldLong_ = true;
                    hint(k == KeyTrig ? Pop::ReleaseTrig : k == KeyHalf ? Pop::ReleaseHalf : k == KeyAuto ? Pop::ReleaseAuto : Pop::ReleaseProbe);
                }
            }
            continue;
        }
        if (fresh >> i & 1) {
            if (isPad(k)) {
                padStale_ = false;
                heldUsed_ = heldKey_;                     // и в меню: одно нажатие не должно сделать двух дел
                if (lend) lendPad();
            }
            pressedAt_ = lastRepeat_ = t;
            longDone_ = false;
            if (!hasLong(k)) press(k);
        } else if (gone >> i & 1) {
            if (hasLong(k) && !longDone_) press(k);       // короткое нажатие видно только при отпускании
            longDone_ = longDone_ || hasLong(k);
        } else if (stable >> i & 1) {
            if (hasLong(k) && !longDone_ && t - pressedAt_ > kLongMs * kMs) {
                longDone_ = true;
                longPress(k);
                return;
            }
            if (isPad(k) && !padStale_ && t - pressedAt_ > 400 * kMs && t - lastRepeat_ > 70 * kMs) {
                lastRepeat_ = t;
                heldUsed_ = heldKey_;
                if (lend) lendPad();
                press(k, true);
            }
        }
    }
}

// ---------------------------------------------------------------- меню

void App::menuKey(Key k) {
    const MenuPage was = menu_.page;
    const int row = menu_.row, line = menu_.line(), top = menu_.top();
    sure_ = confirm_;
    confirm_ = MenuItem::None;                            // любая другая кнопка отменяет вопрос
    if (was == MenuPage::Files) { fileKeys(k); return; }
    if (k == KeyUp || k == KeyDown) {
        menu_.move(k == KeyUp ? -1 : 1);
        // Прокрутился весь список или только курсор. В заголовке длинного списка стоит номер пункта.
        dirty_ |= menu_.top() != top ? uint32_t(PMenuAll) : uint32_t(PMenu0 << line | PMenu0 << menu_.line() | uint32_t(menu_.count() >= Menu::kRows) * PMenu0);
        return;
    }
    if (k == KeyMenu) {
        if (was == MenuPage::Root) menu_.go(MenuPage::Closed);
        else if (was == MenuPage::Save) endSave(true);
        else if (was == MenuPage::File) openFiles(file_.key);
        else menu_.go(MenuPage::Root, int(was) - int(MenuPage::Measure));
    } else {
        menuAction(menu_.item(row), k == KeyOk ? 0 : k == KeyRight ? 1 : -1);
    }
    dirty_ |= menu_.page == was ? PMenu0 << line : menu_.open() ? uint32_t(PMenuAll) : 0u;
    fieldDirty_ = true;
}

bool App::confirm(MenuItem item, const char* question) {
    if (sure_ == item) return true;
    confirm_ = item;
    toast(question);
    return false;
}

void App::defaults() {
    store_.unlock();
    ref_.on = false;
    for (int i = 0; i < 2; ++i) { curX_[i] = kCurX[i]; curY_[i] = kCurY[i]; }
    cursors_ = false;
    cursor_ = 0;
    focus_ = Focus::Scale;
    topic_ = Topic::Trace;
    leaveFile();
    menu_.go(MenuPage::Closed);
    Saved factory;
    factory.set.russian = set_.russian;                   // язык сброс не трогает
    restore(factory);
    view_.clear();
    meas_ = {};
    run();
    settingChanged(true);
    redrawAll();
    toast(tr("Defaults set", "Настройки сброшены"_ru));
}

// С ПК прибор могут застать за чем угодно, а до пункта меню кнопками доходят только из обычной работы.
const char* App::resetSettings() {
    if (store_.disabled()) return "foreign";              // стереть чужое разрешает человек: меню об этом спрашивает
    touched_ = true;
    saveWhat_ = 0;
    sure_ = confirm_ = MenuItem::None;
    closePopup();
    if (picture_) closePicture();
    cancelAuto();
    forgetKeys();
    defaults();
    return nullptr;
}

void App::menuAction(MenuItem item, int dir) {
    using I = MenuItem;
    const int d = dir ? dir : 1;                          // OK листает вперёд
    if (item == I::OpenFiles && dir >= 0) { openFiles(~0u); return; }
    if (item == I::OpenSave && dir >= 0) { menu_.go(MenuPage::Closed); askSave(); return; }
    if (item >= I::OpenMeasure && item <= I::OpenSave) {
        if (dir < 0) menu_.go(MenuPage::Closed);
        else menu_.go(MenuPage(int(MenuPage::Measure) + int(item) - int(I::OpenMeasure)));
        return;
    }
    if (item >= I::Freq && item <= I::Rate) {
        const uint16_t bit = uint16_t(1u << (int(item) - int(I::Freq)));
        if (!(set_.measures & bit) && std::popcount(set_.measures) >= kMeasureShown) toast(tr("6 values at most", "Не больше 6 значений"_ru));
        else set_.measures ^= bit;
        return;
    }
    if (item >= I::Curve && item <= I::Persist) remember(Topic::Trace);
    else if (item >= I::Type && item <= I::Holdoff) remember(Topic::Trigger);
    else if (item == I::Pretrigger) remember(Topic::Mode);
    else if (item >= I::Acquire && item <= I::AliasCheck) remember(Topic::Acquire);
    switch (item) {
        case I::Mode: setMode(step(mode_, d, 3)); return;
        case I::Fast20: if (cpu20_) set_.fast20 = !set_.fast20; else toast(tr("Not on this board", "Нет на этой плате"_ru)); break;
        case I::Type: set_.type = step(set_.type, d, 5); break;
        case I::Condition: set_.cond = step(set_.cond, d, 2); break;
        case I::Width: set_.widthNs = nextWidth(set_.widthNs, d); break;
        case I::Noise: set_.noise = step(set_.noise, d, 3); break;
        case I::Holdoff: set_.holdoff = uint8_t(std::clamp(set_.holdoff + d, 0, kHoldoffCount - 1)); break;
        case I::Pretrigger: set_.pretrigger = uint8_t(std::clamp(set_.pretrigger + d, 1, 9)); break;
        case I::Theme: set_.light = !set_.light; redrawAll(); return;
        case I::Language: set_.russian = gRussian = !set_.russian; redrawAll(); return;
        case I::Grid: set_.grid = step(set_.grid, d, 3); return;
        case I::Popup: set_.popup = step(set_.popup, d, 3); return;
        case I::Info: set_.info = !set_.info; textDirty_ = true; return;
        case I::Curve:                                    // это только рисование: захват, лента и ожидание идут дальше
            set_.curve = step(set_.curve, d, 3);
            if (recLive_) rebuild();                      // карту люминофора обновит accumulate()
            fieldDirty_ = true;
            return;
        case I::Trace: {                                  // обычный, люминофор, послесвечение, среднее 4, 16, 64
            const int n = step(set_.afterglow ? 2 : set_.phosphor ? 1 : set_.average ? 2 + set_.average : 0, d, 6);
            set_.phosphor = n == 1 || n == 2;
            set_.afterglow = n == 2;
            set_.average = uint8_t(n > 2 ? n - 2 : 0);
            average_.clear();
            if (recLive_) rebuild();
            settingChanged(false);
            afterglowHint();
            return;
        }
        case I::Reference:                                // захват, лента и ожидание идут дальше
            if (ref_.on) { ref_.on = false; return; }
            if (!ref_.take(view_)) { toast(tr("No trace yet", "Кривой ещё нет"_ru)); return; }
            ref_.uv = recUv_;
            ref_.ground = recGround_;
            ref_.tb = viewTb_;
            ref_.trigX = viewTrigX_;
            return;
        case I::Persist: set_.persist = step(set_.persist, d, kFadeCount); settingChanged(false); return;
        case I::Acquire: {
            const int at = int(std::find(std::begin(kAcquires), std::end(kAcquires), set_.acquire) - kAcquires);
            set_.acquire = kAcquires[step(at, d, int(std::size(kAcquires)))];
            settingChanged(false);
            acquireHint();
            return;
        }
        case I::Area:                                     // меряем всегда и то и другое, меняется только показ
            set_.whole = !set_.whole;
            if (!running_ && recLive_) rebuild();         // а частота после STOP берётся из той же области
            textDirty_ = true;
            return;
        case I::AliasCheck: set_.aliasCheck = !set_.aliasCheck; settingChanged(false); return;
        case I::Zero:
            if (dir) return;
            calForce_ = calibrationForeign();
            if (calForce_ && !confirm(item, eraseQuestion())) return;
            startZero();
            return;
        case I::Volts: {                                  // со щупом X10 подстраиваем щуп, без него ступень
            if (!dir) return;
            if (viewing_) { toast(tr("Press RUN first", "Сначала нажмите RUN"_ru)); return; }   // на экране файл, а не вход прибора
            int16_t& v = x10_ ? cal_.probe : cal_.volts[kRanges[range_].gain];
            const int next = std::clamp(v + d, -kVoltsLimit, kVoltsLimit);
            if (next == v) return;
            v = int16_t(next);
            calDirty_ = true;
            recUv_ = uvPerCode(recGain_);
            if (running_) applyFrontEnd();
            settingChanged(false);
            return;
        }
        case I::Defaults:                                 // калибровку не трогает
            if (dir || (store_.disabled() && !confirm(item, eraseQuestion()))) return;
            defaults();
            return;
        case I::SelfTest: if (!dir) selfTest(); return;
        case I::OpenFile: if (!dir) openFile(file_.key); return;
        case I::DeleteFile:
            if (dir) return;
            if (rolling()) { toast(tr("Press STOP first", "Сначала нажмите STOP"_ru)); return; }
            if (!confirm(item, tr("OK again: delete", "OK ещё раз: удалить"_ru))) return;
            toast(removeFile(file_.key) ? tr("NOT DELETED: bad flash", "НЕ УДАЛЕНО: сбой флеш"_ru) : tr("Deleted", "Удалено"_ru));
            return;
        case I::SavePng: case I::SaveRaw: case I::SaveBoth:
            if (dir) return;
            saveWhat_ = uint8_t(int(item) - int(I::SavePng) + 1);
            endSave(false);
            return;
        case I::Cancel: if (!dir) endSave(true); return;
        default: return;
    }
    dirty_ |= PTrigger;
    triggerChanged();
}

void App::menuValue(MenuItem item, char* out) const {
    using I = MenuItem;
    const char* const off = tr("Off", "Выкл"_ru);
    const char* const type[] = {tr("Rise", "Фронт"_ru), tr("Fall", "Спад"_ru), tr("Both", "Оба"_ru),
                                tr("Pulse high", "Импульс +"_ru), tr("Pulse low", "Импульс -"_ru)};
    *out = 0;
    if (item >= I::OpenMeasure && item <= I::OpenSave) { put(out, "\x06"); return; }
    if (item >= I::Freq && item <= I::Rate) {
        if (set_.measures >> (int(item) - int(I::Freq)) & 1) put(out, "\x07");
        return;
    }
    switch (item) {
        case I::Mode: put(out, mode_ == TrigMode::Auto ? "Auto" : mode_ == TrigMode::Normal ? "Normal" : "Single"); break;
        case I::Fast20: put(out, !cpu20_ ? tr("N/A", "Нет"_ru) : set_.fast20 ? tr("On", "Вкл"_ru) : off); break;
        case I::Type: put(out, type[int(set_.type)]); break;
        case I::Condition: put(out, set_.cond == WidthCond::Shorter ? tr("Shorter", "Короче"_ru) : tr("Longer", "Длиннее"_ru)); break;
        case I::Width: si(out, set_.widthNs, -9, "s"); break;
        case I::Noise: put(out, set_.noise == 0 ? tr("Low", "Слабый"_ru) : set_.noise == 1 ? tr("Medium", "Средний"_ru) : tr("High", "Сильный"_ru)); break;
        case I::Holdoff: if (set_.holdoff) si(out, kHoldoffUs[set_.holdoff], -6, "s"); else put(out, off); break;
        case I::Pretrigger: put(si(out, set_.pretrigger * 10, 0, ""), "%"); break;
        case I::Theme: put(out, set_.light ? tr("Light", "Светлая"_ru) : tr("Dark", "Тёмная"_ru)); break;
        case I::Grid: put(out, set_.grid == Grid::Full ? tr("Full", "Полная"_ru) : set_.grid == Grid::Axes ? tr("Axes", "Оси"_ru) : off); break;
        case I::Curve: put(out, set_.curve == Curve::Splines ? tr("Splines", "Сплайн"_ru) : set_.curve == Curve::Lines ? tr("Lines", "Прямые"_ru) : tr("Dots", "Точки"_ru)); break;
        case I::Trace:
            if (set_.average) si(put(out, tr("Average ", "Среднее "_ru)), kAverages[set_.average], 0, "");
            else put(out, set_.afterglow ? tr("Persistence", "Послесвечение"_ru) : set_.phosphor ? tr("Phosphor", "Люминофор"_ru) : tr("Normal", "Обычный"_ru));
            break;
        case I::Area: put(out, set_.whole ? tr("Record", "Запись"_ru) : tr("Screen", "Экран"_ru)); break;
        case I::AliasCheck: put(out, set_.aliasCheck ? tr("On", "Вкл"_ru) : off); break;
        case I::Popup: put(out, set_.popup == PopupSize::Small ? tr("Small", "Мелкое"_ru) : set_.popup == PopupSize::Large ? tr("Large", "Крупное"_ru) : off); break;
        case I::Info: put(out, set_.info ? tr("On", "Вкл"_ru) : off); break;
        case I::Reference: put(out, ref_.on ? tr("On", "Вкл"_ru) : off); break;
        case I::Persist: if (kFadeMs[set_.persist]) si(out, kFadeMs[set_.persist], -3, "s"); else put(out, tr("Never", "Нет"_ru)); break;
        case I::Acquire: put(out, set_.acquire == Acquire::Auto ? tr("Auto", "Авто"_ru) : set_.acquire == Acquire::Normal ? tr("Normal", "Обычная"_ru) : set_.acquire == Acquire::Peak ? "Peak" : "HD"); break;
        case I::Volts: {
            const int v = x10_ ? cal_.probe : cal_.volts[kRanges[range_].gain];
            if (meas_.valid) out = put(si(out, toUv(int(meas_.meanQ8)), -6, "V", true), " ");
            *out++ = v < 0 ? '-' : '+';
            out = put(si(out, std::abs(v) / 10, 0, ""), ".");
            put(si(out, std::abs(v) % 10, 0, ""), std::abs(v) < 100 ? "%" : "");   // от 10% на знак нет места
            break;
        }
        case I::Language: put(out, tr("English", "Русский"_ru)); break;
        case I::Zero: case I::Defaults: case I::SelfTest: case I::OpenFile: case I::DeleteFile: put(out, "\x06"); break;
        case I::SaveRaw: case I::SaveBoth: if (!running_ && !haveRecord()) put(out, tr("no record", "нет записи"_ru)); break;
        case I::Version: put(out, kVersion); break;
        default: break;
    }
}

// Сообщение важнее окна: одно место на двоих. Рядом с меню окну тесно, да и значение видно в самом меню.
void App::popup(Pop p) {
    if (set_.popup == PopupSize::Off || toast_ || menu_.open()) return;
    pop_ = p;
    popUntil_ = hal::now() + 1000 * kMs;
    fieldDirty_ = true;
}

void App::closePopup() {
    if (pop_ == Pop::None) return;
    pop_ = Pop::None;
    fieldDirty_ = true;
}

void App::layoutPopup() {
    scene_.popup = nullptr;
    const Theme& t = theme();
    char* const v = popup_.value;
    popup_.color = t.trigger;
    popup_.small = set_.popup == PopupSize::Small || isHint(pop_);
    switch (pop_) {
        case Pop::None: return;
        case Pop::Time:
            si(v, timebaseNs(tb_), -9, "s/div");
            popup_.color = t.time;
            popup_.caption = tr("Timebase", "Развёртка"_ru);
            break;
        case Pop::Volt:
            si(v, uvPerDiv(), -6, "V/div");
            popup_.color = t.volt;
            popup_.caption = tr("Sensitivity", "Чувствительность"_ru);
            break;
        case Pop::Level:
            si(put(v, kTrigIcon[int(set_.type)]), levelUv_, -6, "V");
            popup_.caption = tr("Trigger level", "Уровень триггера"_ru);
            break;
        case Pop::Type: {
            const char* const name[] = {tr("Rise", "Фронт"_ru), tr("Fall", "Спад"_ru), tr("Both", "Оба"_ru), tr("Width", "Ширина"_ru), tr("Width", "Ширина"_ru)};
            put(put(v, kTrigIcon[int(set_.type)]), name[int(set_.type)]);
            popup_.caption = tr("Trigger", "Триггер"_ru);
            break;
        }
        case Pop::Mode:
            put(v, modeName(mode_));
            popup_.caption = tr("Trigger mode", "Режим триггера"_ru);
            break;
        case Pop::Probe:
            put(v, x10_ ? "X10" : "X1");
            popup_.color = t.volt;
            popup_.caption = tr("Probe", "Щуп"_ru);
            break;
        case Pop::Coupling:
            put(v, ac_ ? "AC" : "DC");
            popup_.color = t.volt;
            popup_.caption = tr("Input", "Вход"_ru);
            break;
        case Pop::Curve:
        case Pop::Trace:
            menuValue(pop_ == Pop::Curve ? MenuItem::Curve : MenuItem::Trace, v);
            if (pop_ == Pop::Trace && set_.afterglow && !popup_.small) put(v, tr("Persistence", "Послесв"_ru));   // целиком по-русски в окно не входит
            popup_.color = t.trace;
            popup_.caption = Menu::label(pop_ == Pop::Curve ? MenuItem::Curve : MenuItem::Trace);
            break;
        case Pop::Width:
            si(put(put(v, kTrigIcon[int(set_.type)]), set_.cond == WidthCond::Shorter ? "<" : ">"), set_.widthNs, -9, "s");
            popup_.caption = tr("Pulse width", "Ширина импульса"_ru);
            break;
        case Pop::Noise:
        case Pop::Holdoff:
            menuValue(pop_ == Pop::Noise ? MenuItem::Noise : MenuItem::Holdoff, v);
            popup_.caption = Menu::label(pop_ == Pop::Noise ? MenuItem::Noise : MenuItem::Holdoff);
            break;
        case Pop::Acquire:
            menuValue(MenuItem::Acquire, v);
            popup_.caption = Menu::label(MenuItem::Acquire);
            break;
        case Pop::Fade:
            menuValue(MenuItem::Persist, v);
            popup_.color = t.trace;
            popup_.caption = Menu::label(MenuItem::Persist);
            break;
        case Pop::Pretrigger:
        case Pop::Fast20:
            menuValue(pop_ == Pop::Fast20 ? MenuItem::Fast20 : MenuItem::Pretrigger, v);
            popup_.caption = Menu::label(pop_ == Pop::Fast20 ? MenuItem::Fast20 : MenuItem::Pretrigger);
            break;
        case Pop::Reference:
            menuValue(MenuItem::Reference, v);
            popup_.color = t.ref;
            popup_.caption = Menu::label(MenuItem::Reference);
            break;
        case Pop::Lend:                                   // сначала то, что крутят влево и вправо, потом вверх и вниз
        case Pop::ReleaseTrig:
        case Pop::ReleaseHalf:
        case Pop::ReleaseAuto:
        case Pop::ReleaseProbe:
            put(v, pop_ == Pop::ReleaseTrig ? tr("Trigger menu", "Меню TRIG"_ru) : pop_ == Pop::ReleaseHalf ? tr("Center all", "Всё в центр"_ru)
                   : pop_ == Pop::ReleaseAuto ? tr("AUTO + center", "AUTO + центр"_ru) : pop_ == Pop::ReleaseProbe ? tr("Save", "Сохранить"_ru)
                   : heldKey_ == KeyProbe ? tr("Acquire / Ref", "Выборка / Опорная"_ru)
                   : heldKey_ == KeyMenu && topic() == Topic::Mode ? (mode_ == TrigMode::Normal ? tr("Pretrig / Holdoff", "Предзап / Удерж"_ru) : tr("Pretrigger", "Предзапись"_ru))
                   : heldKey_ == KeyMenu && topic() == Topic::Acquire ? tr("Acquire / 20M", "Выборка / 20M"_ru)
                   : heldKey_ == KeyMenu && topic() == Topic::Trace ? (set_.afterglow ? tr("Trace / Fade", "Луч / Затухание"_ru)
                                                                      : set_.average ? tr("Trace / Frames", "Луч / Кадры"_ru) : tr("Trace / Curve", "Луч / Линия"_ru))
                   : heldKey_ == KeyAuto ? (fine() ? tr("Trace / Curve", "Луч / Линия"_ru) : tr("Time / Volts", "Время / Вольты"_ru))
                   : heldKey_ == KeyHalf ? (!fine() ? tr("Shift / Zero", "Сдвиг / Ноль"_ru) : running_ ? tr("By grid", "По клеткам"_ru) : tr("Screen / Grid", "Экран / Клетка"_ru))
                   : !fine() ? tr("Type / Level", "Тип / Уровень"_ru)
                   : set_.type >= TrigType::PulseHigh ? tr("Width / < >", "Ширина / < >"_ru) : tr("Holdoff / Noise", "Удержание / Фильтр"_ru));
            break;
    }
    auto width = [](const char* s, int cell) { return textW(s, Font::Small) / fontW(Font::Small) * cell; };
    if (popup_.small) {
        popup_.color = t.focus;                           // как подсветка того, что сейчас крутят стрелки
        if (obvious(pop_)) popup_.caption = "";
        popup_.w = textW(v, Font::Big) + 2 * Popup::kSmallMargin;
        if (*popup_.caption) popup_.w += textW(popup_.caption, Font::Big) + textW(Popup::kColon, Font::Big);
    } else {
        popup_.w = std::max(width(v, Popup::kValue), width(popup_.caption, Popup::kCaption)) + 2 * Popup::kMargin;
    }
    popup_.x = kFieldX + (kWaveW - popup_.w) / 2;
    scene_.popup = &popup_;
}

void App::toast(const char* s) {
    closePopup();
    toast_ = s;
    toastUntil_ = hal::now() + 2000 * kMs;
    textDirty_ = fieldDirty_ = true;
}

// Пока ждём событие в Normal и Single, показываем, какую долю времени прибор видит вход.
// Перерисовка сама останавливает быстрый захват, поэтому обновляем редко.
void App::updateState(uint64_t t) {
    uint16_t color;
    if (const char* l = stateLabel(color); l != label_) { label_ = l; dirty_ |= PState; }
    updateWatch(t);
}

void App::updateWatch(uint64_t t) {
    int now = -1;
    if (running_ && minWidthNs_) {
        now = kBlind;                                     // обещать долю нельзя: не сработает никогда
    } else if (running_ && auto_ == Auto::Off && mode_ != TrigMode::Auto && label_ && *label_ == 'W') {
        // Поиск идёт и под окном, но стирание его ненадолго прервёт. Поэтому доля появляется вместе со стиранием:
        // так она ничего не обещает раньше времени, и перерыв один, а не два.
        if (pop_ == Pop::None) {
            now = acq_.watchPercent();
            if (now < 0 && watchShown_ != kBlind) return;
        }
    }
    // Ширину последнего импульса обновляем, только когда она заметно сменилась. На быстрой развёртке ещё реже:
    // перерисовка прерывает поиск.
    int64_t pulse = 0;
    if (now >= 0 && set_.type >= TrigType::PulseHigh) {
        const uint32_t period = plan().period;
        pulse = int64_t(acq_.lastPulse() * period * 1000 / hal::kCyclesPerUs);
        const int64_t step = std::max<int64_t>(pulseNs_ / 10, period * 1500 / hal::kCyclesPerUs);
        const bool wait = watchShown_ >= 0 && t - watchAt_ < (fast_ && pulseNs_ ? 10'000 : 2000) * kMs;
        if (!pulse || wait || std::llabs(pulse - pulseNs_) <= step) pulse = pulseNs_;
    }
    // Со 100% вниз сразу, обратно не чаще раза в две секунды: каждая перерисовка прерывает поиск, и надпись мигала бы сама от себя.
    const bool same = pulse == pulseNs_ && (now == watchShown_ || (now >= 0 && watchShown_ >= 0 && watchShown_ != 100 &&
                                             (t - watchAt_ < 2000 * kMs || (now != 100 && std::abs(now - watchShown_) < 3))));
    if (same) return;
    if (now == kBlind || watchShown_ == kBlind) textDirty_ = fieldDirty_ = true;
    else if (watchVisible(now) || watchVisible(watchShown_)) cornerDirty_ = fieldDirty_ = true;   // остальные надписи и поле не трогаем
    pulseNs_ = pulse;
    watchShown_ = now;
    watchAt_ = t;
}

// ---------------------------------------------------------------- файлы

void App::note(const char* a, uint32_t number, const char* b) {
    put(si(put(note_, a), number, 0, ""), b);
    toast(note_);
}

// Вопрос задаём уже остановленному прибору: пока человек выбирает, нужный кадр не уедет.
// В Normal от прошлого события остаётся окно экрана, а с послесвечением и до первого события записи нет.
// Об этом говорим сразу, а не после выбора.
void App::askSave() {
    if (menu_.page == MenuPage::Save || saveWhat_) return;
    cancelAuto();
    under_ = menu_;
    resume_ = running_ && !rolling();                     // продолжить ленту нельзя, а новая стёрла бы прежнюю
    if (running_ && !stopping_) stop();
    askTold_ = false;
    menu_.go(MenuPage::Save);
    dirty_ |= PMenuAll;
    fieldDirty_ = true;
}

void App::endSave(bool cancel) {
    menu_ = under_;
    if (menu_.open()) dirty_ |= PMenuAll;
    fieldDirty_ = textDirty_ = true;
    if (cancel && resume_) run();
}

void App::save() {
    const int what = saveWhat_;
    saveWhat_ = 0;
    toast_ = nullptr;
    const Theme& t = theme();
    drawPlaque({.x = 100, .y = 108, .w = 120, .h = 24, .outside = t.bg, .fill = t.focus, .color = t.focusText, .border = t.focus},
               tr("Saving...", "Сохраняю..."_ru));
    const uint32_t number = files::nextNumber();
    using Error = FileWriter::Error;
    Error e = number ? Error::None : Error::Full;
    const bool record = haveRecord();
    bool raw = false, png = false;
    // Сначала запись: второй раз её не снять, а картинка получится из неё же.
    if (e == Error::None && (what & 2) && record) { e = saveRaw(number); raw = e == Error::None; }
    if (e == Error::None && (what & 1)) { textDirty_ = true; e = savePng(number); png = e == Error::None; }
    if (raw) recSaved_ = true;
    const char* const why = e == Error::Full ? tr("no space", "нет места"_ru) : tr("flash error", "сбой флеш"_ru);
    if (e != Error::None && raw) note("", number, e == Error::Full ? tr(" Raw only: no space", " Raw, PNG: нет места"_ru) : tr(" Raw only: flash error", " Raw, PNG: сбой флеш"_ru));
    else if (e != Error::None) { put(put(note_, tr("NOT SAVED: ", "НЕ ЗАПИСАН: "_ru)), why); toast(note_); }
    else if (!raw && !png) toast(noRecord());
    else note(tr("Saved ", "Записан "_ru), number, raw && png ? " PNG+Raw" : png ? (what & 2 ? tr(" PNG, no Raw", " PNG без Raw"_ru) : " PNG") : " Raw");
    forgetKeys();
    if (menu_.page == MenuPage::Files) openFiles(~0u);    // вопрос задали поверх списка: в нём новый файл
    redrawAll();
    if (resume_) run();
}

__attribute__((noinline)) FileWriter::Error App::saveRaw(uint32_t number) {
    CaptureInfo c;
    c.rec = last_;
    c.uvPerCode = recUv_;
    c.ground = recGround_;
    c.gain = recGain_;
    c.tb = tb_;
    c.range = range_;
    c.x10 = x10_;
    c.ac = ac_;
    c.groundPx = groundPx_;
    c.trigX = trigX_;
    c.levelUv = int32_t(levelUv_);
    c.type = uint8_t(set_.type);
    c.cond = uint8_t(set_.cond);
    c.widthNs = set_.widthNs;
    FileWriter w(fileKey(number, FileKind::Raw));
    saveCapture(w, c, number);
    w.commit();
    return w.error();
}

// Рабочую память берём там, где нет ни записи, ни карты яркости.
__attribute__((noinline)) FileWriter::Error App::savePng(uint32_t number) {
    uint8_t* const arena = reinterpret_cast<uint8_t*>(hal::ring);
    uint8_t* scratch = arena;
    uint32_t bytes = hal::kSmallRing * 2;
    const bool map = mapOn_ && mapShown_ && !phosphor_.empty();
    if (map) {
        // Карту надо показать, а запись сберечь. Порт отдаёт 16 бит, из них нужны 8: сжимаем её вдвое на месте.
        for (uint32_t i = 0; i < hal::kSmallRing; ++i) arena[i] = decode(hal::ring[i]);
        scratch = arena + hal::kSmallRing;
        bytes = hal::kSmallRing;
    } else if (mapOn_) {
        phosphor_.clear();
        mapShown_ = false;
        scratch = hal::store();
    } else if (last_.store == Store::Raw) {
        kept_.clear();                                    // запись ещё цела, RUN спрячет её окно заново
        scratch = arena + hal::kRingSize * 2;
        bytes = hal::kArenaBytes - hal::kRingSize * 2 - Average::kBytes;   // среднее ещё на экране
    }
    FileWriter w(fileKey(number, FileKind::Png));
    saveScreen(w, scratch, bytes, theme().bar, [](void* a, int y0, int y1) { static_cast<App*>(a)->drawRows(y0, y1); }, this);
    w.commit();
    if (map) for (uint32_t i = hal::kSmallRing; i-- > 0;) { const uint8_t c = arena[i]; hal::ring[i] = encodeRaw(c); }
    if (mapOn_ && !map) phosphor_.clear();
    return w.error();
}

// Весь экран без прибора вокруг: только то, что попадает в строки [y0, y1).
void App::drawRows(int y0, int y1) {
    uint32_t parts = 0;
    if (y0 < kTopH) parts |= PState | PTime | PMemory | PVolt | PBattery;
    if (y1 > kBottomY) parts |= PMode | PProbe | PCoupling | PTrigger;
    if (y0 < kPlotY + kPlotH && y1 > kPlotY) {
        if (menu_.open()) parts |= PMenuAll;
        startDrawing();
        while (drawX_ < fieldEnd()) drawColumns();
    }
    for (; parts; parts &= parts - 1) drawPart(parts & (~parts + 1));
}

// Список, начиная с файла near или ближайшего старше него.
void App::openFiles(uint32_t near) {
    files::feed = keepFeeding();
    menu_.files = files::list(near == ~0u ? near : near + 1, true, list_, Menu::kRows - 1);
    if (!menu_.files) menu_.files = files::list(~0u, true, list_, Menu::kRows - 1);
    freeKb_ = files::freeKb();
    files::feed = nullptr;
    menu_.go(MenuPage::Files);
    dirty_ |= PMenuAll;
}

const char* App::removeFile(uint32_t key, const uint32_t* crc) {
    if (rolling()) return "roll";
    FileInfo f;
    uint32_t now = 0;
    if (!files::list(key + 1, true, &f, 1, &now) || f.key != key) return "missing";
    if (crc && *crc != now) return "changed";
    // Сектор стирается от 45 мс до 400, выборки за это время некому забирать.
    if (running_) { acq_.stop(); startAfterDraw_ = true; acq_.resetWatch(); }
    const bool gone = files::erase(key);
    // Удалить могли и с ПК, пока на экране список или меню этого файла.
    if (menu_.page == MenuPage::Files) openFiles(selected() ? selected() : ~0u);
    else if (menu_.page == MenuPage::File && file_.key == key) openFiles(key);
    return gone ? nullptr : "flash";
}

void App::fileKeys(Key k) {
    const int row = menu_.row;
    if (k == KeyMenu || k == KeyLeft) {
        menu_.go(MenuPage::Root, int(MenuItem::OpenFiles) - int(MenuItem::OpenMeasure));
    } else if (!menu_.files) {
        return;
    } else if (k == KeyUp || k == KeyDown) {
        const bool down = k == KeyDown;
        const int next = row + (down ? 1 : -1);
        if (next >= 0 && next < menu_.files) {
            menu_.row = next;
            dirty_ |= PMenu0 << (row + 1) | PMenu0 << (next + 1);
            return;
        }
        FileInfo one;                                     // край окна: сдвигаем список на строку
        files::feed = keepFeeding();
        const int found = files::list(list_[row].key, down, &one, 1);
        files::feed = nullptr;
        if (!found) return;
        if (down) std::copy(list_ + 1, list_ + menu_.files, list_);
        else std::copy_backward(list_, list_ + menu_.files - 1, list_ + menu_.files);
        list_[row] = one;
    } else {
        file_ = list_[row];
        menu_.go(MenuPage::File);
    }
    dirty_ |= PMenuAll;
}

void App::openFile(uint32_t key) {
    FileReader in;
    files::feed = keepFeeding();
    const bool good = in.open(key) && in.intact();
    if (good && FileKind(key & 3) == FileKind::Png) {
        picture_ = showPicture(in);
        if (!picture_) { redrawAll(); toast(tr("Not our PNG", "PNG не с прибора"_ru)); }
        files::feed = nullptr;
        return;
    }
    files::feed = nullptr;
    if (!good) { toast(tr("File is damaged", "Файл повреждён"_ru)); return; }
    // Идущая лента такая же запись: в ней могут быть минуты.
    // В Normal файл сотрёт спрятанное событие. Повторяющийся сигнал снимется снова, о нём не спрашиваем.
    const bool rare = mode_ == TrigMode::Normal && kept_.triggered() && !keptSaved_ && hal::now() - lastTrig_ > windowCycles(tb_) * 2 + 400 * kMs;
    const bool unsaved = running_ ? rolling() || rare : recLive_ && !recSaved_ && !viewing_;
    if (unsaved && !confirm(MenuItem::OpenFile, tr("OK again: lose record", "OK: запись пропадёт"_ru))) return;
    const bool wasRunning = running_;
    if (running_) { held(); recLive_ = false; }
    average_.clear();                                     // файл ляжет в ту же память
    CaptureInfo c;
    bool spoiled;
    const Saved own = toSave();
    if (!loadCapture(in, c, spoiled)) {
        if (spoiled) {
            leaveFile();
            recLive_ = mapOn_ = mapShown_ = false;
            view_.clear();
            meas_ = {};
            fieldDirty_ = true;
        }
        if (wasRunning) run();
        toast(tr("File is damaged", "Файл повреждён"_ru));
        return;
    }
    kept_.clear();                                        // после файла прошлое событие только запутало бы
    before_ = own;
    viewing_ = recLive_ = recSaved_ = true;
    mapOn_ = mapShown_ = false;
    last_ = c.rec;
    recUv_ = fileUv_ = c.uvPerCode;
    recGain_ = c.gain;
    recGround_ = c.ground;
    dimmed_ = last_.lost != 0;
    tb_ = c.tb;
    range_ = c.range;
    x10_ = fileX10_ = c.x10;
    ac_ = c.ac;
    groundPx_ = c.groundPx;
    levelUv_ = c.levelUv;
    trigX_ = clampPan(c.trigX);
    showCapture(last_.basePeriod, last_.period, last_.length);
    menu_.go(MenuPage::Closed);
    rebuild();
    redrawAll();
}

void App::leaveFile() {
    if (!viewing_) return;
    const Saved own = toSave();
    viewing_ = recLive_ = false;
    restore(own);
    recUv_ = uvPerCode(recGain_);
    view_.clear();
    meas_ = {};
    dirty_ |= PBars;
    fieldDirty_ = textDirty_ = true;
}

void App::closePicture() {
    picture_ = false;
    redrawAll();
}

// ---------------------------------------------------------------- главный цикл

constexpr uint32_t kVoltsPatience = uint32_t(uint64_t(hal::kCpuHz) * 5 >> 20);   // страница спрашивает несколько раз в секунду

void App::tick() {
    pollKeys();
    const uint64_t t = hal::now();
    if (picture_) {
        if (running_ && !startAfterDraw_) acq_.poll();    // лента пишется и пока смотрим картинку
        if (!shotAt_) return;
        closePicture();
    }
    pollCharger(t);
    if (!running_ && t - lastBattery_ > kBatteryEvery) measureBattery();
    // Время берём заново: замер мог быть только что, позже t, и разность без знака стала бы огромной.
    if (!batteryOld_ && battery_ >= 0 && hal::now() - lastBattery_ > kBatteryOld) { batteryOld_ = true; dirty_ |= PBattery; }
    if (t > popUntil_) closePopup();
    if (toast_ && t > toastUntil_) { toast_ = nullptr; textDirty_ = fieldDirty_ = true; }
    updateState(t);
    // Пишем один раз, когда с пункта ушли, а не на каждое нажатие.
    if (calDirty_ && menu_.item(menu_.row) != MenuItem::Volts) saveCal(tr("Volts saved", "Вольты записаны"_ru));
    if (auto_ == Auto::Volts && uint32_t(t >> 20) - voltsAsked_ > kVoltsPatience) cancelAuto();   // страницу закрыли
    if (shotAt_ && shotDue(t)) sendShot();
    if (menu_.page == MenuPage::Save && !running_ && !askTold_) {
        askTold_ = true;
        if (!haveRecord()) { toast(noRecord()); dirty_ |= PMenuAll; }
    }
    if (saveWhat_ && !running_ && !drawing()) save();
    if (auto_ == Auto::Off && t - offered_ > 100 * kMs) { offered_ = t; store_.offer(toSave()); }

    if (pending_ && running_) {
        pending_ = false;
        pulseNs_ = 0;
        acq_.resetWatch();
        if (plan().period < drawSafe_ || (scene_.dwell && recLive_)) {
            acq_.stop();
            startAfterDraw_ = true;
        } else {
            restart();
        }
    }
    if (running_ && !startAfterDraw_) {
        const auto state = acq_.poll();
        if (state == Acquisition::State::Done) {
            if (drawX_ >= fieldEnd()) onRecord();          // сначала дорисуем прошлый кадр
        } else if (state == Acquisition::State::Roll && drawX_ >= fieldEnd() && t - lastRoll_ > 50 * kMs) {
            lastRoll_ = t;
            last_ = acq_.rollView();
            markRecord();
            dimmed_ = false;
            view_.build(last_, {spp(), kWaveW, set_.curve}, &acq_);
            avgShown_ = false;
            viewTb_ = tb_;
            viewTrigX_ = kWaveW;
            if (measureDue()) { whole_ = meas_ = measure(last_, 0, last_.length, &acq_); wholeOk_ = meas_.valid; trueFrequency(); hideDoubtful(); remeasure_ = false; measured(); }
            startDrawing();
        } else if (stopping_ && t > stopAt_) {
            stop();
        }
    }

    // Пока кадры идут, цифры обновятся сами, а лишнее рисование отняло бы время у ожидания. Свежий кадр в памяти ждём: его окно ещё спрячут.
    const bool late = lateText_ && auto_ == Auto::Off && hal::now() > std::max(lastRead_, lastTrig_) + 250 * kMs && drawX_ >= fieldEnd() &&
                      (running_ ? mode_ == TrigMode::Normal && !recLive_ && (mapOn_ || !kept_.empty()) : recLive_);
    if (late) fieldDirty_ = true;
    // При быстрой выборке шина памяти нужна DMA целиком: рисуем только между захватами.
    const auto st = acq_.state();
    const bool busy = running_ && !startAfterDraw_ && fast_ &&
                      (st == Acquisition::State::Search || st == Acquisition::State::Tail);
    if (busy) {
        if (st == Acquisition::State::Tail || auto_ != Auto::Off || !(dirty_ || fieldDirty_ || store_.due())) return;
        acq_.stop();
        if (hal::now() - lastBattery_ > kBatteryEvery) measureBattery();   // до рисования, чтобы не прерываться второй раз
        startAfterDraw_ = true;
    }
    if (late) measureLate();
    store_.step();
    if (store_.takeFailure()) toast(tr("Settings NOT SAVED", "Настройки НЕ ЗАПИСАНЫ"_ru));
    if (!drawStep() && startAfterDraw_ && running_ && settingsWritten(t)) restart();
}

const char* App::stateLabel(uint16_t& color) const {
    const Theme& t = theme();
    color = t.run;
    if (!running_) { color = t.stop; return viewing_ ? "FILE" : "STOP"; }
    if (auto_ != Auto::Off) { color = t.wait; return auto_ == Auto::Zero ? "ZERO" : auto_ == Auto::Volts ? "CAL" : "SET"; }
    if (mode_ == TrigMode::Auto && tb_ >= kRollFrom) return "ROLL";
    if (mode_ != TrigMode::Single && lastTrig_ && hal::now() - lastTrig_ < windowCycles(tb_) * 2 + 400 * kMs) return "T'D";
    if (mode_ == TrigMode::Auto) return "AUTO";
    color = t.wait;
    return "WAIT";
}

// ---------------------------------------------------------------- экран

int App::fieldEnd() const { return menu_.open() ? kMenuX : 320; }

void App::redrawAll() {
    // Медленный захват идёт и во время заливки: в Peak и HD кольцо проходит за 1,6 мс, поэтому красим полосами.
    const bool feed = running_ && !startAfterDraw_ && !fast_;
    const int rows = feed ? 8 : 240;
    for (int y = 0; y < 240; y += rows) {
        hal::fill(0, y, 320, rows, theme().bar);
        if (feed) acq_.poll();
    }
    dirty_ = PBars | (menu_.open() ? uint32_t(PMenuAll) : 0u);
    fieldDirty_ = textDirty_ = true;
    wipeField();
}

// Снимок берём между кадром и новым захватом: запись ещё цела, и на ПК уйдёт то же, что на экране.
// Если кадров нет (ждём событие), через 0,7 с снимаем как есть, но не посреди добора записи.
// Медленному захвату передача не мешает, там добор не ждём: он тянется секунды.
bool App::shotDue(uint64_t t) const {
    if (drawing()) return false;
    if (!running_ || startAfterDraw_) return true;
    return t - shotAt_ > 700 * kMs && (acq_.state() != Acquisition::State::Tail || slowSampling());
}

// За медленной выборкой успеваем следить, быструю проще начать заново.
// Ленту не бросаем никогда: в ней могут быть минуты записи.
Acquisition* App::keepFeeding() {
    if (!running_ || (!startAfterDraw_ && (rolling() || slowSampling()))) return running_ ? &acq_ : nullptr;
    acq_.stop();
    startAfterDraw_ = true;
    acq_.resetWatch();
    return nullptr;
}

void App::sendShot() {
    shotAt_ = 0;
    Acquisition* const feed = keepFeeding();              // передача идёт секунды
    remote::mirroring = true;
    remote::feed = feed;
    redrawAll();
    while (drawStep()) if (feed) acq_.poll();
    remote::feed = nullptr;
    remote::mirroring = false;
    remote::finish();
}

void App::report(remote::Text& t) const {
    uint16_t color;
    const auto& s = acq_.stats();
    t.add("state", stateLabel(color));
    t.add("mode", mode_ == TrigMode::Auto ? "auto" : mode_ == TrigMode::Normal ? "normal" : "single");
    t.add("running", running_);
    t.add("memory", recLive_);
    t.add("menu", menu_.open());
    t.add("file", viewing_ ? file_.number() : 0);
    t.add("tb_ns", timebaseNs(tb_));
    t.add("uv_div", uvPerDiv());
    t.add("x10", x10_);
    t.add("level_uv", levelUv_);
    t.add("plan_period", plan().period);
    t.add("plan_live", plan().live);
    t.add("watch", watchShown_);
    t.add("records", s.records);
    t.add("scan_gaps", s.scanGaps);
    t.add("late_stops", s.lateStops);
    t.add("lost_records", s.lostRecords);
    t.add("rec_points", last_.length);
    t.add("rec_period", last_.period);
    t.add("rec_store", int(last_.store));
    t.add("rec_triggered", last_.triggered);
    t.add("rec_trig_q16", last_.trigQ16);
    t.add("rec_uv_code", recUv_);
    t.add("rec_ground", recGround_);
    t.add("cal_offset", cal_.offset);
    t.add("cal_scale", cal_.scale);
    t.add("cal_volts", cal_.volts[recGain_]);
    t.add("cal_probe", cal_.probe);
    t.add("battery", battery_);                           // проценты, -1 = неизвестно или идёт зарядка
    t.add("battery_age_s", int64_t((hal::now() - lastBattery_) / hal::kCpuHz));
    t.add("battery_code", (batteryQ4_ + 8) >> 4);
    t.add("charging", charging_);
    t.add("averaged", averaged());
    t.add("reference", ref_.on);
    t.add("valid", meas_.valid);
    t.add("freq_mhz", meas_.periodic ? int64_t(meas_.freqMilliHz) : 0);   // миллигерцы
    t.add("duty_permille", meas_.dutyPermille);
    t.add("min_uv", toUv(levels().minQ4 * 16));
    t.add("max_uv", toUv(levels().maxQ4 * 16));
    t.add("avg_uv", toUv(int(levels().meanQ8)));
    t.add("rms_uv", rmsUv(levels()));
    t.add("keep_us", keptUs_);                            // копирование прошлого окна в Normal. Последним: ответ почти полон
}

// Имена читает web/src/screen.ts. Весь ответ должен войти в один кусок: лишнее молча обрезалось бы (тест curveIsTheScreen).
bool App::reportScreen(remote::Text& t) const {
    const bool drawn = !menu_.open() && !picture_;
    t.add("drawn", drawn);
    if (!drawn) return false;
    const Scene& s = scene_;
    char b[32];
    const auto bar = [&](const char* name, Bar what) { barText(what, b); t.add(name, b); };
    uint16_t color;
    t.add("state", stateLabel(color));
    t.add("state_color", color);
    bar("time", Bar::Time);
    bar("volt", Bar::Volt);
    bar("trigger", Bar::Trigger);
    bar("points", Bar::Points);
    bar("rate", Bar::Rate);
    t.add("mode", modeName(mode_));
    t.add("x10", x10_);
    t.add("ac", ac_);
    t.add("running", running_);
    t.add("battery", charging_ ? -2 : battery_);          // -2 = заряжается, -1 = неизвестно
    int from, to, trig;
    memorySpan(from, to, trig);
    t.add("mem_from", from);
    t.add("mem_to", to);
    t.add("mem_trig", trig);
    t.add("light", set_.light);
    t.add("grid", int(s.grid));
    t.add("focus", int(active()));
    t.add("fade_ms", mapOn_ ? int64_t(kFadeMs[set_.persist]) : -1);   // 0 = не гаснет, -1 = послесвечения нет
    t.add("dot", view_.dot);
    t.add("phosphor", set_.phosphor);
    t.add("dim", s.dimmed);
    t.add("px_q12", s.pxPerCodeQ12);
    t.add("ground", s.ground);
    t.add("ground_y", s.groundY);
    t.add("seen_top", s.seenTop);
    t.add("seen_bottom", s.seenBottom);
    t.add("level_y", s.levelY);
    t.add("trig_x", s.trigX);
    if (s.ref) {
        t.add("ref_px_q12", s.refScale.pxPerCodeQ12);
        t.add("ref_ground", s.refScale.ground);
    }
    if (s.cursors) {
        t.add("cur_x0", s.cursorX[0]);
        t.add("cur_x1", s.cursorX[1]);
        t.add("cur_y0", s.cursorY[0]);
        t.add("cur_y1", s.cursorY[1]);
        t.add("cur_on", s.cursorActive);
    }
    if (const Popup* const p = s.popup) {
        t.add("pop_small", p->small);
        t.add("pop_color", p->color);
        t.add("pop_name", p->caption);
        t.add("pop_value", p->value);
    }
    t.add("end", 1);
    return true;
}

void App::startDrawing() {
    if (running_) { const SamplePlan p = plan(); showPlan(p, captureConfig(p)); }
    // Цифры обновляем четыре раза в секунду, иначе последний знак не прочитать.
    const uint64_t t = hal::now();
    if (textDirty_ || (!afterSilence_ && t - lastRead_ > 250 * kMs)) { lastRead_ = t; textDirty_ = false; layoutText(); }
    else if (cornerDirty_) layoutCorner();
    layoutPopup();
    Scene& s = scene_;
    s.theme = &theme();
    s.view = &view_;
    const bool live = last_.length && (recLive_ || (running_ && rolling()));
    s.time = {live ? spp() : 0, running_ && rolling() ? kWaveW : trigX_, set_.curve};
    s.map = mapShown_ && !phosphor_.empty() ? &phosphor_ : nullptr;
    // Отдельные выборки рисует обычный вид: там они крупные.
    const bool dots = set_.curve == Curve::Dots && s.time.sppQ16 < 65536;
    s.dwell = set_.phosphor && !s.map && live && !dots ? &last_ : nullptr;
    s.grid = set_.grid;
    setScale();
    s.ref = ref_.on && !(running_ && rolling()) ? &ref_ : nullptr;   // у ленты нет триггера, совместить не с чем
    if (s.ref) {
        s.refStep = ref_.step(tb_);
        s.refScale = {int32_t(int64_t(ref_.uv) * kDivY * 4096 / uvPerDiv()), ref_.ground, s.groundY};
    }
    // На ходу и пока записи нет показываем, что увидит АЦП на нынешнем пределе, после STOP что он видел в этой записи.
    Vertical adc = s;
    if (running_ || !last_.length) {
        adc.pxPerCodeQ12 = int32_t(int64_t(uvPerCode()) * kDivY * 4096 / uvPerDiv());
        adc.ground = zeroCode();
    }
    s.seenTop = std::clamp(adc.rowQ4(255 * 16) >> 4, 0, kWaveH);
    s.seenBottom = std::clamp((adc.rowQ4(0) >> 4) + 1, 0, kWaveH);
    s.levelY = levelY();
    s.trigX = triggerX();
    s.widthActive = widthLent();
    s.widthX = set_.type < TrigType::PulseHigh || (running_ && rolling()) ? Scene::kNoWidth
             : s.trigX - int(std::min<int64_t>((int64_t(set_.widthNs) * kDivX + timebaseNs(tb_) / 2) / timebaseNs(tb_), 10'000));
    s.dimmed = dimmed_;
    s.levelActive = active() == Focus::Level;
    s.positionActive = active() == Focus::Position;
    s.cursors = cursors_;
    for (int i = 0; i < 2; ++i) { s.cursorX[i] = curX_[i]; s.cursorY[i] = curY_[i]; }
    s.cursorActive = active() == Focus::Cursor ? cursor_ : -1;
    // Прошлый кадр мог остаться недорисованным: пока полный не дошёл до конца, следующий тоже полный.
    end_ = fieldEnd();
    still_ = stillPart(s, end_);
    onlyBeam_ = still_ == shownStill_;
    if (!onlyBeam_) shownStill_ = 0;
    // Надписи угла появляются в ожидании и пропадают с событием. Ради них выводим только их место, прежнее и новое.
    Box place;
    s.patch = {};
    if (cornerPart(s, place) != shownCorner_) {
        shownCorner_ = 0;
        shownBox_.add(place);
        s.patch = shownBox_;
    }
    drawX_ = 0;
    fieldDirty_ = false;
}

void App::drawColumns() {
    // Посреди кадра меню закрыли, и поле стало шире: справа на экране ещё меню, строк луча там мало.
    if (fieldEnd() != end_) { end_ = fieldEnd(); onlyBeam_ = false; wipeField(); }
    const int to = std::min(drawX_ + 8, fieldEnd());
    // Снимок в файл собирается полосами в памяти: там нужны целые столбцы, а на экране ничего не меняется.
    drawField(scene_, drawX_, to, hal::tap ? nullptr : &painted_, onlyBeam_ && !hal::tap);
    drawX_ = to;
    if (drawX_ >= fieldEnd() && !hal::tap) {
        shownStill_ = still_;
        shownCorner_ = cornerPart(scene_, shownBox_);
    }
}

// Один небольшой кусок экрана за вызов, чтобы поиск триггера не отставал.
bool App::drawStep() {
    drawFeed = capturing();
    const bool drawn = drawNext();
    drawFeed = nullptr;
    return drawn;
}

bool App::drawNext() {
    if (dirty_) {
        const uint32_t part = dirty_ & (~dirty_ + 1);
        dirty_ &= ~part;
        drawPart(part);
        return true;
    }
    if (drawX_ >= fieldEnd()) {
        if (!fieldDirty_) return false;
        startDrawing();
    }
    drawColumns();
    return true;
}

void App::barText(Bar what, char* out) const {
    out[0] = 0;
    switch (what) {
        case Bar::Time: si(put(out, "H "), timebaseNs(tb_), -9, "s"); break;
        case Bar::Volt: si(put(out, "V "), uvPerDiv(), -6, "V"); break;
        case Bar::Trigger: {
            // У импульсного триггера важнее ширина из условия, уровень виден линией на графике.
            char* const e = put(out, kTrigIcon[int(set_.type)]);
            if (set_.type < TrigType::PulseHigh) si(e, levelUv_, -6, "V");
            else si(put(e, set_.cond == WidthCond::Shorter ? "<" : ">"), set_.widthNs, -9, "s");
            break;
        }
        case Bar::Points: {
            // Точек во всей записи: на ходу сколько поместится, после STOP сколько есть.
            // Память делится на степени двойки, поэтому k = 1024: выходит ровно 16k и 24k.
            const bool kilo = capPoints_ >= 1024;
            if (capPoints_) si(out, kilo ? (capPoints_ + 512) / 1024 : capPoints_, 0, kilo ? "k" : "");
            break;
        }
        case Bar::Rate: if (capPeriod_) si(out, hal::kCpuHz / capPeriod_, 0, "Sa"); break;   // без /s: места мало
    }
}

void App::drawPart(uint32_t part) {
    const Theme& t = theme();
    char b[32];
    auto outlined = [&](int x, int w, const char* text, uint16_t color, bool active) {
        drawPlaque({.x = x, .y = 0, .w = w, .h = kTopH, .outside = t.bar, .fill = active ? t.focus : t.bar,
                    .color = active ? t.focusText : color, .border = active ? t.focus : color}, text);
    };
    auto solid = [&](int x, int w, const char* text, bool active, const char* right = nullptr) {
        const uint16_t fill = active ? t.focus : t.plaque, color = active ? t.focusText : t.plaqueText;
        drawPlaque({.x = x, .y = kBottomY, .w = w, .h = kBottomH, .outside = t.bar, .fill = fill, .color = color,
                    .border = fill, .align = right ? Align::Left : Align::Center}, text, right, color);
    };
    switch (part) {
        case PState: {
            uint16_t c;
            const char* l = stateLabel(c);
            drawPlaque({.x = 0, .y = 0, .w = 52, .h = kTopH, .outside = t.bar, .fill = c, .color = 0xFFFF, .border = c}, l);
            break;
        }
        case PTime:
            barText(Bar::Time, b);
            outlined(54, 74, b, t.time, active() == Focus::Scale);
            break;
        case PMemory: drawMemory(); break;
        case PVolt:
            barText(Bar::Volt, b);
            outlined(206, 74, b, t.volt, active() == Focus::Scale);
            break;
        case PBattery: drawBattery(); break;
        case PMode:
            solid(0, 62, modeName(mode_), false);
            break;
        case PProbe: solid(64, 35, x10_ ? "X10" : "X1", false); break;
        case PCoupling: solid(101, 26, ac_ ? "AC" : "DC", false); break;
        case PTrigger: {
            barText(Bar::Trigger, b);
            constexpr int kX = 129, kW = 80, kPointsX = kX + kW + 2, kRateX = 249;
            const bool on = active() == Focus::Level;
            const uint16_t fill = on ? t.focus : t.plaque;
            drawPlaque({.x = kX, .y = kBottomY, .w = kW, .h = kBottomH, .outside = t.bar, .fill = fill, .color = on ? t.focusText : t.plaqueText,
                        .border = fill, .font = fontFor(textW(b, Font::Small) / fontW(Font::Small), kW - 4)}, b);
            barText(Bar::Points, b);
            constexpr int kPointsW = kRateX - 2 - kPointsX;
            drawPlaque({.x = kPointsX, .y = kBottomY, .w = kPointsW, .h = kBottomH, .outside = t.bar, .fill = t.plaque, .color = t.plaqueText,
                        .border = t.plaque, .font = fontFor(textW(b, Font::Small) / fontW(Font::Small), kPointsW - 4)}, b);
            barText(Bar::Rate, b);
            solid(kRateX, 320 - kRateX, b, false);
            break;
        }
        default:
            if (!hal::tap) wipeField();                   // меню легло поверх поля
            drawMenuRow(std::countr_zero(part) - std::countr_zero(uint32_t(PMenu0)));
            break;
    }
}

// Полоска памяти: линия = вся запись, толстая часть = то, что на экране, штрих = триггер.
bool App::memorySpan(int& a, int& b, int& trig) const {
    a = 0, b = kMemSpan, trig = -1;
    if (!last_.length || !(running_ || recLive_) || (running_ && rolling())) return false;
    const int64_t len = int64_t(last_.length) << 16, s = int64_t(spp());
    const int64_t from = last_.trigQ16 - int64_t(running_ ? runTrigX_ : trigX_) * s;
    a = int(std::clamp<int64_t>(from * kMemSpan / len, 0, kMemSpan - 2));
    b = int(std::clamp<int64_t>((from + kWaveW * s) * kMemSpan / len, a + 2, kMemSpan));
    trig = int(std::clamp<int64_t>(last_.trigQ16 * kMemSpan / len, 0, kMemSpan - 1));
    return true;
}

void App::drawMemory() {
    const Theme& t = theme();
    const uint16_t frame = active() == Focus::Position ? t.focus : t.frame;
    static_assert(kMemSpan == kMemW - 12);
    int a, b, trig;
    memorySpan(a, b, trig);
    for (int i = 0; i < kMemW; ++i) {
        uint16_t c[kTopH];
        const bool edge = i == 0 || i == kMemW - 1;
        for (int r = 0; r < kTopH; ++r)
            c[r] = edge ? (r > 1 && r < kTopH - 2 ? frame : t.bar) : (r == 0 || r == kTopH - 1) ? frame : t.bar;
        const int x = i - 6;
        if (x >= 0 && x < kMemSpan) {
            c[8] = t.muted;
            if (x >= a && x < b) for (int r = 6; r <= 10; ++r) c[r] = t.trace;
            if (x == trig) for (int r = 3; r <= 13; ++r) c[r] = t.trigger;
        }
        hal::blit(kMemX + i, 0, 1, kTopH, c);
    }
}

// Звать только при остановленном захвате.
void App::measureBattery() {
    const bool forget = hal::now() - lastBattery_ > kBatteryForget;
    lastBattery_ = hal::now();
    const int code = hal::batteryCode() * 16;
    batteryQ4_ = batteryQ4_ && code && !forget ? batteryQ4_ + (code - batteryQ4_) / 4 : code;
    // При зарядке напряжение завышено, и процент был бы неправдой.
    const int p = charging_ ? kNoBattery : batteryPercent((batteryQ4_ + 8) >> 4);
    if (batteryOld_) { batteryOld_ = false; dirty_ |= PBattery; }
    // На один процент туда и обратно не дёргаемся: это шум и разная нагрузка.
    if (p == battery_ || (p > 0 && p < 100 && battery_ >= 0 && std::abs(p - battery_) < 2)) return;
    battery_ = p;
    dirty_ |= PBattery;
}

// Перерисовка сбивает ожидание события, поэтому верим разъёму, только когда он две секунды твердит одно.
void App::pollCharger(uint64_t t) {
    if (t - plugPoll_ < 250 * kMs) return;
    plugPoll_ = t;
    plugTicks_ = hal::charging() != charging_ ? uint8_t(plugTicks_ + 1) : uint8_t(0);
    if (plugTicks_ < 8) return;
    charging_ = !charging_;
    plugTicks_ = 0;
    batteryQ4_ = 0;                                       // напряжение скачком другое, прошлые замеры не годятся
    battery_ = kNoBattery;                                // до нового замера значок пустой
    batteryOld_ = false;
    lastBattery_ = t - kBatteryEvery;
    dirty_ |= PBattery;
}

void App::drawBattery() {
    const Theme& t = theme();
    static constexpr uint8_t kBolt[9] = {0x07, 0x0E, 0x1C, 0x3F, 0x06, 0x0C, 0x18, 0x30, 0x40};
    const bool digits = !charging_ && battery_ >= 0;
    const uint16_t color = charging_ ? t.time : battery_ < 0 || batteryOld_ ? t.muted : battery_ <= 15 ? t.bad : t.text;
    char b[8];
    b[0] = 0;
    if (digits) si(b, battery_, 0, "");
    const TextItem text{int16_t(17 - textW(b, Font::Small) / 2), 1, Font::Small, color, b};
    for (int i = 0; i < 36; ++i) {
        uint16_t c[kTopH];
        std::fill(c, c + kTopH, t.bar);
        const int x = i - 3;                              // корпус 28×13, носик 2×5
        if (x >= 0 && x < 28) {
            for (int r = 2; r < 15; ++r) if (x == 0 || x == 27 || r == 2 || r == 14) c[r] = color;
            if (digits && x >= 2 && (x - 2) * 100 < battery_ * 24)
                for (int r = 4; r < 13; ++r) c[r] = blend(t.bar, color, 11);
            if (charging_ && x >= 10 && x < 18)
                for (int r = 0; r < 9; ++r) if (kBolt[r] >> (17 - x) & 1) c[r + 4] = color;
            if (digits) textColumn(c, 0, kTopH, i, text);
        } else if (x == 28 || x == 29) {
            for (int r = 6; r < 11; ++r) c[r] = color;
        }
        hal::blit(284 + i, 0, 1, kTopH, c);
    }
}

void App::drawMenuRow(int row) {
    if (!menu_.open()) return;
    const Theme& t = theme();
    Plaque p{.x = kMenuX, .y = kPlotY + row * kRowH, .w = kMenuW, .h = row == Menu::kRows - 1 ? kRowH + 2 : kRowH,
             .outside = t.bar, .fill = t.bar, .color = t.text, .border = t.bar, .align = Align::Left, .pad = 4};
    if (row == 0) {
        p.fill = p.border = t.plaque;
        p.color = t.plaqueText;
        char b[24], *e = put(b, menu_.title()), r[16];
        r[0] = 0;
        if (menu_.page == MenuPage::Files) si(r, int64_t(freeKb_) * 1000, 0, "B");
        if (menu_.count() >= Menu::kRows) si(put(si(r, menu_.row + 1, 0, ""), "/"), menu_.count(), 0, "");   // есть пункты за краем
        if (menu_.page == MenuPage::File) fileName(put(e, " "), file_);
        drawPlaque(p, b, r, t.plaqueText);
        return;
    }
    const MenuItem item = menu_.item(row - 1 + menu_.top());
    const bool active = item != MenuItem::None && menu_.line() == row;
    char v[24];
    menuValue(item, v);
    char name[24];
    if (item == MenuItem::AFile) { fileName(name, list_[row - 1]); si(v, list_[row - 1].size, 0, "B"); }
    if (active) { p.fill = p.border = t.focus; p.color = t.focusText; }
    drawPlaque(p, item == MenuItem::AFile ? name : Menu::label(item), v, active ? t.focusText : t.volt);
}

// Действующее значение вместе с постоянной составляющей: корень из среднего квадрата отклонений от нуля вольт.
int64_t App::rmsUv(const Measurement& m) const {
    const int64_t g = recGround_, sq = int64_t(m.meanSqQ8) - (2 * g * m.meanQ16 >> 8) + g * g * 256;
    return int64_t(isqrt(uint64_t(std::max<int64_t>(sq, 0)) << 8)) * recUv_ / 256;
}

// Надписи поверх графика.
void App::layoutText() {
    const Theme& t = theme();
    int n = 0;
    auto add = [&](int x, int y, uint16_t color, Font f = Font::Big) -> char* {
        if (n == kTexts) --n;
        items_[n] = {int16_t(x), int16_t(y), f, color, pool_[n]};
        pool_[n][0] = 0;
        return pool_[n++];
    };
    const char* const name[kMeasureCount] = {tr("Freq", "Част"_ru), tr("Per", "Пер"_ru), tr("Duty", "Зап"_ru), "Vpp", "Rms",
                                             tr("Avg", "Сред"_ru), tr("Max", "Макс"_ru), tr("Min", "Мин"_ru), tr("Rate", "Выб"_ru)};
    const bool narrow = menu_.open();
    constexpr int kW = fontW(Font::Big), kStep = fontH(Font::Big) + 1;
    constexpr int kName = 4 * kW + 4, kValue = 9 * kW;     // подпись и самое длинное значение
    const int right = narrow ? kMenuX - 5 : 306;
    // Сообщение занимает одну или две строки посреди поля. Замеры, которым оно мешает, на это время уступают место.
    const int width = fieldEnd() - kFieldX - 12;
    Font f = Font::Big;
    const char* second = nullptr;
    // Не входит в строку крупным: рядом с меню места меньше половины экрана. Тогда две строки, а мельче, только если и так не вошло.
    for (int at = toast_ ? int(std::strlen(toast_)) : 0; at * fontW(f) > width;) {
        const int most = width / fontW(f), all = int(std::strlen(toast_));
        at = most;
        while (at > 0 && toast_[at] != ' ') --at;
        if (at > 0 && all - at - 1 <= most && at < int(sizeof toastLine_)) {
            std::memcpy(toastLine_, toast_, size_t(at));
            toastLine_[at] = 0;
            second = toast_ + at + 1;
            break;
        }
        if (f == Font::Small) break;                  // одно длинное слово
        f = Font(int(f) - 1);
        at = all;
    }
    const int toastY = kFieldY + 64, toastEnd = toast_ ? toastY + (second ? 2 : 1) * (fontH(f) + 1) : toastY;
    // Замеры внизу, последняя строка у самого края. Всё остальное наверху.
    const int top = kFieldY + 5, low = kFieldY + kWaveH - kStep - 1;
    const int count = std::popcount(uint32_t(set_.measures & ((1u << kMeasureCount) - 1)));
    const int firstY = low - ((narrow ? count : (count + 1) / 2) - 1) * kStep;
    int shown = 0;
    for (int i = 0; i < kMeasureCount; ++i) {
        if (!(set_.measures >> i & 1)) continue;
        const int x = narrow || shown % 2 == 0 ? kFieldX + 6 : 312 - kName - kValue;
        const int y = firstY + (narrow ? shown : shown / 2) * kStep;
        ++shown;
        if (y < toastEnd && y + kStep > toastY) continue;
        // Числа по всей записи могут не сойтись с кривой на экране, их подписи другого цвета.
        const bool whole = wholeShown() && (1 << i & (MVpp | MRms | MAvg | MMax | MMin));
        put(add(x, y, whole ? t.ground : t.muted), name[i]);
        char* v = add(x + kName, y, t.text);
        const bool cyclic = i <= 2;
        // В Peak от выборок остались только крайние значения, среднее по ним приблизительное.
        if ((measStore_ == Store::Peak || (measStore_ == Store::Hd && measQuick_ && !stale_)) && (1 << i & (MRms | MAvg))) v = put(v, "~");
        const bool doubtful = cyclic && meas_.doubtful;
        if (!meas_.valid || (cyclic && !meas_.periodic) || (meas_.noDuty && 1 << i == MDuty)) { put(v, "--"); continue; }
        if (doubtful) items_[n - 1].color = t.bad;
        // И ширина импульса там известна только до точки: импульс 1 мкс в точке 8 мкс выглядит шире.
        if (measStore_ == Store::Peak && !borrowed_ && 1 << i == MDuty) v = put(v, "~");
        const Measurement& m = levels();
        switch (1 << i) {
            case MFreq: v = si(v, int64_t(1'000'000'000'000'000'000ull / meas_.periodPs), -6, "Hz", true); break;
            case MPeriod: v = si(v, int64_t(meas_.periodPs), -12, "s", true); break;
            case MDuty: si(v, meas_.dutyPermille, -1, "%", true); break;
            case MVpp: si(v, int64_t(m.maxQ4 - m.minQ4) * recUv_ / 16, -6, "V", true); break;
            case MRms: si(v, rmsUv(m), -6, "V", true); break;
            case MAvg: si(v, toUv(int(m.meanQ8)), -6, "V", true); break;
            case MMax: si(v, toUv(m.maxQ4 * 16), -6, "V", true); break;
            case MMin: si(v, toUv(m.minQ4 * 16), -6, "V", true); break;
            case MRate: si(v, hal::kCpuHz / last_.basePeriod, 0, "Sa/s"); break;
        }
        if (doubtful) put(v, "?");
    }
    // Вверху слева курсоры, справа сведения о записи. Рядом с меню вместе они не помещаются:
    // остаются курсоры и предупреждения, обычные сведения ждут, пока меню закроют.
    const bool tight = narrow && cursors_;
    if (cursors_) {
        const Font f = tight ? Font::Medium : Font::Big;
        const int64_t ps = int64_t(std::abs(curX_[1] - curX_[0])) * timebaseNs(tb_) * 1000 / kDivX;
        const int64_t uv = int64_t(std::abs(curY_[0] - curY_[1])) * uvPerDiv() / kDivY;
        si(put(add(kFieldX + 6, top, t.cursor, f), "\x05t "), ps, -12, "s", true);
        si(put(add(kFieldX + 6, top + kStep, t.cursor, f), "\x05V "), uv, -6, "V", true);
        if (ps && !narrow) si(put(add(kFieldX + 6 + 10 * kW, top, t.cursor), "1/\x05t "), 1'000'000'000'000'000'000 / ps, -6, "Hz", true);
    }
    const char* const bad = last_.lost ? tr("DATA LOST", "ПОТЕРИ"_ru)
                          : meas_.valid && (levels().min == 0 || levels().max == 255) ? tr("CLIP", "ЗАШКАЛ"_ru) : nullptr;
    // Карта яркости занимает большую часть памяти: отсюда и короткая запись.
    const char* const mode = !set_.info ? nullptr : mapOn_ ? tr("Persist", "Послесв"_ru) : !last_.length || last_.decim() <= 1 ? nullptr
                           : last_.store == Store::Peak ? "Peak" : "HD";
    // Справа строки по смыслу: что не так с записью; что это за запись и можно ли ей верить; чего ждёт триггер (layoutCorner).
    // Каждая поднимается на свободное место, если слева нет 1/Δt курсоров.
    const bool alias = running_ && verdict_ >= Look::Few && !stale_;
    const Font sf = tight ? Font::Small : Font::Big;
    int at = right;                                       // правый край следующей надписи, строка набирается справа налево
    auto place = [&] {
        at -= textW(items_[n - 1].text, sf);
        items_[n - 1].x = int16_t(at);
        at -= fontW(sf);
    };
    if (bad) {
        put(add(0, top, t.bad, sf), bad);
        place();
    }
    const int y1 = top + (bad || cursors_ ? kStep : 0);
    at = right;
    if (alias) {                                          // выборка этой развёртки слишком редкая для сигнала
        put(add(0, y1, t.bad, sf), "ALIAS");
        place();
    }
    const bool frames = set_.info && averaged() > 1 && !(narrow && alias);   // рядом с меню вместе не входят
    if (!tight && (mode || frames)) {                     // вид записи и сколько кадров уже накоплено
        char* e = add(0, y1, t.muted, sf);
        if (mode) e = put(e, mode);
        if (frames) {
            if (mode) e = put(e, " ");
            e = si(put(e, tr("Avg ", "Сред "_ru)), averaged(), 0, "");
            if (averaged() < kAverages[set_.average]) si(put(e, "/"), kAverages[set_.average], 0, "");
        }
        place();
    }
    if (watchShown_ == kBlind && minWidthNs_) {
        char* const s = add(0, kFieldY + 43, t.bad, Font::Medium);
        si(put(s, narrow ? tr("MIN WIDTH ", "МИН. ШИРИНА "_ru) : tr("WIDTH TOO LOW! MIN ", "ШИРИНА МАЛА! МИН. "_ru)), minWidthNs_, -9, "s");
        items_[n - 1].x = int16_t(std::max(kFieldX + 2, kFieldX + (fieldEnd() - kFieldX - textW(s, Font::Medium)) / 2));
    }
    cornerY_ = int16_t(tight ? top + 2 * kStep : y1 + (alias || mode || frames ? kStep : 0));   // рядом с меню две строки заняты курсорами
    if (toast_) {
        for (int line = 0; line < (second ? 2 : 1); ++line) {
            const char* const s = line ? second : second ? toastLine_ : toast_;   // без копии в pool_: сообщение длиннее обычной надписи
            add(kFieldX + std::max(2, (fieldEnd() - kFieldX - textW(s, f)) / 2), toastY + line * (fontH(f) + 1), t.focus, f);
            items_[n - 1].text = s;
        }
    }
    scene_.text = items_;
    scene_.texts = n;
    scene_.corners = 0;
    layoutCorner();
}

// Чего ждёт триггер: только пока он ждёт. Стоят последними, и меняются без остальных надписей.
void App::layoutCorner() {
    cornerDirty_ = false;
    const Theme& t = theme();
    const bool narrow = menu_.open();
    const Font f = narrow && cursors_ ? Font::Small : Font::Big;
    const int right = narrow ? kMenuX - 5 : 306;
    int n = scene_.texts - scene_.corners, at = right;
    const int first = n;
    auto add = [&](int y, uint16_t color) -> char* {
        if (n == kTexts) --n;
        items_[n] = {0, int16_t(y), f, color, pool_[n]};
        pool_[n][0] = 0;
        return pool_[n++];
    };
    auto place = [&] {
        at -= textW(items_[n - 1].text, f);
        items_[n - 1].x = int16_t(at);
        at -= fontW(f);
    };
    // Вместе с WIDTH TOO LOW не встречается: там обещать нечего.
    if (watchVisible(watchShown_)) {
        const bool all = watchShown_ == 100;
        // Импульс не короче выборки хотя бы одной да достанется. Округляем вверх: обещание должно быть честным.
        if (set_.info && capPeriod_) {
            si(put(add(cornerY_, t.muted), all ? "\x08\x09 " : ""), (int64_t(capPeriod_) * 1000 + hal::kCyclesPerUs - 1) / hal::kCyclesPerUs, -9, "s");
            place();
        }
        if (!all) {
            put(si(put(add(cornerY_, t.bad), "\x08\x09 "), watchShown_, 0, ""), "%");   // глаз и доля
            place();
        }
    }
    // Событий нет, а импульсы идут: показываем их ширину, иначе не понять, что не так с условием.
    if (set_.info && watchShown_ >= 0 && !toast_ && pulseNs_ && n < kTexts) {   // глаз вытеснять нельзя
        at = right;
        si(put(add(cornerY_ + fontH(Font::Big) + 1, t.trigger), kTrigIcon[int(set_.type)]), pulseNs_, -9, "s");
        place();
    }
    scene_.texts = n;
    scene_.corners = n - std::min(first, n);
}

}  // namespace dso
