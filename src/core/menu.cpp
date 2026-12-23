#include "core/menu.hpp"

#include <span>

namespace dso {
namespace {
using I = MenuItem;
constexpr I kRoot[] = {I::OpenMeasure, I::OpenTrigger, I::OpenDisplay, I::OpenSystem, I::Acquire};
constexpr I kMeasure[] = {I::Freq, I::Period, I::Duty, I::Vpp, I::Rms, I::Avg, I::Max, I::Min, I::Rate};
constexpr I kTrigger[] = {I::Mode, I::Fast20, I::Type, I::Condition, I::Width, I::Noise, I::Holdoff};
constexpr I kDisplay[] = {I::Trace, I::Persist, I::Theme, I::Grid};
constexpr I kSystem[] = {I::Zero, I::Volts, I::Defaults, I::SelfTest, I::Version};

std::span<const I> items(MenuPage p) {
    switch (p) {
        case MenuPage::Root: return kRoot;
        case MenuPage::Measure: return kMeasure;
        case MenuPage::Trigger: return kTrigger;
        case MenuPage::Display: return kDisplay;
        case MenuPage::System: return kSystem;
        case MenuPage::Closed: break;
    }
    return {};
}
}  // namespace

int Menu::count() const { return int(items(page).size()); }
MenuItem Menu::item(int i) const { return i >= 0 && i < count() ? items(page)[size_t(i)] : I::None; }

const char* Menu::title() const {
    switch (page) {
        case MenuPage::Root: return "Menu";
        case MenuPage::Measure: return "Measure";
        case MenuPage::Trigger: return "Trigger";
        case MenuPage::Display: return "Display";
        case MenuPage::System: return "System";
        case MenuPage::Closed: break;
    }
    return "";
}

const char* Menu::label(MenuItem i) {
    static constexpr const char* names[] = {
        "", "Measure", "Trigger", "Display", "System",
        "Frequency", "Period", "Duty", "Vpp", "RMS", "Average", "Max", "Min", "Sample rate",
        "Acquire",
        "Mode", "20MSa/s", "Type", "Pulse", "Width", "Noise rej.", "Holdoff",
        "Trace", "Persistence", "Theme", "Grid",
        "Zero adjust", "Volts", "Defaults", "Self-test", "Version"};
    static_assert(sizeof names / sizeof names[0] == size_t(MenuItem::Version) + 1);
    return names[int(i)];
}

}  // namespace dso
