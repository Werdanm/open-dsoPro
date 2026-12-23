#include "core/menu.hpp"

#include <algorithm>
#include <span>

namespace dso {
namespace {
using I = MenuItem;
constexpr I kRoot[] = {I::OpenMeasure, I::OpenTrigger, I::OpenDisplay, I::OpenSystem, I::OpenFiles, I::OpenSave, I::Acquire};
constexpr I kMeasure[] = {I::Freq, I::Period, I::Duty, I::Vpp, I::Rms, I::Avg, I::Max, I::Min, I::Rate};
constexpr I kTrigger[] = {I::Mode, I::Fast20, I::Type, I::Condition, I::Width, I::Noise, I::Holdoff};
constexpr I kDisplay[] = {I::Curve, I::Trace, I::Persist, I::Theme, I::Grid};
constexpr I kSystem[] = {I::Zero, I::Volts, I::Defaults, I::SelfTest, I::Version};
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
        case MenuPage::Root: return "Menu";
        case MenuPage::Measure: return "Measure";
        case MenuPage::Trigger: return "Trigger";
        case MenuPage::Display: return "Display";
        case MenuPage::System: return "System";
        case MenuPage::Files: return "Files";
        case MenuPage::File: return "File";
        case MenuPage::Save: return "Save";
        case MenuPage::Closed: break;
    }
    return "";
}

const char* Menu::label(MenuItem i) {
    static constexpr const char* names[] = {
        "", "Measure", "Trigger", "Display", "System", "Files", "Save",
        "Frequency", "Period", "Duty", "Vpp", "RMS", "Average", "Max", "Min", "Sample rate",
        "Acquire",
        "Mode", "20MSa/s", "Type", "Pulse", "Width", "Noise rej.", "Holdoff",
        "Curve", "Trace", "Persistence", "Theme", "Grid",
        "Zero adjust", "Volts", "Defaults", "Self-test", "Version",
        "", "No files", "Open", "Delete",
        "PNG", "Raw", "Both", "Cancel"};
    static_assert(sizeof names / sizeof names[0] == size_t(MenuItem::Cancel) + 1);
    return names[int(i)];
}

}  // namespace dso
