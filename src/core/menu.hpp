// Меню: что в нём есть и где стоит курсор. Рисует и применяет App.
#pragma once
#include <cstdint>

#include "core/trigger.hpp"
#include "core/view.hpp"

namespace dso {

enum MeasureBit : uint16_t {
    MFreq = 1, MPeriod = 2, MDuty = 4, MVpp = 8, MRms = 16, MAvg = 32, MMax = 64, MMin = 128, MRate = 256
};
constexpr int kMeasureCount = 9, kMeasureShown = 6;

enum class PopupSize : uint8_t { Off, Small, Large };   // порядок в меню

struct Settings {
    uint16_t measures = MFreq | MDuty | MVpp | MRms;
    TrigType type = TrigType::Rise;
    WidthCond cond = WidthCond::Shorter;
    uint32_t widthNs = 10'000;              // ширина для импульсного триггера; меню листает kWidths, на экране любая
    uint8_t noise = 1;                      // номер в kNoise
    uint8_t holdoff = 0;                    // номер в kHoldoffUs
    uint8_t pretrigger = 3;                 // десятков процентов записи до триггера, 1...9
    bool light = false, phosphor = false, russian = false;
    bool afterglow = false;                 // люминофор копит яркость за много захватов; без phosphor не бывает
    PopupSize popup = PopupSize::Small;     // новое значение после нажатия: плашка вверху или крупное окно посреди экрана
    bool info = true;                       // справа вверху не только предупреждения, но и обычные сведения
    bool fast20 = false;                    // 20 млн выборок вместо 15 во всех режимах; Normal и Single при этом пропускают события
    uint8_t average = 0;                    // номер в kAverages; вместе с люминофором не бывает
    uint8_t persist = 4;                    // номер в kFadeMs
    Acquire acquire = Acquire::Auto;
    bool whole = false;                     // Vpp, Rms, Avg, Max и Min по всей записи, а не по экрану
    bool aliasCheck = true;                 // перед захватом смотреть, не быстрее ли сигнал, чем выборка
    Grid grid = Grid::Full;
    Curve curve = Curve::Splines;
};
constexpr Acquire kAcquires[] = {Acquire::Auto, Acquire::Normal, Acquire::Peak, Acquire::Hd};   // порядок в меню
constexpr uint32_t kWidths[] = {200, 500, 1000, 2000, 5000, 10'000, 20'000, 50'000, 100'000,
                                200'000, 500'000, 1'000'000, 2'000'000, 5'000'000, 10'000'000};
constexpr int kWidthCount = int(sizeof kWidths / sizeof kWidths[0]);
constexpr uint32_t kWidthMin = kWidths[0], kWidthMax = kWidths[kWidthCount - 1];
constexpr int widthIndex(uint32_t ns) {     // ближайшая в kWidths не больше этой
    int i = kWidthCount - 1;
    while (i > 0 && kWidths[i] > ns) --i;
    return i;
}
constexpr uint32_t nextWidth(uint32_t ns, int dir) {   // соседняя в kWidths, на краю крайняя
    const int i = widthIndex(ns);
    if (dir < 0) return kWidths[kWidths[i] < ns || i == 0 ? i : i - 1];
    return kWidths[i + 1 < kWidthCount ? i + 1 : i];
}
constexpr uint8_t kNoise[] = {2, 4, 10};
constexpr uint32_t kHoldoffUs[] = {0, 100, 200, 500, 1000, 2000, 5000, 10'000, 20'000, 50'000, 100'000, 200'000, 500'000};
constexpr int kHoldoffCount = int(sizeof kHoldoffUs / sizeof kHoldoffUs[0]);

// За столько примерно гаснет след: виденное один раз немного быстрее, самое частое до двух с половиной раз дольше.
// Гаснет только вместе с новым захватом: в Normal без событий картинка остаётся. 0 = никогда.
constexpr uint16_t kFadeMs[] = {500, 1000, 2000, 5000, 10'000, 30'000, 0};
constexpr int kFadeCount = int(sizeof kFadeMs / sizeof kFadeMs[0]);
constexpr int kFadeLevels = 6;              // уровней яркости за это время

enum class MenuPage : uint8_t { Closed, Root, Measure, Trigger, Display, System, Files, File, Save };
enum class MenuItem : uint8_t {
    None,
    OpenMeasure, OpenTrigger, OpenDisplay, OpenSystem, OpenFiles, OpenSave,
    Freq, Period, Duty, Vpp, Rms, Avg, Max, Min, Rate, Area,
    Acquire, Fast20, AliasCheck,
    Mode, Type, Condition, Width, Noise, Holdoff, Pretrigger,
    Curve, Trace, Persist, Theme, Grid, Reference, Popup, Info,
    Language, Zero, Volts, Defaults, SelfTest, Version,
    AFile, NoFiles, OpenFile, DeleteFile,
    SavePng, SaveRaw, SaveBoth, Cancel
};

struct Menu {
    static constexpr int kRows = 10;        // заголовок и до девяти пунктов на экране; длинный список прокручивается
    MenuPage page = MenuPage::Closed;
    int row = 0;
    int files = 0;                          // строк в списке файлов; их содержимое знает App

    bool open() const { return page != MenuPage::Closed; }
    int count() const;
    MenuItem item(int i) const;
    const char* title() const;
    static const char* label(MenuItem i);
    int top() const { return row < kRows - 1 ? 0 : row - (kRows - 2); }   // пункт в первой строке под заголовком
    int line() const { return row - top() + 1; }                          // строка экрана с курсором, 0 = заголовок
    void go(MenuPage p, int at = 0) { page = p; row = at; }
    void move(int d) { row = (row + d + count()) % count(); }
};

}  // namespace dso
