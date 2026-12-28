#include "core/menu.hpp"

#include <algorithm>
#include <span>

#include "core/lang.hpp"

namespace dso {
namespace {
using I = MenuItem;
constexpr I kRoot[] = {I::OpenMeasure, I::OpenTrigger, I::OpenDisplay, I::OpenSystem, I::OpenFiles, I::OpenSave, I::Acquire, I::Fast20, I::AliasCheck};
constexpr I kMeasure[] = {I::Area, I::Freq, I::Period, I::Duty, I::Vpp, I::Rms, I::Avg, I::Max, I::Min, I::Rate};
constexpr I kTrigger[] = {I::Mode, I::Type, I::Condition, I::Width, I::Noise, I::Holdoff, I::Pretrigger};
constexpr I kDisplay[] = {I::Curve, I::Trace, I::Persist, I::Reference, I::Theme, I::Grid, I::Popup, I::Info};
constexpr I kSystem[] = {I::Language, I::Zero, I::Volts, I::Defaults, I::SelfTest, I::Version};
constexpr I kFile[] = {I::OpenFile, I::DeleteFile};
constexpr I kSave[] = {I::SavePng, I::SaveRaw, I::SaveBoth, I::Cancel};

std::span<const I> items(MenuPage p) {
    switch (p) {
        case MenuPage::Root: return kRoot;
        case MenuPage::Measure: return kMeasure;
        case MenuPage::Trigger: return kTrigger;
        case MenuPage::Display: return kDisplay;
        case MenuPage::System: return kSystem;
        case MenuPage::File: return kFile;
        case MenuPage::Save: return kSave;
        case MenuPage::Files: case MenuPage::Closed: break;
    }
    return {};
}
}  // namespace

int Menu::count() const { return page == MenuPage::Files ? std::max(1, files) : int(items(page).size()); }
MenuItem Menu::item(int i) const {
    if (page == MenuPage::Files) return i >= 0 && i < files ? I::AFile : i == 0 ? I::NoFiles : I::None;
    return i >= 0 && i < count() ? items(page)[size_t(i)] : I::None;
}

const char* Menu::title() const {
    switch (page) {
        case MenuPage::Root: return tr("Menu", "Меню"_ru);
        case MenuPage::Measure: return tr("Measure", "Измерения"_ru);
        case MenuPage::Trigger: return tr("Trigger", "Триггер"_ru);
        case MenuPage::Display: return tr("Display", "Экран"_ru);
        case MenuPage::System: return tr("System", "Система"_ru);
        case MenuPage::Files: return tr("Files", "Файлы"_ru);
        case MenuPage::File: return tr("File", "Файл"_ru);
        case MenuPage::Save: return tr("Save", "Сохранить"_ru);
        case MenuPage::Closed: break;
    }
    return "";
}

const char* Menu::label(MenuItem i) {
    static constexpr const char* names[] = {
        "", "Measure", "Trigger", "Display", "System", "Files", "Save",
        "Frequency", "Period", "Duty", "Vpp", "RMS", "Average", "Max", "Min", "Sample rate", "Area",
        "Acquire", "20MSa/s", "Alias check",
        "Mode", "Type", "Pulse", "Width", "Noise rej.", "Holdoff", "Pretrigger",
        "Curve", "Trace", "Fade", "Theme", "Grid", "Reference", "Popup", "Info",
        "Language", "Zero adjust", "V", "Defaults", "Self-test", "Version",
        "", "No files", "Open", "Delete",
        "PNG", "Raw", "Both", "Cancel"};
    static_assert(sizeof names / sizeof names[0] == size_t(MenuItem::Cancel) + 1);
    // В строку меню входит 16 знаков вместе со значением. Это проверяет тест. Поэтому и «V»:
    // рядом с ним стоят и напряжение, и поправка.
    static constexpr const char* russian[] = {
        "", "Измерения"_ru, "Триггер"_ru, "Экран"_ru, "Система"_ru, "Файлы"_ru, "Сохранить"_ru,
        "Частота"_ru, "Период"_ru, "Заполнение"_ru, "Vpp", "RMS", "Среднее"_ru, "Максимум"_ru, "Минимум"_ru, "Частота выборки"_ru, "Область"_ru,
        "Выборка"_ru, "20MSa/s", "ALIAS",
        "Режим"_ru, "Тип"_ru, "Импульс"_ru, "Ширина"_ru, "Фильтр"_ru, "Удержание"_ru, "Предзапись"_ru,
        "Линия"_ru, "Луч"_ru, "Затухание"_ru, "Тема"_ru, "Сетка"_ru, "Опорная"_ru, "Окно"_ru, "Сведения"_ru,
        "Language", "Подстройка нуля"_ru, "V", "Сброс настроек"_ru, "Самопроверка"_ru, "Версия"_ru,
        "", "Нет файлов"_ru, "Открыть"_ru, "Удалить"_ru,
        "PNG", "Raw", "Оба"_ru, "Отмена"_ru};
    static_assert(sizeof russian == sizeof names);
    return gRussian ? russian[int(i)] : names[int(i)];
}

}  // namespace dso
