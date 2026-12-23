#include "core/app.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>

#include "core/hal.hpp"

namespace dso {
namespace {
constexpr uint64_t kMs = hal::kCpuHz / 1000;
constexpr int kRollFrom = 17;               // с 100 мс/дел в Auto показываем ленту
constexpr uint64_t kFrame = 40 * kMs;       // люминофор: копим захваты, экран обновляем реже
constexpr uint64_t kFinestZoom = 2048;      // после STOP не меньше 1/32 отсчёта на пиксель
constexpr int kMenuX = 172, kMenuW = 320 - kMenuX, kRowH = 20;
constexpr int kTopH = 17, kBottomY = 222, kBottomH = 18;
constexpr int kZeroCode[2] = {32, 224};     // между ними меряем ход ЦАП: края шкалы АЦП не трогаем
constexpr int kMemX = 130, kMemW = 74;

constexpr bool isPad(Key k) { return k == KeyUp || k == KeyDown || k == KeyLeft || k == KeyRight; }
constexpr bool hasLong(Key k) { return k == KeyOk || k == KeyTrig || k == KeyHalf || k == KeyMenu; }
template <class T> T step(T v, int dir, int count) { return T((int(v) + (dir < 0 ? count - 1 : 1)) % count); }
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
    store_.begin(toSave());
    if (store_.disabled()) toast("Not saved: use Defaults");
    recUv_ = uvPerCode(recGain_);
    view_.clear();
    applyFrontEnd();
    redrawAll();
    startDrawing();
    startAfterDraw_ = true;
}

Saved App::toSave() const {
    return {set_, tb_, range_, mode_, ac_, x10_, groundPx_, runTrigX_, int32_t(levelUv_)};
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

int App::groundCode() const {
    const int64_t uv = int64_t(groundPx_) * uvPerDiv() / kDivY;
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
}

// Коды АЦП от щупа не зависят, меняется только их цена в вольтах. Уровень триггера
// пересчитываем, чтобы он остался на том же месте сигнала.
void App::toggleProbe() {
    const int64_t before = uvPerCode();
    x10_ = !x10_;
    levelUv_ = levelUv_ * uvPerCode() / before;
    recUv_ = uvPerCode(recGain_);
    if (running_) applyFrontEnd();                        // нуль стоит на экране, а код у него другой
    dirty_ |= PProbe | PVolt | PTrigger;
    redrawVolts();                                        // у щупа своя поправка
    settingChanged(false);
}

void App::applyFrontEnd() {
    hal::setZeroLine(cal_.offset, cal_.scale);
    hal::setGain(kRanges[range_].gain);
    hal::setGroundCode(groundCode());
    hal::setAcCoupling(ac_);
}

SamplePlan App::plan() const {
    const bool usual = auto_ == Auto::Off;  // автонастройке хватает обычного захвата
    // В Auto пропускать нечего, поэтому там всегда самая высокая частота выборки.
    const bool waits = usual && mode_ != TrigMode::Auto;
    return planTimebase(auto_ == Auto::Zero ? 11 : tb_,
                        {minPeriod_, packFrom_, usual ? set_.acquire : Acquire::Normal, usual && set_.phosphor,
                         cpu20_ && (!waits || set_.fast20), waits, livePeriod_});
}

void App::restart() {
    const SamplePlan plan = this->plan();
    trigX_ = runTrigX_;
    CaptureConfig c;
    c.period = plan.period;
    c.decim = plan.decim;
    c.store = plan.store;
    c.live = plan.live;
    c.ring = plan.map ? hal::kSmallRing : plan.period == hal::kCpuPeriod ? hal::kCpuRing : hal::kRingSize;
    c.pre = uint32_t((uint64_t(trigX_) * plan.sppQ16) >> 16) + 4;
    c.post = uint32_t((uint64_t(kWaveW - trigX_) * plan.sppQ16) >> 16) + 4;
    c.mode = auto_ != Auto::Off ? TrigMode::Auto : mode_;
    c.roll = mode_ == TrigMode::Auto && tb_ >= kRollFrom && auto_ == Auto::Off;
    c.holdoffCycles = kHoldoffUs[set_.holdoff] * hal::kCyclesPerUs;
    c.trigger.type = set_.type;
    c.trigger.level = uint8_t(levelCode());
    c.trigger.hyst = kNoise[set_.noise];
    c.trigger.cond = set_.cond;
    c.trigger.width = uint32_t(std::max<uint64_t>(1, uint64_t(kWidths[set_.width]) * hal::kCyclesPerUs / 1000 / plan.period));
    // Самый короткий видимый импульс длится одну выборку, поэтому «короче» начинается с двух.
    const bool blind = auto_ == Auto::Off && !c.roll && set_.type >= TrigType::PulseHigh &&
                       set_.cond == WidthCond::Shorter && c.trigger.width < 2;
    minWidthNs_ = blind ? (plan.period * 2000 + hal::kCyclesPerUs - 1) / hal::kCyclesPerUs : 0;
    if (plan.map && !mapOn_) phosphor_.clear();       // раньше здесь лежали отсчёты
    mapOn_ = plan.map;
    if (!mapOn_) mapShown_ = false;
    acq_.start(c);
    showCapture(plan.store == Store::Packed ? plan.period * plan.decim : plan.period,
                uint64_t(plan.store == Store::Raw ? c.ring : storeCapacity(plan.store)) * plan.period * plan.decim);
    fast_ = plan.period < drawSafe_;
    pending_ = startAfterDraw_ = false;
    recLive_ = false;                       // DMA уже пишет поверх прошлой записи
}

// Во время работы: сколько поместится. После STOP: сколько записано на самом деле.
void App::showCapture(uint32_t period, uint64_t cycles) {
    uint64_t us = cycles / hal::kCyclesPerUs, unit = 1;
    while (us / unit >= 100) unit *= 10;                  // двух цифр достаточно
    us = (us + unit / 2) / unit * unit;
    if (period == capPeriod_ && us == capUs_) return;
    capPeriod_ = period;
    capUs_ = us;
    dirty_ |= PTrigger;
}

void App::run() {
    running_ = true;
    stopping_ = false;
    trigX_ = runTrigX_;
    applyFrontEnd();
    pending_ = remeasure_ = true;
    dirty_ |= PState | PMemory;
}

// Останавливаемся на целой записи, чтобы её можно было листать. Если экранная уже затёрта,
// ждём следующую, но недолго: на экране в любом случае останется последний кадр.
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
    if (stopping_ || startAfterDraw_ || mode_ == TrigMode::Single) {
        acq_.stop();
        running_ = stopping_ = pending_ = startAfterDraw_ = false;
        dirty_ |= PState | PMemory;
        return;
    }
    stopping_ = true;
    stopAt_ = hal::now() + windowCycles(tb_) + 300 * kMs;
}

void App::held() {
    acq_.stop();
    running_ = stopping_ = pending_ = startAfterDraw_ = false;
    recLive_ = true;
    if (last_.length) showCapture(last_.basePeriod ? last_.basePeriod : last_.period, uint64_t(last_.length) * last_.period);
    dirty_ |= PState | PMemory;
}

void App::measured() {
    textDirty_ = true;
    redrawVolts();                                        // там среднее
}
void App::redrawVolts() {
    if (menu_.item(menu_.row) == MenuItem::Volts) dirty_ |= PMenu0 << (menu_.row + 1);
}

// Картинка и измерения из записи, пока она цела в буфере.
bool App::measureDue() const {
    return !running_ || stopping_ || auto_ != Auto::Off || textDirty_ || remeasure_ || hal::now() - lastRead_ > 250 * kMs;
}

void App::rebuild() {
    if (recLive_) {
        const uint64_t s = spp();
        const int64_t from = last_.trigQ16 - int64_t(trigX_) * int64_t(s);
        view_.build(last_, s, trigX_);
        if (!measureDue()) { dirty_ |= PMemory; fieldDirty_ = true; return; }   // цифры реже кадров
        meas_ = measure(last_, from >> 16, (from + int64_t(kWaveW * s)) >> 16, nullptr, !running_);
        // По всей записи частота точнее. После STOP важнее то, что выбрали на экране.
        if (running_ || !meas_.periodic) {
            const Measurement all = measure(last_, 0, last_.length);
            meas_.periodic = all.periodic;
            meas_.freqMilliHz = all.freqMilliHz;
            meas_.periodPs = all.periodPs;
            meas_.dutyPermille = all.dutyPermille;
        }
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
    if (const uint32_t ms = kFadeMs[set_.persist]; ms && t - lastFade_ > ms * kMs) {
        lastFade_ = t;
        phosphor_.fade();
    }
    setScale();
    phosphor_.add(last_, {spp(), trigX_}, scene_);
    mapShown_ = true;
}

void App::onRecord() {
    last_ = acq_.record();
    recLive_ = true;
    if (last_.triggered) lastTrig_ = hal::now();
    if (auto_ == Auto::Zero) {
        meas_ = measure(last_, 0, last_.length);
        zeroStep();
        return;
    }
    markRecord();
    dimmed_ = last_.lost != 0;
    if (mapOn_) {
        accumulate();
        const bool keep = stopping_ || (mode_ == TrigMode::Single && last_.triggered);
        if (!keep && !dirty_ && !fieldDirty_ && !textDirty_ && !remeasure_ && hal::now() - lastFrame_ < kFrame) { restart(); return; }
        lastFrame_ = hal::now();
    }
    rebuild();
    if (auto_ != Auto::Off) { autosetStep(); return; }
    startDrawing();
    if (stopping_ || (mode_ == TrigMode::Single && last_.triggered)) held();
    // Быстрый захват не должен страдать от экрана, а люминофор рисуется по самой записи.
    else if (fast_ || scene_.dwell) startAfterDraw_ = true;
    else restart();
}

// Автонастройка. Время перебираем от быстрых развёрток к медленным: так сигнал выше
// половины частоты выборки не притворится низкочастотным.
void App::autosetStep() {
    if (auto_ == Auto::Fast) {
        // Размах смотрим на двух скоростях: сигнал, кратный частоте выборки, выглядит на ней
        // постоянным напряжением, а медленный не успевает показать оба пика на быстрой.
        const Measurement all = measure(last_, 0, last_.length);
        autoLo_ = all.min;
        autoHi_ = all.max;
        auto_ = Auto::Slow;
        tb_ = 11;
    } else if (auto_ == Auto::Slow) {
        const Measurement all = measure(last_, 0, last_.length);
        const int lo = std::min<int>(autoLo_, all.min), hi = std::max<int>(autoHi_, all.max);
        const int g = zeroCode();
        const int64_t uv = int64_t(std::max({1, hi - g, g - lo})) * uvPerCode();
        autoPpUv_ = int64_t(hi - lo) * uvPerCode();
        range_ = 0;
        for (int i = 0; i < kRangeCount; ++i)
            if (uv / uvPerCode(kRanges[i].gain) <= 115 && uv * kDivY / uvPerDiv(i) <= 85) range_ = i;
        auto_ = Auto::Time;
        tb_ = 0;
        applyFrontEnd();
    } else {
        levelUv_ = int64_t((meas_.min + meas_.max) / 2 - zeroCode()) * uvPerCode();
        const uint64_t window = uint64_t(kTimebaseNs[tb_]) * kDivsX;
        // Шум на пологом участке медленного сигнала тоже «периодичен»: сверяем размах.
        const bool full = int64_t(meas_.max - meas_.min) * uvPerCode() * 2 >= autoPpUv_;
        const bool enough = full && meas_.periodic && meas_.freqMilliHz * (window / 100) >= 20'000'000'000ull;
        if (enough) {                                     // на экране не меньше двух периодов
            auto_ = Auto::Off;
        } else if (++tb_ > 14) {
            tb_ = 11;
            auto_ = Auto::Off;
        }
        if (auto_ == Auto::Off) dirty_ |= PBars;
    }
    restart();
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
        if (bad) toast("Remove the signal first");
        else { cal_ = newCal_; saveCal("Zero adjusted", calForce_); }
        recUv_ = uvPerCode(recGain_);
        applyFrontEnd();
    } else {
        zeroProbe();
    }
    restart();
}

void App::saveCal(const char* done, bool force) {
    calDirty_ = false;
    acq_.stop();                                          // запись идёт десятки миллисекунд, поток всё равно порвался бы
    toast(saveCalibration(cal_, force) ? done : !force && calibrationForeign() ? "NOT SAVED: Zero adjust" : "Set, but NOT SAVED");
    if (running_) pending_ = true;
}

// ---------------------------------------------------------------- кнопки

void App::settingChanged(bool viewMoved) {
    if (running_) pending_ = remeasure_ = true;
    mapShown_ = false;
    if (mapOn_ && running_) phosphor_.clear();
    // Старая кривая в новом масштабе времени была бы неправдой. В Auto её тут же сменит новая.
    if (viewMoved && running_ && mode_ != TrigMode::Auto) { view_.clear(); meas_ = {}; }
    fieldDirty_ = textDirty_ = true;
}

// Ленте триггер не нужен. Перезапуск стёр бы её, а на медленных развёртках это минуты записи.
void App::triggerChanged() {
    if (rolling() && !pending_) fieldDirty_ = textDirty_ = true;
    else settingChanged(false);
}

void App::setMode(TrigMode m) {
    mode_ = m;
    dirty_ |= PMode;
    if (m != TrigMode::Auto && tb_ > kSlowestTriggered) {
        tb_ = kSlowestTriggered;
        dirty_ |= PTime;
        view_.clear();                                    // лента снята в другом масштабе времени
        meas_ = {};
        toast("500ms/div at most");
    }
    if (m == TrigMode::Single || !running_) run();
    else settingChanged(false);
}

void App::press(Key k, bool repeat) {
    if (repeat && !isPad(k)) return;
    if (auto_ != Auto::Off) {
        auto_ = Auto::Off;
        applyFrontEnd();
        dirty_ |= PBars;
        settingChanged(false);
    }
    textDirty_ = true;
    if (menu_.open() && (isPad(k) || k == KeyOk || k == KeyMenu)) { menuKey(k); return; }
    switch (k) {
        case KeyMenu: menu_.go(MenuPage::Root); dirty_ |= PMenuAll; fieldDirty_ = true; break;
        case KeyRun: running_ ? stop() : run(); break;
        case KeyTrig: setMode(step(mode_, 1, 3)); break;
        case KeyProbe: toggleProbe(); break;
        case KeyCoupling:
            ac_ = !ac_;
            dirty_ |= PCoupling;
            if (running_) applyFrontEnd();
            settingChanged(false);
            break;
        case KeyHalf:
            if (meas_.valid) levelUv_ = toUv((meas_.min + meas_.max) * 128);
            dirty_ |= PTrigger;
            triggerChanged();
            break;
        case KeyAuto:
            menu_.go(MenuPage::Closed);
            auto_ = Auto::Fast;
            mode_ = TrigMode::Auto;
            set_.type = TrigType::Rise;
            range_ = groundPx_ = 0;
            runTrigX_ = kWaveW / 2;
            tb_ = 8;                                      // 10 млн выборок/с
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
    if (menu_.open() && k == KeyOk) { press(k); return; }
    if (auto_ == Auto::Zero) { auto_ = Auto::Off; applyFrontEnd(); settingChanged(false); }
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
            trigX_ = runTrigX_ = kWaveW / 2;
            dirty_ |= PTrigger | PMemory;
            if (running_) applyFrontEnd(); else rebuild();
            settingChanged(true);
            break;
        case KeyMenu: selfTest(); break;
        default: break;
    }
}

void App::selfTest() {
    acq_.stop();
    recLive_ = false;
    mapOn_ = mapShown_ = false;             // проверка DMA пишет поверх карты яркости
    drawX_ = 320;                           // недорисованный кадр брал данные оттуда же
    hal::selfTest();
    applyFrontEnd();
    redrawAll();
    keys_ = hal::keys();
    longDone_ = true;
    if (running_) pending_ = true;
}

// Крестовина на главном экране.
void App::steer(Key k, bool repeat) {
    const int dir = (k == KeyUp || k == KeyRight) ? 1 : -1;
    const bool vertical = k == KeyUp || k == KeyDown;
    switch (focus_) {
        case Focus::Scale:
            if (vertical) {                               // вверх = чувствительнее
                range_ = std::clamp(range_ + dir, 0, kRangeCount - 1);
                dirty_ |= PVolt;
                if (running_) applyFrontEnd();            // после STOP масштаб только рисуется
                settingChanged(false);
            } else {
                const int old = tb_;
                tb_ = std::clamp(tb_ + dir, 0, mode_ == TrigMode::Auto ? kTimebases - 1 : kSlowestTriggered);
                if (tb_ == old) break;
                if (!running_) {                          // середина экрана остаётся на месте
                    if (!recLive_) { tb_ = old; break; }  // листать нечего
                    const uint64_t s = spp();
                    tb_ = old;                            // дальше целой записи отдалять незачем
                    const bool whole = kWaveW * spp() >= uint64_t(last_.length) << 16;
                    if (s < kFinestZoom || (dir > 0 && whole)) break;
                    tb_ = old + dir;
                    const int64_t off = int64_t(trigX_ - kWaveW / 2) * kTimebaseNs[old] / kTimebaseNs[tb_];
                    trigX_ = clampPan(off + kWaveW / 2);
                    rebuild();
                }
                dirty_ |= PTime | PMemory;
                settingChanged(true);
            }
            break;
        case Focus::Position:
            if (vertical) {
                groundPx_ = std::clamp(groundPx_ + dir * (repeat ? 5 : 1), -95, 95);
                if (running_) applyFrontEnd();
                settingChanged(false);
            } else if (running_) {
                runTrigX_ = std::clamp(runTrigX_ + dir * (repeat ? 10 : 2), 0, kWaveW - 1);
                dirty_ |= PMemory;
                if (rolling()) triggerChanged(); else settingChanged(true);
            } else if (recLive_) {
                trigX_ = clampPan(int64_t(trigX_) + dir * (repeat ? 20 : 2));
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
            }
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
    const uint16_t fresh = stable & ~keys_, gone = keys_ & ~stable;
    keys_ = stable;
    for (int i = 0; i < 12; ++i) {
        const Key k = Key(i + 1);
        if (fresh >> i & 1) {
            pressedAt_ = lastRepeat_ = t;
            longDone_ = false;
            if (!hasLong(k)) press(k);
        } else if (gone >> i & 1) {
            if (hasLong(k) && !longDone_) press(k);       // короткое нажатие видно только при отпускании
            longDone_ = longDone_ || hasLong(k);
        } else if (stable >> i & 1) {
            if (hasLong(k) && !longDone_ && t - pressedAt_ > 600 * kMs) {
                longDone_ = true;
                longPress(k);
                return;
            }
            if (isPad(k) && t - pressedAt_ > 400 * kMs && t - lastRepeat_ > 70 * kMs) {
                lastRepeat_ = t;
                press(k, true);
            }
        }
    }
}

// ---------------------------------------------------------------- меню

void App::menuKey(Key k) {
    const MenuPage was = menu_.page;
    const int row = menu_.row;
    sure_ = confirm_;
    confirm_ = MenuItem::None;                            // любая другая кнопка отменяет вопрос
    if (k == KeyUp || k == KeyDown) {
        menu_.move(k == KeyUp ? -1 : 1);
        dirty_ |= PMenu0 << (row + 1) | PMenu0 << (menu_.row + 1);
        return;
    }
    if (k == KeyMenu) {
        if (was == MenuPage::Root) menu_.go(MenuPage::Closed);
        else menu_.go(MenuPage::Root, int(was) - int(MenuPage::Measure));
    } else {
        menuAction(menu_.item(row), k == KeyOk ? 0 : k == KeyRight ? 1 : -1);
    }
    dirty_ |= menu_.page == was ? PMenu0 << (row + 1) : menu_.open() ? uint32_t(PMenuAll) : 0u;
    fieldDirty_ = true;
}

bool App::confirmErase(MenuItem item) {
    if (sure_ == item) return true;
    confirm_ = item;
    toast("OK again: erase sector");
    return false;
}

void App::menuAction(MenuItem item, int dir) {
    using I = MenuItem;
    const int d = dir ? dir : 1;                          // OK листает вперёд
    if (item >= I::OpenMeasure && item <= I::OpenSystem) {
        if (dir < 0) menu_.go(MenuPage::Closed);
        else menu_.go(MenuPage(int(MenuPage::Measure) + int(item) - int(I::OpenMeasure)));
        return;
    }
    if (item >= I::Freq && item <= I::Rate) {
        const uint16_t bit = uint16_t(1u << (int(item) - int(I::Freq)));
        if (!(set_.measures & bit) && std::popcount(set_.measures) >= kMeasureShown) toast("6 values at most");
        else set_.measures ^= bit;
        return;
    }
    switch (item) {
        case I::Mode: setMode(step(mode_, d, 3)); return;
        case I::Fast20: if (cpu20_) set_.fast20 = !set_.fast20; else toast("Not on this board"); break;
        case I::Type: set_.type = step(set_.type, d, 5); break;
        case I::Condition: set_.cond = step(set_.cond, d, 2); break;
        case I::Width: set_.width = uint8_t(std::clamp(set_.width + d, 0, kWidthCount - 1)); break;
        case I::Noise: set_.noise = step(set_.noise, d, 3); break;
        case I::Holdoff: set_.holdoff = uint8_t(std::clamp(set_.holdoff + d, 0, kHoldoffCount - 1)); break;
        case I::Theme: set_.light = !set_.light; redrawAll(); return;
        case I::Grid: set_.grid = step(set_.grid, d, 3); return;
        case I::Trace: set_.phosphor = !set_.phosphor; settingChanged(false); return;
        case I::Persist: set_.persist = step(set_.persist, d, 3); settingChanged(false); return;
        case I::Acquire: set_.acquire = step(set_.acquire, d, 3); settingChanged(false); return;
        case I::Zero:
            if (dir) return;
            calForce_ = calibrationForeign();
            if (calForce_ && !confirmErase(item)) return;
            menu_.go(MenuPage::Closed);
            run();
            auto_ = Auto::Zero;
            zeroAt_ = 0;
            dacLo_ = 0;
            dacHi_ = 4095;
            newCal_ = cal_;
            hal::setAcCoupling(false);
            zeroProbe();
            return;
        case I::Volts: {                                  // со щупом X10 подстраиваем щуп, без него ступень
            if (!dir) return;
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
            if (dir || (store_.disabled() && !confirmErase(item))) return;
            store_.unlock();
            menu_.go(MenuPage::Closed);
            restore({});
            view_.clear();
            meas_ = {};
            run();
            settingChanged(true);
            redrawAll();
            toast("Defaults set");
            return;
        case I::SelfTest: if (!dir) selfTest(); return;
        default: return;
    }
    dirty_ |= PTrigger;
    triggerChanged();
}

void App::menuValue(MenuItem item, char* out) const {
    using I = MenuItem;
    static constexpr const char* kType[] = {"Rise", "Fall", "Both", "Pulse high", "Pulse low"};
    *out = 0;
    if (item >= I::OpenMeasure && item <= I::OpenSystem) { put(out, "\x06"); return; }
    if (item >= I::Freq && item <= I::Rate) {
        if (set_.measures >> (int(item) - int(I::Freq)) & 1) put(out, "\x07");
        return;
    }
    switch (item) {
        case I::Mode: put(out, mode_ == TrigMode::Auto ? "Auto" : mode_ == TrigMode::Normal ? "Normal" : "Single"); break;
        case I::Fast20: put(out, !cpu20_ ? "N/A" : set_.fast20 ? "On" : "Off"); break;
        case I::Type: put(out, kType[int(set_.type)]); break;
        case I::Condition: put(out, set_.cond == WidthCond::Shorter ? "Shorter" : "Longer"); break;
        case I::Width: si(out, kWidths[set_.width], -9, "s"); break;
        case I::Noise: put(out, set_.noise == 0 ? "Low" : set_.noise == 1 ? "Medium" : "High"); break;
        case I::Holdoff: if (set_.holdoff) si(out, kHoldoffUs[set_.holdoff], -6, "s"); else put(out, "Off"); break;
        case I::Theme: put(out, set_.light ? "Light" : "Dark"); break;
        case I::Grid: put(out, set_.grid == Grid::Full ? "Full" : set_.grid == Grid::Axes ? "Axes" : "Off"); break;
        case I::Trace: put(out, set_.phosphor ? "Phosphor" : "Line"); break;
        case I::Persist: put(out, set_.persist == 0 ? "Short" : set_.persist == 1 ? "Long" : "Hold"); break;
        case I::Acquire: put(out, set_.acquire == Acquire::Normal ? "Normal" : set_.acquire == Acquire::Peak ? "Peak" : "HD"); break;
        case I::Volts: {
            const int v = x10_ ? cal_.probe : cal_.volts[kRanges[range_].gain];
            if (meas_.valid) out = put(si(out, toUv(int(meas_.meanQ8)), -6, "V", true), " ");
            *out++ = v < 0 ? '-' : '+';
            out = put(si(out, std::abs(v) / 10, 0, ""), ".");
            put(si(out, std::abs(v) % 10, 0, ""), "%");
            break;
        }
        case I::Zero: case I::Defaults: case I::SelfTest: put(out, "\x06"); break;
        case I::Version: put(out, "0.2"); break;
        default: break;
    }
}

void App::toast(const char* s) {
    toast_ = s;
    toastUntil_ = hal::now() + 2000 * kMs;
    textDirty_ = fieldDirty_ = true;
}

// Пока ждём событие в Normal и Single, показываем, какую долю времени прибор видит вход.
// Перерисовка сама останавливает быстрый захват, поэтому обновляем редко.
void App::updateWatch(uint64_t t) {
    int now = -1;
    if (running_ && minWidthNs_) {
        now = kBlind;                                     // обещать долю нельзя: не сработает никогда
    } else if (running_ && auto_ == Auto::Off && mode_ != TrigMode::Auto && label_ && *label_ == 'W') {
        now = acq_.watchPercent();
        if (now < 0 && watchShown_ != kBlind) return;
    }
    const bool same = now == watchShown_ || (now >= 0 && watchShown_ >= 0 && now != 100 && watchShown_ != 100 &&
                                             (t - watchAt_ < 2000 * kMs || std::abs(now - watchShown_) < 3));
    if (same) return;
    watchShown_ = now;
    watchAt_ = t;
    textDirty_ = fieldDirty_ = true;
}

// ---------------------------------------------------------------- главный цикл

void App::tick() {
    pollKeys();
    const uint64_t t = hal::now();
    if (t - lastBattery_ > 1000 * kMs || battery_ == -2) {
        lastBattery_ = t;
        const int b = hal::batteryLevel() + (hal::charging() ? 8 : 0);
        if (b != battery_) { battery_ = b; dirty_ |= PBattery; }
    }
    if (toast_ && t > toastUntil_) { toast_ = nullptr; textDirty_ = fieldDirty_ = true; }
    uint16_t color;
    if (const char* l = stateLabel(color); l != label_) { label_ = l; dirty_ |= PState; }
    updateWatch(t);
    // Пишем один раз, когда с пункта ушли, а не на каждое нажатие.
    if (calDirty_ && menu_.item(menu_.row) != MenuItem::Volts) saveCal("Volts saved");
    if (shotAt_ && shotDue(t)) sendShot();
    if (auto_ == Auto::Off && t - offered_ > 100 * kMs) { offered_ = t; store_.offer(toSave()); }

    if (pending_ && running_) {
        pending_ = false;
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
            view_.build(last_, spp(), kWaveW, &acq_);
            if (measureDue()) { meas_ = measure(last_, 0, last_.length, &acq_); remeasure_ = false; measured(); }
            startDrawing();
        } else if (stopping_ && t > stopAt_) {
            stop();
        }
    }

    // При быстрой выборке шина памяти нужна DMA целиком: рисуем только между захватами.
    const auto st = acq_.state();
    const bool busy = running_ && !startAfterDraw_ && fast_ &&
                      (st == Acquisition::State::Search || st == Acquisition::State::Tail);
    if (busy) {
        if (st == Acquisition::State::Tail || auto_ != Auto::Off || !(dirty_ || fieldDirty_ || store_.due())) return;
        acq_.stop();
        startAfterDraw_ = true;
    }
    store_.step();
    if (store_.takeFailure()) toast("Settings NOT SAVED");
    if (!drawStep() && startAfterDraw_ && running_) restart();
}

const char* App::stateLabel(uint16_t& color) const {
    const Theme& t = theme();
    color = t.run;
    if (!running_) { color = t.stop; return "STOP"; }
    if (auto_ != Auto::Off) { color = t.wait; return auto_ == Auto::Zero ? "ZERO" : "SET"; }
    if (mode_ == TrigMode::Auto && tb_ >= kRollFrom) return "ROLL";
    if (mode_ != TrigMode::Single && lastTrig_ && hal::now() - lastTrig_ < windowCycles(tb_) * 2 + 400 * kMs) return "T'D";
    if (mode_ == TrigMode::Auto) return "AUTO";
    color = t.wait;
    return "WAIT";
}

// ---------------------------------------------------------------- экран

int App::fieldEnd() const { return menu_.open() ? kMenuX : 320; }

void App::redrawAll() {
    // Лента пишется и во время заливки: в Peak и HD кольцо проходит за 1,6 мс, поэтому красим полосами.
    const int rows = rolling() ? 8 : 240;
    for (int y = 0; y < 240; y += rows) {
        hal::fill(0, y, 320, rows, theme().bar);
        if (rolling()) acq_.poll();
    }
    dirty_ = PBars | (menu_.open() ? uint32_t(PMenuAll) : 0u);
    fieldDirty_ = textDirty_ = true;
}

// Снимок берём между кадром и новым захватом: запись ещё цела, и на ПК уйдёт то же, что на экране.
// Если кадров нет (ждём событие), через 0,7 с снимаем как есть, но не посреди добора записи.
bool App::shotDue(uint64_t t) const {
    if (drawing()) return false;
    if (!running_ || startAfterDraw_) return true;
    return t - shotAt_ > 700 * kMs && acq_.state() != Acquisition::State::Tail;
}

void App::sendShot() {
    shotAt_ = 0;
    // Передача идёт секунды. За медленной выборкой успеваем следить, быструю проще начать заново.
    // Ленту не бросаем никогда: в ней могут быть минуты записи.
    const bool feed = running_ && !startAfterDraw_ && (rolling() || plan().period >= 1200);
    if (running_ && !feed) {
        acq_.stop();
        startAfterDraw_ = true;
        acq_.resetWatch();
    }
    remote::mirroring = true;
    remote::feed = feed ? &acq_ : nullptr;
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
    t.add("tb_ns", kTimebaseNs[tb_]);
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
    t.add("valid", meas_.valid);
    t.add("freq_mhz", meas_.periodic ? int64_t(meas_.freqMilliHz) : 0);   // миллигерцы
    t.add("duty_permille", meas_.dutyPermille);
    t.add("min_uv", toUv(meas_.minQ4 * 16));
    t.add("max_uv", toUv(meas_.maxQ4 * 16));
}

void App::startDrawing() {
    // Цифры обновляем четыре раза в секунду, иначе последний знак не прочитать.
    const uint64_t t = hal::now();
    if (textDirty_ || t - lastRead_ > 250 * kMs) { lastRead_ = t; textDirty_ = false; layoutText(); }
    Scene& s = scene_;
    s.theme = &theme();
    s.view = &view_;
    const bool live = last_.length && (recLive_ || (running_ && rolling()));
    s.time = {live ? spp() : 0, running_ && rolling() ? kWaveW : trigX_};
    s.map = mapShown_ && !phosphor_.empty() ? &phosphor_ : nullptr;
    s.dwell = set_.phosphor && !s.map && live && s.time.sppQ16 >= kDwellFrom ? &last_ : nullptr;
    s.grid = set_.grid;
    setScale();
    s.levelY = levelY();
    s.trigX = running_ ? (rolling() ? -100 : runTrigX_) : std::clamp(trigX_, -100, kWaveW + 100);
    s.dimmed = dimmed_;
    s.levelActive = focus_ == Focus::Level;
    s.positionActive = focus_ == Focus::Position;
    s.cursors = cursors_;
    for (int i = 0; i < 2; ++i) { s.cursorX[i] = curX_[i]; s.cursorY[i] = curY_[i]; }
    s.cursorActive = focus_ == Focus::Cursor ? cursor_ : -1;
    drawX_ = 0;
    fieldDirty_ = false;
}

void App::drawColumns() {
    const int to = std::min(drawX_ + 8, fieldEnd());
    drawField(scene_, drawX_, to);
    drawX_ = to;
}

// Один небольшой кусок экрана за вызов, чтобы поиск триггера не отставал.
bool App::drawStep() {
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

void App::drawPart(uint32_t part) {
    const Theme& t = theme();
    char b[32], r[16];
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
            si(put(b, "H "), kTimebaseNs[tb_], -9, "s");
            outlined(54, 74, b, t.time, focus_ == Focus::Scale);
            break;
        case PMemory: drawMemory(); break;
        case PVolt:
            si(put(b, "V "), uvPerDiv(), -6, "V");
            outlined(206, 74, b, t.volt, focus_ == Focus::Scale);
            break;
        case PBattery: drawBattery(); break;
        case PMode:
            solid(0, 60, mode_ == TrigMode::Auto ? "AUTO" : mode_ == TrigMode::Normal ? "NORMAL" : "SINGLE", false);
            break;
        case PProbe: solid(62, 36, x10_ ? "X10" : "X1", false); break;
        case PCoupling: solid(100, 28, ac_ ? "AC" : "DC", false); break;
        case PTrigger: {
            static constexpr const char* kIcon[] = {"\x01 ", "\x02 ", "\x01\x02 ", "\x03 ", "\x04 "};
            si(put(b, kIcon[int(set_.type)]), levelUv_, -6, "V");
            const bool pulse = set_.type >= TrigType::PulseHigh;
            if (pulse) si(put(r, set_.cond == WidthCond::Shorter ? "<" : ">"), kWidths[set_.width], -9, "s");
            // Импульсному триггеру нужна ещё и ширина, поэтому подпись захвата рядом с ним короче.
            constexpr int kX = 130;
            const int w = pulse ? 114 : 84;
            const bool on = focus_ == Focus::Level;
            const uint16_t fill = on ? t.focus : t.plaque, color = on ? t.focusText : t.plaqueText;
            drawPlaque({.x = kX, .y = kBottomY, .w = w, .h = kBottomH, .outside = t.bar, .fill = fill, .color = color,
                        .border = fill, .font = pulse ? Font::Small : Font::Big,
                        .align = pulse ? Align::Left : Align::Center}, b, pulse ? r : nullptr, color);
            char* e = b;
            *e = 0;
            if (capPeriod_) {
                e = put(si(e, hal::kCpuHz / capPeriod_, 0, pulse ? "" : "Sa/s"), " ");
                si(e, int64_t(capUs_), -6, "s");
            }
            const int x = kX + w;                          // без зазора: в нём остался бы след старой подписи
            drawPlaque({.x = x, .y = kBottomY, .w = 320 - x, .h = kBottomH, .outside = t.bar, .fill = t.bar,
                        .color = t.muted, .border = t.bar, .font = Font::Small}, b);
            break;
        }
        default: drawMenuRow(std::countr_zero(part) - std::countr_zero(uint32_t(PMenu0))); break;
    }
}

// Полоска памяти: линия = вся запись, толстая часть = то, что на экране, штрих = триггер.
void App::drawMemory() {
    const Theme& t = theme();
    const uint16_t frame = focus_ == Focus::Position ? t.focus : t.frame;
    constexpr int kSpan = kMemW - 12;
    int a = 0, b = kSpan, trig = -1;
    if (last_.length && (running_ || recLive_) && !(running_ && rolling())) {
        const int64_t len = int64_t(last_.length) << 16, s = int64_t(spp());
        const int64_t from = last_.trigQ16 - int64_t(running_ ? runTrigX_ : trigX_) * s;
        a = int(std::clamp<int64_t>(from * kSpan / len, 0, kSpan - 2));
        b = int(std::clamp<int64_t>((from + kWaveW * s) * kSpan / len, a + 2, kSpan));
        trig = int(std::clamp<int64_t>(last_.trigQ16 * kSpan / len, 0, kSpan - 1));
    }
    for (int i = 0; i < kMemW; ++i) {
        uint16_t c[kTopH];
        const bool edge = i == 0 || i == kMemW - 1;
        for (int r = 0; r < kTopH; ++r)
            c[r] = edge ? (r > 1 && r < kTopH - 2 ? frame : t.bar) : (r == 0 || r == kTopH - 1) ? frame : t.bar;
        const int x = i - 6;
        if (x >= 0 && x < kSpan) {
            c[8] = t.muted;
            if (x >= a && x < b) for (int r = 6; r <= 10; ++r) c[r] = t.trace;
            if (x == trig) for (int r = 3; r <= 13; ++r) c[r] = t.trigger;
        }
        hal::blit(kMemX + i, 0, 1, kTopH, c);
    }
}

void App::drawBattery() {
    const Theme& t = theme();
    const bool charge = battery_ >= 7;
    const int level = charge ? battery_ - 8 : battery_;
    const uint16_t color = level < 0 ? t.muted : level <= 1 && !charge ? t.bad : t.text;
    for (int i = 0; i < 36; ++i) {
        uint16_t c[kTopH];
        std::fill(c, c + kTopH, t.bar);
        const int x = i - 3;                              // корпус 28×13, носик 2×5
        if (x >= 0 && x < 28) {
            for (int r = 2; r < 15; ++r) if (x == 0 || x == 27 || r == 2 || r == 14) c[r] = color;
            const int cell = (x - 2) / 6;
            if (x >= 2 && x < 26 && (x - 2) % 6 < 5 && cell < level)
                for (int r = 4; r < 13; ++r) c[r] = charge ? t.time : color;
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
             .outside = t.bar, .fill = t.bar, .color = t.text, .border = t.bar, .font = Font::Small, .align = Align::Left};
    if (row == 0) {
        p.fill = p.border = t.plaque;
        p.color = t.plaqueText;
        p.font = Font::Big;
        drawPlaque(p, menu_.title());
        return;
    }
    const MenuItem item = menu_.item(row - 1);
    const bool active = item != MenuItem::None && menu_.row == row - 1;
    char v[24];
    menuValue(item, v);
    if (active) { p.fill = p.border = t.focus; p.color = t.focusText; }
    drawPlaque(p, Menu::label(item), v, active ? t.focusText : t.volt);
}

// Надписи поверх графика.
void App::layoutText() {
    const Theme& t = theme();
    int n = 0;
    auto add = [&](int x, int y, uint16_t color, Font f = Font::Small) -> char* {
        if (n == kTexts) --n;
        items_[n] = {int16_t(x), int16_t(y), f, color, pool_[n]};
        pool_[n][0] = 0;
        return pool_[n++];
    };
    static constexpr const char* kName[kMeasureCount] = {"Freq", "Per", "Duty", "Vpp", "Rms", "Avg", "Max", "Min", "Rate"};
    const bool narrow = menu_.open();
    int shown = 0;
    for (int i = 0; i < kMeasureCount; ++i) {
        if (!(set_.measures >> i & 1)) continue;
        const int x = narrow || shown % 2 == 0 ? kFieldX + 6 : 212;
        const int y = kFieldY + 5 + (narrow ? shown : shown / 2) * 15;
        ++shown;
        put(add(x, y, t.muted), kName[i]);
        char* v = add(x + 35, y, t.text);
        const bool cyclic = i <= 2;
        // В Peak от выборок остались только крайние значения, среднее по ним приблизительное.
        if (last_.store == Store::Peak && (1 << i & (MRms | MAvg))) v = put(v, "~");
        if (!meas_.valid || (cyclic && !meas_.periodic)) { put(v, "--"); continue; }
        const int g = recGround_;
        switch (1 << i) {
            case MFreq: si(v, int64_t(1'000'000'000'000'000'000ull / meas_.periodPs), -6, "Hz", true); break;
            case MPeriod: si(v, int64_t(meas_.periodPs), -12, "s", true); break;
            case MDuty: si(v, meas_.dutyPermille, -1, "%", true); break;
            case MVpp: si(v, int64_t(meas_.maxQ4 - meas_.minQ4) * recUv_ / 16, -6, "V", true); break;
            case MRms: {
                const int64_t sq = int64_t(meas_.meanSqQ8) - 2 * int64_t(g) * meas_.meanQ8 + int64_t(g) * g * 256;
                si(v, int64_t(isqrt(uint64_t(std::max<int64_t>(sq, 0)) << 8)) * recUv_ / 256, -6, "V", true);
                break;
            }
            case MAvg: si(v, toUv(int(meas_.meanQ8)), -6, "V", true); break;
            case MMax: si(v, toUv(meas_.maxQ4 * 16), -6, "V", true); break;
            case MMin: si(v, toUv(meas_.minQ4 * 16), -6, "V", true); break;
            case MRate: si(v, hal::kCpuHz / last_.basePeriod, 0, "Sa/s"); break;
        }
    }
    const int low = kFieldY + kWaveH - 18;
    if (cursors_) {
        const int64_t ps = int64_t(std::abs(curX_[1] - curX_[0])) * kTimebaseNs[tb_] * 1000 / kDivX;
        const int64_t uv = int64_t(std::abs(curY_[0] - curY_[1])) * uvPerDiv() / kDivY;
        si(put(add(kFieldX + 6, low - 15, t.cursor), "\x05t "), ps, -12, "s", true);
        si(put(add(kFieldX + 6, low, t.cursor), "\x05V "), uv, -6, "V", true);
        if (ps && !narrow) si(put(add(kFieldX + 90, low - 15, t.cursor), "1/\x05t "), 1'000'000'000'000'000'000 / ps, -6, "Hz", true);
    }
    if (last_.lost) put(add(narrow ? kFieldX + 90 : 248, low, t.bad), "DATA LOST");
    else if (meas_.valid && (meas_.min == 0 || meas_.max == 255)) put(add(narrow ? kFieldX + 118 : 276, low, t.bad), "CLIP");
    else if (last_.length && last_.decim() > 1) {
        char* p = put(add(narrow ? kFieldX + 90 : 206, low, t.muted), last_.store == Store::Peak ? "Peak " : "HD ");
        si(p, hal::kCpuHz / last_.basePeriod, 0, "Sa/s");
    }
    if (watchShown_ == kBlind && minWidthNs_) {
        char* const s = add(0, kFieldY + 148, t.bad, Font::Big);
        si(put(s, narrow ? "MIN WIDTH " : "WIDTH TOO LOW! MIN "), minWidthNs_, -9, "s");
        items_[n - 1].x = int16_t(std::max(kFieldX + 2, kFieldX + (fieldEnd() - kFieldX - textW(s, Font::Big)) / 2));
    }
    if (watchShown_ >= 0) {
        const bool all = watchShown_ == 100;
        char* const s = add(0, kFieldY + 148, all ? t.run : t.bad, Font::Big);
        put(si(put(s, all ? "WATCHING " : narrow ? "MISS! SEES " : "CAN MISS! WATCHING "), watchShown_, 0, ""), "%");
        // Цена непрерывного поиска: частота выборки может быть ниже обычной для этой развёртки.
        if (all && !narrow) si(put(s + 13, ", "), hal::kCpuHz / plan().period, 0, "Sa/s");
        items_[n - 1].x = int16_t(std::max(kFieldX + 2, kFieldX + (fieldEnd() - kFieldX - textW(s, Font::Big)) / 2));
    }
    if (toast_) {
        const int w = textW(toast_, Font::Small);
        put(add(std::max(kFieldX + 2, (fieldEnd() - w) / 2), kFieldY + 130, t.focus), toast_);
    }
    scene_.text = items_;
    scene_.texts = n;
}

}  // namespace dso
