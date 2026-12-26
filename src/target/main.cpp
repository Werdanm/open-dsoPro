#include <algorithm>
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
uint32_t drawLive = 0;                            // с этого периода рисуем, не прерывая поиск
uint32_t live = 0, find10 = 0;                    // поиск без пауз: период и цена выборки, такты × 10

void drawText(int x, int y, int w, const char* s, uint16_t color, uint16_t bg) {
    drawPlaque({.x = x, .y = y, .w = w, .h = 15, .outside = bg, .fill = bg, .color = color, .border = bg,
                .font = Font::Small, .align = Align::Left}, s);
}

constexpr uint32_t kTestPeriods[] = {6, 8, 10, 12, 15, 20, 24, 48};
uint32_t lostQuiet[8], lostBusy[8];               // результаты последней самопроверки
bool tested = false;
uint16_t phaseBad[board::kPhases], fastBad[board::kPhases];   // на 10 и на 15 МГц
bool phaseSeen = false;                           // ноль прошёл через середину шкалы

void boardReport(remote::Text& t) {
    t.add("board", "gd32");
    t.add("clock_ok", board::clockOk());
    t.add("calibration", loadCalibration().line);
    t.add("flash_id", hal::flashId());
    t.add("dma_period", chosen);
    t.add("draw_safe", drawSafe);
    t.add("draw_live", drawLive);
    t.add("pack_x10", cost10);
    t.add("find_x10", find10);
    t.add("live_period", live);
    t.add("cpu20", cpu20);
    t.add("cpu20_x100", board::cpu20CyclesX100());
    t.add("stack_free", board::stackFree());
    t.add("phase15_now", board::fastReadPhase());
    if (!tested) return;
    char name[80];
    const auto phases = [&](const uint16_t* bad, uint32_t n) {
        char* e = name;
        for (uint32_t p = 1; p < n; ++p) e = put(si(e, std::min<int>(bad[p], 999), 0, ""), p + 1 < n ? "," : "");
        return phaseSeen ? name : "no";
    };
    t.add("phase_bad", phases(phaseBad, board::kPhases));
    t.add("phase_now", board::readPhase());
    t.add("phase15_bad", phases(fastBad, hal::kFastDmaPeriod));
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
        y += 15;
    }
    char* e = put(si(put(b, "CYC X10: PACK "), cost10, 0, ""), " FIND ");
    e = put(si(e, find10, 0, ""), " NOGAP ");
    if (live) si(e, hal::kCpuHz / live, 0, "SPS"); else put(e, "2.5MSPS");
    drawText(4, y + 2, 312, b, kWhite, 0);
    remote::pollKeys();                                   // проверка долгая: пусть ПК видит, что прибор не завис
    phaseSeen = board::phaseTest(board::kPhases, phaseBad);
    remote::pollKeys();
    phaseSeen = board::phaseTest(hal::kFastDmaPeriod, fastBad) && phaseSeen;
    const uint32_t at15 = chosen == hal::kFastDmaPeriod ? board::fastReadPhase() : 0;   // 0: 15 МГц не используются
    const uint32_t wrong = phaseBad[board::readPhase()] + (at15 ? fastBad[at15] : 0);
    if (phaseSeen) {
        e = put(si(put(b, "ADC READ ERRORS: "), phaseBad[board::readPhase()], 0, ""), ", 15M: ");
        if (at15) si(e, fastBad[at15], 0, ""); else put(e, "OFF");
    } else {
        put(b, "ADC READ: SHORT THE INPUT TO TEST");
    }
    drawText(4, y + 17, 312, b, phaseSeen && !wrong ? kGood : kBad, 0);
    drawText(4, y + 32, 312, "PRESS KEYS, OK TO EXIT", kWhite, 0);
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
        drawText(4, y + 48, 312, b, kGood, 0);
        if ((k & ~held) == 1u << (KeyOk - 1)) { waitRelease(); return; }
    }
}
}  // namespace

// Без отладчика причину сбоя можно переписать с экрана.
void board::showCrash(const remote::Crash& c) {
    hal::tap = nullptr;
    remote::mirroring = false;
    auto hex = [](char* p, uint32_t v) {
        for (int s = 28; s >= 0; s -= 4) *p++ = "0123456789ABCDEF"[v >> s & 15];
        *p = 0;
        return p;
    };
    char b[48];
    hal::fill(0, 0, 320, 240, 0);
    drawText(4, 4, 312, "FIRMWARE CRASHED. PHOTO THIS SCREEN", kBad, 0);
    auto line = [&](int row, const char* n1, uint32_t v1, const char* n2, uint32_t v2) {
        hex(put(hex(put(b, n1), v1), n2), v2);
        drawText(4, 26 + row * 16, 312, b, kWhite, 0);
    };
    line(0, "PC   ", c.pc, "  LR    ", c.lr);
    line(1, "CFSR ", c.cfsr, "  HFSR  ", c.hfsr);
    line(2, "BFAR ", c.bfar, "  SP    ", c.sp);
    line(3, "NUM  ", c.number, "  FREE  ", board::stackFree());
    for (int i = 0; i < 6; ++i) line(5 + i, "CALL ", c.calls[i * 2], "  CALL  ", c.calls[i * 2 + 1]);
}

void hal::selfTest() { runSelfTest(); }

static App app;

int main() {
    using board::Stage;
    board::init();
    board::stage(Stage::DmaTest);
    // Самая быстрая выборка без потерь.
    for (uint32_t p : {12u, 15u, 20u, 24u})
        if (board::dmaTest(p, false) == 0) { chosen = p; break; }
    // 15 МГц берём, только если DMA успевает и при рисовании, и читает не в момент смены данных: счётчик потерь
    // такое чтение не ловит. Не вышло хоть что-то: остаётся 10 МГц.
    constexpr uint32_t kFast = hal::kFastDmaPeriod;
    if (chosen == 12 && board::fastReadInit() && !board::dmaTest(kFast, false) && !board::dmaTest(kFast, true)) chosen = kFast;
    // И самая быстрая, при которой можно одновременно рисовать.
    for (uint32_t p : {48u, 60u, 120u})
        if (board::dmaTest(p, true) == 0) { drawSafe = p; break; }
    // С какой быстрой DMA терпит рисование. Процессора там хватает только на рисование понемногу.
    for (uint32_t p : {kFast, uint32_t(12), uint32_t(15), uint32_t(20), uint32_t(24)})
        if (p >= chosen && board::dmaTest(p, true) == 0) { drawLive = p; break; }
    board::stage(Stage::Cpu20);
    cpu20 = board::cpu20Init();
    board::stage(Stage::Benchmark);
    cost10 = board::scanCostX10(48);
    // Самая быстрая выборка, за которой поиск успевает с запасом 12% на остальной цикл.
    for (const uint32_t p : {kFast, uint32_t(12), uint32_t(15), uint32_t(20), uint32_t(24)}) {
        if (p < chosen) continue;
        find10 = board::searchCostX10(p);
        if (hal::samplerLost() == 0 && find10 * 100 <= p * 10 * 88) { live = p; break; }
    }
    board::stage(Stage::SelfTest);
    if (hal::keys() == 1u << (KeyOk - 1)) runSelfTest();
    board::stage(Stage::App);
    app.begin(chosen, (cost10 + 9) / 10, drawSafe, cpu20, live, drawLive);
    board::stage(Stage::Running);
    for (;;) { app.tick(); remote::service(app, boardReport); board::checkStack(); }
}
