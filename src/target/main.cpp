#include <initializer_list>

#include "core/app.hpp"
#include "core/calibration.hpp"
#include "core/hal.hpp"
#include "core/remote.hpp"
#include "core/scales.hpp"
#include "core/view.hpp"
#include "target/board.hpp"

namespace {
using namespace dso;
constexpr uint16_t kWhite = 0xFFFF, kGood = rgb(70, 220, 110), kBad = rgb(255, 80, 70);

uint32_t chosen = 24, cost10 = 0, drawSafe = 120;
bool cpu20 = false;
uint32_t live = 0, find10 = 0;                    // поиск без пауз: период и цена выборки, такты × 10

void drawText(int x, int y, int w, const char* s, uint16_t color, uint16_t bg) {
    drawPlaque({.x = x, .y = y, .w = w, .h = 15, .outside = bg, .fill = bg, .color = color, .border = bg,
                .font = Font::Small, .align = Align::Left}, s);
}

constexpr uint32_t kTestPeriods[] = {6, 8, 10, 12, 15, 20, 24, 48};
uint32_t lostQuiet[8], lostBusy[8];               // результаты последней самопроверки
bool tested = false;

void boardReport(remote::Text& t) {
    t.add("board", "gd32");
    t.add("clock_ok", board::clockOk());
    t.add("calibration", loadCalibration().line);
    t.add("flash_id", hal::flashId());
    t.add("dma_period", chosen);
    t.add("draw_safe", drawSafe);
    t.add("pack_x10", cost10);
    t.add("find_x10", find10);
    t.add("live_period", live);
    t.add("cpu20", cpu20);
    t.add("cpu20_x100", board::cpu20CyclesX100());
    if (!tested) return;
    char name[24];
    for (int i = 0; i < 8; ++i) {
        si(put(name, "lost_idle_"), kTestPeriods[i], 0, "");
        t.add(name, lostQuiet[i]);
        si(put(name, "lost_draw_"), kTestPeriods[i], 0, "");
        t.add(name, lostBusy[i]);
    }
}

// Ждёт отпускания кнопок, но недолго: при неверной раскладке линия может быть «нажата» всегда.
void waitRelease() {
    for (const uint64_t from = hal::now(); hal::keys() && hal::now() - from < uint64_t(hal::kCpuHz) * 2;) remote::pollKeys();
}

// Экран проверки железа: удерживать OK при включении или MENU во время работы. Выход: OK.
void runSelfTest() {
    char b[48];
    hal::fill(0, 0, 320, 240, 0);
    const bool calibrated = loadCalibration().line;
    drawText(4, 2, 312, board::clockOk() ? "CLOCK 120 MHZ OK" : "CRYSTAL FAILED, TIME IS WRONG", board::clockOk() ? kGood : kBad, 0);
    drawText(4, 18, 312, calibrated ? "ZERO LINE CALIBRATED" : "NO CALIBRATION, RUN ZERO ADJUST", calibrated ? kGood : kBad, 0);
    drawText(4, 38, 312, "SAMPLES LOST BY DMA:  IDLE    DRAWING", kWhite, 0);
    int y = 54;
    for (int i = 0; i < 8; ++i) {
        const uint32_t p = kTestPeriods[i];
        const uint32_t quiet = lostQuiet[i] = board::dmaTest(p, false), busy = lostBusy[i] = board::dmaTest(p, true);
        si(b, hal::kCpuHz / p, 0, "SPS");
        drawText(4, y, 100, b, p == chosen ? kGood : kWhite, 0);
        si(b, quiet, 0, "");
        drawText(136, y, 48, b, quiet ? kBad : kGood, 0);
        si(b, busy, 0, "");
        drawText(184, y, 60, b, busy ? kBad : kGood, 0);
        if (p == hal::kCpuPeriod) {                       // здесь важнее чтение процессором
            if (cpu20) put(b, "CPU OK"); else si(put(b, "CPU "), board::cpu20CyclesX100(), 0, "");
            drawText(248, y, 70, b, cpu20 ? kGood : kBad, 0);
        }
        y += 16;
    }
    char* e = put(si(put(b, "CYC X10: PACK "), cost10, 0, ""), " FIND ");
    e = put(si(e, find10, 0, ""), " NOGAP ");
    if (live) si(e, hal::kCpuHz / live, 0, "SPS"); else put(e, "2.5MSPS");
    drawText(4, y + 4, 312, b, kWhite, 0);
    drawText(4, y + 24, 312, "PRESS KEYS, OK TO EXIT", kWhite, 0);
    tested = true;
    waitRelease();
    uint16_t old = 0, held = hal::keys();             // held: не отпущены с начала, выходом не считаются
    for (;;) {
        board::delayUs(20'000);
        remote::pollKeys();
        const uint16_t k = hal::keys();
        held &= k;
        if (k == old) continue;
        old = k;
        e = put(b, "KEY CODE:");
        for (int i = 0; i < 12; ++i) if (k >> i & 1) { e = put(e, " "); e = si(e, i + 1, 0, ""); }
        drawText(4, y + 40, 312, b, kGood, 0);
        if ((k & ~held) == 1u << (KeyOk - 1)) { waitRelease(); return; }
    }
}
}  // namespace

void hal::selfTest() { runSelfTest(); }

static App app;

int main() {
    board::init();
    // Самая быстрая выборка без потерь. Быстрее 10 МГц не берём: счётчик ловит потери,
    // но не чтение данных в момент их смены, это надо смотреть на живом сигнале.
    for (uint32_t p : {12u, 15u, 20u, 24u})
        if (board::dmaTest(p, false) == 0) { chosen = p; break; }
    // И самая быстрая, при которой можно одновременно рисовать.
    for (uint32_t p : {48u, 60u, 120u})
        if (board::dmaTest(p, true) == 0) { drawSafe = p; break; }
    cpu20 = board::cpu20Init();
    cost10 = board::scanCostX10(48);
    // Самая быстрая выборка, за которой поиск успевает с запасом 12% на остальной цикл.
    for (uint32_t p : {12u, 15u, 20u, 24u}) {
        if (p < chosen) continue;
        find10 = board::searchCostX10(p);
        if (find10 * 100 <= p * 10 * 88) { live = p; break; }
    }
    if (hal::keys() == 1u << (KeyOk - 1)) runSelfTest();
    app.begin(chosen, (cost10 + 9) / 10, drawSafe, cpu20, live);
    for (;;) { app.tick(); remote::service(app, boardReport); }
}
