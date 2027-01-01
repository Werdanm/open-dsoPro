// Прибор целиком: кнопки, настройки, захват, экран. Одинаков на плате и в симуляторе.
#pragma once
#include <cstdint>

#include "core/acquisition.hpp"
#include "core/average.hpp"
#include "core/battery.hpp"
#include "core/calibration.hpp"
#include "core/capture_file.hpp"
#include "core/files.hpp"
#include "core/lang.hpp"
#include "core/kept.hpp"
#include "core/menu.hpp"
#include "core/reference.hpp"
#include "core/remote.hpp"
#include "core/settings_store.hpp"
#include "core/view.hpp"

namespace dso {

// Коды кнопок стока; раскладка 4×3 и надписи сверены с фотографией корпуса.
enum Key : uint8_t {
    KeyCoupling = 1, KeyUp = 2, KeyMenu = 3, KeyRun = 4,
    KeyLeft = 5, KeyOk = 6, KeyRight = 7, KeyAuto = 8,
    KeyProbe = 9, KeyDown = 10, KeyTrig = 11, KeyHalf = 12
};

enum class Focus : uint8_t { Scale, Position, Level, Cursor };

class App {
public:
    // minPeriod: самая быстрая выборка, которую DMA проходит без потерь (измеряется при старте).
    // drawSafe: с этого периода DMA не теряет отсчёты, даже пока рисуется экран.
    void begin(uint32_t minPeriod, uint32_t scanCost, uint32_t drawSafe, bool cpu20 = false, uint32_t livePeriod = 0);
    void tick();
    void press(Key k, bool repeat = false);
    void longPress(Key k);

    // Читаем флеш долго: быстрый захват остановить (потом начнётся заново), медленный обслуживать на ходу.
    Acquisition* keepFeeding();
    Acquisition* capturing() { return running_ && !startAfterDraw_ ? &acq_ : nullptr; }   // идёт сейчас, его надо обслуживать
    bool viewing() const { return viewing_; }
    bool picture() const { return picture_; }
    uint32_t selected() const { return menu_.page == MenuPage::Files && menu_.files ? list_[menu_.row].key : 0; }
    const char* message() const { return toast_; }
    uint32_t capacity() const { return capPoints_; }      // точек в записи, число внизу
    const Popup* popup() const { return scene_.popup; }
    void menuValue(MenuItem item, char* out) const;       // что написано справа от пункта
    const char* removeFile(uint32_t key, const uint32_t* crc = nullptr);   // nullptr = удалён, иначе почему нет: roll, missing, changed, flash
    const char* resetSettings();            // Defaults по команде с ПК; nullptr = сброшены, foreign = в секторе чужое, не тронуто
    // Калибровка с ПК. Прибор только меряет и хранит поправки, считает их ПК. Отказ: слово для ответа, nullptr = сделано.
    void watchVolts(int gain);              // мерить постоянное напряжение на этой ступени, пока ПК спрашивает
    void endVolts() { if (auto_ == Auto::Volts) cancelAuto(); }
    const char* writeVolts(const int32_t (&v)[6]);        // пять ступеней и щуп, 0,1%
    const char* adjustZero();               // как Zero adjust в меню; чем кончилось, скажет reportCalibration
    void reportCalibration(remote::Text& t);
    void requestShot() { shotAt_ = hal::now() | 1; }   // снимок экрана для ПК
    void report(remote::Text& t) const;     // состояние словами «имя=число»
    bool reportScreen(remote::Text& t) const;             // всё, кроме кривой и надписей, для рисования на ПК; false: экран так не описать

    const Acquisition& acquisition() const { return acq_; }
    const Measurement& measurement() const { return meas_; }
    const Record& shown() const { return last_; }
    const Settings& settings() const { return set_; }
    const Menu& menu() const { return menu_; }
    bool running() const { return running_; }
    bool x10() const { return x10_; }
    bool fieldDone() const { return drawX_ >= fieldEnd(); }   // последний начатый кадр дорисован
    bool showsPicture() const { return picture_; }
    bool stateIsCal() const { return auto_ == Auto::Volts; }
    bool inMemory() const { return recLive_; }
    bool drawing() const { return dirty_ || fieldDirty_ || drawX_ < fieldEnd(); }
    const View& view() const { return view_; }
    TrigMode mode() const { return mode_; }
    const Scene& scene() const { return scene_; }
    const Phosphor& phosphor() const { return phosphor_; }
    Focus focus() const { return focus_; }
    int timebase() const { return tb_; }
    int range() const { return range_; }
    int trigX() const { return trigX_; }
    int zeroTrim(int gain) const { return cal_.trim[gain]; }
    const Calibration& calibration() const { return cal_; }
    int64_t toUv(int codeQ8) const {        // напряжение на щупе
        return (int64_t(codeQ8) - recGround_ * 256) * recUv_ / 256;
    }
    int64_t levelUv() const { return levelUv_; }
    int averaged() const { return avgShown_ ? average_.frames() : 0; }   // кадров в кривой на экране
    const Reference& reference() const { return ref_; }
    int battery() const { return battery_; }
    bool charging() const { return charging_; }
    int watchShown() const { return watchShown_; }
    static constexpr int kBlind = -2;       // вместо доли: импульсный триггер сработать не может

private:
    enum class Auto : uint8_t { Off, Fast, Slow, Time, Zero, Volts };
    enum class ZeroEnd : uint8_t { None, Done, Signal, NotSaved, Canceled };
    enum Part : uint32_t {
        PState = 1, PTime = 2, PMemory = 4, PVolt = 8, PBattery = 16,
        PMode = 32, PProbe = 64, PCoupling = 128, PTrigger = 256,
        PMenu0 = 512, PBars = 511, PMenuAll = 0x3FF << 9
    };

    void restart(bool shown = true);        // shown: запись в памяти сейчас и на экране
    void run();
    void stop();
    void held();                            // запись остановлена и лежит в буфере
    void keepShown();                       // запись сейчас затрётся: спрятать видимое окно
    bool bringBack();                       // STOP: вернуть его; false: возвращать нечего
    void applyFrontEnd();
    void pollKeys();
    void onRecord();
    void accumulate();
    bool averaging() const;
    int hysteresis() const;
    bool addToAverage();                    // false: кадр без триггера или с потерями пропущен
    void setScale();
    SamplePlan plan() const;
    SamplePlan plan(int tb) const;          // то же на другой развёртке
    void lookFaster();                      // нет ли на входе сигнала быстрее, чем выборка этой развёртки
    void hideDoubtful();                    // у предела счёта частота сомнительна, а заполнение неверно
    void trueFrequency();                   // и тогда частоту берём оттуда
    void acquireHint();
    void dropHint();
    void afterglowHint();
    bool tape() const;                      // на этой развёртке сигнал идёт лентой
    bool measureDue() const;
    void measureShown(uint64_t s, int64_t from, Acquisition* feed, bool part = false);   // part: от записи осталось только окно
    void measureLate();
    void autosetStep();
    bool autosetRange();
    void zeroStep();
    void startZero();
    void zeroProbe();                       // выставить ЦАП или ступень для следующего замера
    void measured();                        // цифры обновились
    bool saveCal(const char* done, bool force = false);
    bool confirm(MenuItem item, const char* question);   // true со второго нажатия подряд
    void redrawVolts();
    Saved toSave() const;
    // Файлы. Просмотр подменяет масштаб экрана, свой возвращается при RUN.
    void askSave();
    bool haveRecord() const { return recLive_ && last_.length; }
    const char* noRecord() const { return mode_ == TrigMode::Normal ? tr("No record: use Single", "Нет записи: Single"_ru) : tr("No record yet", "Записи ещё нет"_ru); }
    void endSave(bool cancel);
    void save();
    FileWriter::Error saveRaw(uint32_t number);
    FileWriter::Error savePng(uint32_t number);
    void drawRows(int y0, int y1);
    void openFiles(uint32_t near);
    void fileKeys(Key k);
    void openFile(uint32_t key);
    void leaveFile();
    void closePicture();
    void note(const char* a, uint32_t number, const char* b);
    void restore(const Saved& s);
    bool settingsWritten(uint64_t t);       // можно начинать ожидание события
    void rebuild();
    void settingChanged(bool viewMoved);
    void setMode(TrigMode m);
    void selfTest();
    int clampPan(int64_t x) const;
    enum class Pop : uint8_t { None, Time, Volt, Level, Type, Mode, Probe, Coupling, Curve, Trace, Width, Noise, Holdoff, Reference, Acquire, Fade, Pretrigger, Fast20, Lend, ReleaseTrig, ReleaseHalf, ReleaseAuto, ReleaseProbe };
    static constexpr bool isHint(Pop p) { return p >= Pop::Lend; }
    // Число с единицей или значок триггера понятны без названия. Словам вроде Off или Normal на плашке оно нужно.
    static constexpr bool obvious(Pop p) { return p == Pop::Time || p == Pop::Volt || p == Pop::Level || p == Pop::Type || p == Pop::Probe || p == Pop::Width || isHint(p); }
    void steer(Key k, bool repeat);
    Focus active() const { return padLent() ? heldFocus() : focus_; }   // чем крестовина управляет сейчас
    Focus heldFocus() const { return heldKey_ == KeyTrig ? Focus::Level : heldKey_ == KeyHalf ? Focus::Position : heldKey_ == KeyAuto ? Focus::Scale : focus_; }
    // Крестовина и без кнопки делала бы то же самое: тогда с кнопкой она крутит тонкие настройки этого режима, а положение шагает по клеткам.
    bool fine() const { return padLent() && focus_ == heldFocus(); }
    void steerFine(Key k, bool repeat);
    void steerTopic(Key k, bool repeat);
    void steerWidth(int dir, bool repeat);
    int triggerX() const;                   // столбец точки срабатывания; за полем, если её не видно
    // Стрелки сейчас крутят ширину импульса: на экране стоит её граница.
    bool widthLent() const {
        return set_.type >= TrigType::PulseHigh && !menu_.open() &&
               (heldKey_ == KeyTrig ? fine() : heldKey_ == KeyMenu && heldShown_ && topic() == Topic::Trigger);
    }
    // Что меняли последним: это уточняют стрелки с зажатой MENU. Масштаб, ноль, уровень и курсоры тему не меняют,
    // иначе она терялась бы почти сразу.
    enum class Topic : uint8_t { Trace, Trigger, Mode, Acquire };
    Topic topic() const { return topic_ == Topic::Mode && mode_ == TrigMode::Auto ? Topic::Trigger : topic_; }   // в Auto ждать нечего
    void remember(Topic t) { if (!(heldKey_ == KeyMenu && heldShown_)) topic_ = t; }   // сама MENU тему держит
    bool padLent() const { return heldKey_ && heldShown_; }
    void lendPad();                         // крестовина переходит к зажатой кнопке
    void releaseHeld();
    void letGo();                           // кнопку отпустили: сделать, что она должна
    void hint(Pop p);                       // плашка до отпускания или другой кнопки
    void defaults();                        // все настройки в исходное, калибровка остаётся
    void cancelAuto();                      // прервать AUTO или подстройку нуля
    void forgetKeys();                      // нажатое до этой минуты не считается
    int inputGroundPx() const { return auto_ == Auto::Fast || auto_ == Auto::Slow ? 0 : groundPx_; }   // какой сдвиг нуля нужен на входе
    void menuKey(Key k);
    void menuAction(MenuItem item, int dir);
    void toast(const char* s);
    void popup(Pop p);
    void closePopup();
    void layoutPopup();
    void updateState(uint64_t t);
    void updateWatch(uint64_t t);

    void startDrawing();
    bool drawStep();
    bool drawNext();
    void drawColumns();
    void drawMemory();
    enum class Bar : uint8_t { Time, Volt, Trigger, Points, Rate };
    void barText(Bar what, char* out) const;    // что написано на плашке
    static constexpr int kMemSpan = 62;     // длина полоски памяти
    bool memorySpan(int& from, int& to, int& trig) const;   // что на ней отмечено; false: нечего
    void drawBattery();
    void measureBattery();
    void pollCharger(uint64_t t);
    void redrawAll();
    bool shotDue(uint64_t t) const;
    // 20 мс/дел и медленнее (кроме Peak и HD): захват успеваем обслуживать и во время долгой передачи или чтения флеш.
    bool slowSampling() const { return plan().period >= 1200; }
    void sendShot();
    int fieldEnd() const;
    const Theme& theme() const { return set_.light ? kLight : kDark; }
    void drawPart(uint32_t part);
    void drawMenuRow(int row);
    CaptureConfig captureConfig(const SamplePlan& plan) const;
    void showPlan(const SamplePlan& plan, const CaptureConfig& c);
    void showCapture(uint32_t adcPeriod, uint32_t period, uint32_t points);
    void layoutText();
    void layoutCorner();
    const char* stateLabel(uint16_t& color) const;

    uint64_t spp() const { return last_.period ? (windowCycles(tb_) << 16) / kWaveW / last_.period : 65536; }
    void triggerChanged();
    bool rolling() const { return acq_.state() == Acquisition::State::Roll; }
    int groundCode() const;
    int zeroCode() const { return groundCode() + cal_.trim[kRanges[range_].gain]; }
    int levelCode() const;
    int32_t uvPerCode(int gain) const {
        const int64_t v = int64_t((x10_ ? kUvPerCodeX10 : kUvPerCode)[gain]) * (1000 + cal_.volts[gain]) / 1000;
        return int32_t(x10_ ? v * (1000 + cal_.probe) / 1000 : v);
    }
    int32_t uvPerCode() const { return uvPerCode(kRanges[range_].gain); }
    int32_t uvPerDiv(int range) const { return x10_ ? kRanges[range].uvPerDivX10 : kRanges[range].uvPerDiv; }
    int32_t uvPerDiv() const { return uvPerDiv(range_); }
    void markRecord();                      // запомнить масштаб снятой записи
    void toggleProbe();
    int levelY() const;

    Acquisition acq_;
    View view_;
    Phosphor phosphor_;
    bool mapOn_ = false;                    // яркость копится в карте
    Curve mapCurve_ = Curve::Splines;       // каким видом линии она накоплена
    bool mapShown_ = false;                 // карта соответствует экрану
    Average average_;
    int avgTb_ = 0, avgTrigX_ = 0;          // при каких развёртке и сдвиге накоплено
    uint64_t lastAvg_ = 0;
    bool avgShown_ = false;
    int viewTb_ = 0, viewTrigX_ = 0;        // то же для view_
    Reference ref_;
    Kept kept_;                             // прошлое событие в Normal, пока ждём следующее
    int keptTb_ = 0, keptGain_ = 0, keptGround_ = 128;   // и как оно снято
    Measurement keptQuick_;                 // quick_ того же времени: пока ждём, на входе может появиться другой сигнал
    bool keptSaved_ = false;                // оно уже есть в файле
    uint32_t keptUs_ = 0;                   // сколько заняло последнее копирование
    Measurement meas_;                      // по экрану: по ней живут уровень, гистерезис и автонастройка
    Measurement whole_;                     // размах и среднее той же записи целиком, для показа с Area: Record
    bool wholeOk_ = false;                  // whole_ относится к тому же захвату, что и meas_
    bool wholeShown() const { return set_.whole && wholeOk_ && meas_.valid; }
    const Measurement& levels() const { return wholeShown() ? whole_ : meas_; }
    int64_t rmsUv(const Measurement& m) const;
    Record last_;
    Settings set_;
    Menu menu_;

    uint32_t minPeriod_ = 12, packFrom_ = 48, drawSafe_ = 120;
    int tb_ = 11, range_ = 3;               // 1 мс/дел, 1 В/дел
    int64_t levelUv_ = 0;                   // на щупе
    int groundPx_ = 0;                      // сдвиг нуля вверх от середины экрана
    int hwGroundPx_ = 0;                    // и тот, что выставлен на входе: ленту двигаем только на экране
    int trigX_ = kWaveW / 2, runTrigX_ = kWaveW / 2;
    TrigMode mode_ = TrigMode::Auto;
    bool ac_ = false, x10_ = false;
    FileInfo list_[Menu::kRows - 1];        // видимая часть списка файлов
    FileInfo file_;                         // выбранный
    uint32_t freeKb_ = 0;
    Menu under_;                            // меню, которое закрыл вопрос о сохранении
    uint8_t saveWhat_ = 0;                  // 1 = PNG, 2 = запись, ждём остановки захвата
    bool askTold_ = false;                  // захват остановлен, есть ли что сохранять, уже показали
    bool resume_ = false;                   // после сохранения продолжить захват
    bool recSaved_ = false;                 // запись в памяти уже есть в файле
    bool picture_ = false;                  // на экране открытый PNG
    bool viewing_ = false;                  // в памяти запись из файла
    int32_t fileUv_ = 0;                    // цена кода и щуп, как они записаны в файле
    bool fileX10_ = false;
    Saved before_;                          // настройки до её открытия, а во время AUTO до его начала: вместе их не бывает
    char note_[40] = {};
    SettingsStore store_;
    uint64_t offered_ = 0;
    bool touched_ = false;                  // нажимали кнопки: настройки могли измениться
    uint64_t flushFrom_ = 0;                // с каких пор дописываем настройки перед ожиданием
    Calibration cal_;
    bool calDirty_ = false;                 // вольты подстроены, но ещё не записаны
    bool calForce_ = false;                 // пользователь разрешил стереть незнакомый сектор
    MenuItem confirm_ = MenuItem::None, sure_ = MenuItem::None;   // ждём второго нажатия; оно пришло

    // Масштаб, с которым снята показанная запись.
    int32_t recUv_ = kUvPerCode[2];
    int recGain_ = 2;
    int recGround_ = 128;
    bool recLive_ = false;
    bool dimmed_ = false;                   // в записи потеряны отсчёты

    Focus focus_ = Focus::Scale;
    static constexpr int kCurX[2] = {90, 210}, kCurY[2] = {60, 140};
    int curX_[2] = {kCurX[0], kCurX[1]}, curY_[2] = {kCurY[0], kCurY[1]}, cursor_ = 0;
    bool cursors_ = false;

    bool running_ = true, stopping_ = false;
    bool pending_ = false;                  // настройки сменились, перезапустить захват
    bool fast_ = false;                     // при рисовании DMA может терять отсчёты
    bool startAfterDraw_ = false;
    int drawX_ = 320;
    int end_ = 320;                         // до какого столбца рассчитан этот кадр
    Painted painted_;                       // где на экране луч
    uint32_t still_ = 0, shownStill_ = 0;   // отпечаток остального: у этого кадра и на экране, 0 = поле затёрто или не дорисовано
    Box shownBox_;                          // место надписей угла на экране
    uint32_t shownCorner_ = 0;              // и их отпечаток, 0 = не дорисованы
    bool cornerDirty_ = false;
    int16_t cornerY_ = 0;                   // первая свободная строка справа вверху
    bool onlyBeam_ = false;                 // в этом кадре выводим только строки луча
    void wipeField() { still_ = shownStill_ = 0; }   // что-то нарисовано поверх поля
    bool fieldDirty_ = false, textDirty_ = true;
    bool remeasure_ = true;                 // измерения сняты в прежнем масштабе
    bool lateText_ = false;                 // кадр на экране новее цифр
    bool afterSilence_ = false;             // событие после тишины: сначала кривая, а измеренные цифры выведем позже
    Store measStore_ = Store::Raw;          // по какой записи сняты измерения: last_ к выводу цифр может быть уже другой
    bool measQuick_ = false;                // и была ли у неё быстрая проверка
    uint32_t dirty_ = PBars;
    const char* label_ = "";
    uint64_t lastKeys_ = 0, lastRoll_ = 0, lastRead_ = 0, lastTrig_ = 0, toastUntil_ = 0, stopAt_ = 0, lastFrame_ = 0, lastFade_ = 0, lastBattery_ = 0, plugPoll_ = 0, pressedAt_ = 0, lastRepeat_ = 0;
    uint16_t keys_ = 0;
    bool longDone_ = false;
    // TRIG, 50%, AUTO, X1/X10 или MENU, пока зажаты: стрелки крутят своё, а короткое и долгое действия ждут отпускания.
    // Порядок и размер полей подобраны без пустот: память почти вся занята.
    uint8_t heldKey_ = 0;
    uint32_t heldAt_ = 0;                   // младшие биты hal::now(): до переполнения 35 с, хватит и долгого
    bool heldShown_ = false;                // крестовина уже перешла к ней, на экране подсвечено
    bool heldUsed_ = false;                 // стрелку нажимали: отпускание ничего не сделает
    bool heldLong_ = false;                 // держали достаточно для долгого
    bool padStale_ = false;                 // кнопку отпустили раньше стрелки: та молчит до нового нажатия
    int battery_ = kNoBattery;              // проценты
    int batteryQ4_ = 0;                     // средний код АЦП × 16, 0 = ещё не меряли
    bool batteryOld_ = false;               // давно не меряли: число на экране серое
    bool charging_ = false;
    uint8_t plugTicks_ = 0;                 // сколько опросов подряд разъём говорит другое
    Pop pop_ = Pop::None;                   // о чём окно; само значение берём при рисовании
    uint64_t popUntil_ = 0;
    Popup popup_;
    const char* toast_ = nullptr;
    char toastLine_[40] = {};                // первая строка сообщения, если строк две
    int watchShown_ = -1;                   // доля времени наблюдения, -1 = не ждём, или kBlind
    // Когда прибор видит всё, глаз серый и стоит в обычных сведениях: без них его нет.
    bool watchVisible(int share) const { return share >= 0 && (share != 100 || set_.info); }
    uint32_t minWidthNs_ = 0;               // условие «короче» невыполнимо, нужна ширина не меньше этой; 0 = всё в порядке
    uint64_t watchAt_ = 0;
    uint32_t capPeriod_ = 0;                // подпись внизу: тактов на выборку АЦП
    uint32_t capPoints_ = 0;                // и точек во всей записи
    uint64_t capCycles_ = 0;                // её длина во времени
    uint64_t shotAt_ = 0;                   // когда попросили снимок, 0 = не просили
    bool cpu20_ = false;
    Topic topic_ = Topic::Trace;
    uint16_t goneAt_ = 0;                   // с какой миллисекунды (младшие биты) разомкнут контакт зажатой кнопки, 0 = замкнут
    uint32_t livePeriod_ = 0;
    Measurement quick_;                     // короткий быстрый захват перед медленным; valid: сигнал для него слишком быстрый
    bool borrowed_ = false;                 // частота и заполнение на экране из quick_, а не из записи
    bool stale_ = false;                    // на ленте сигнал с начальной проверки сменился, quick_ уже не о нём
    bool swung_ = false;                    // лента уже показала полный размах быстрого сигнала
    bool alias_ = false;                    // вместо обычной выборки включён Peak: точек на период у неё слишком мало
    enum class Look : uint8_t { Fine, Coarse, Few, Fake };   // точек на период: хватает, меньше 8, меньше 4 (уже ALIAS), меньше двух
    Look looked_ = Look::Fine, verdict_ = Look::Fine;   // последняя проверка и решение: меняем его после двух одинаковых
    uint32_t lookKey_ = ~0u;                // с какими настройками решали
    int64_t pulseNs_ = 0;                   // ширина последнего импульса на экране, 0 = не показана

    int64_t autoPpUv_ = 0;
    int autoLo_ = 0, autoHi_ = 0;           // размах, по которому настраиваемся
    int autoMin_ = 0, autoMax_ = 0;         // и вместе с редкими выбросами
    Auto auto_ = Auto::Off;                 // здесь, а не первым: перед int64_t пропали бы 7 байт
    bool autoAll_ = false;                  // выбросы и есть сигнал
    bool autoBack_ = false;                 // автонастройка уже отступала к более грубому пределу
    // Подстройка нуля: шаги 0 и 1 ищут код ЦАП для двух кодов АЦП, шаги 2..6 меряют ноль ступеней.
    int zeroAt_ = 0, dacLo_ = 0, dacHi_ = 0, dacFound_[2] = {};
    Calibration newCal_;
    ZeroEnd zeroEnd_ = ZeroEnd::None;       // чем кончилась последняя подстройка нуля
    // Auto::Volts: последний замер для ПК.
    uint8_t voltsGain_ = 0, voltsMin_ = 0, voltsMax_ = 0;
    uint16_t voltsMeanQ8_ = 0, voltsSeen_ = 0;            // и сколько их было, 0 = ещё ни одного
    uint32_t voltsAsked_ = 0;               // когда ПК спрашивал, такты / 2^20

    Scene scene_;
    static constexpr int kTexts = 20;
    TextItem items_[kTexts];
    char pool_[kTexts][26];
};

}  // namespace dso
