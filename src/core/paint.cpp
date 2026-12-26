#include "core/paint.hpp"

#include <algorithm>

#include "core/acquisition.hpp"
#include "core/font/font_data.hpp"
#include "core/hal.hpp"

namespace dso {
namespace {
// Плашку выравниваем по прописным буквам и цифрам: под строкой в клетке шрифта есть ещё место
// для хвостов, и по центру клетки текст выглядит поднятым.
constexpr int kBase[] = {11, 12, 14};                // строка клетки, на которой стоят буквы
constexpr int kCaps2[] = {16, 19, 22};               // высота прописных, в половинах пикселя
constexpr int textTop(int h, Font f) { return (2 * h + kCaps2[int(f)] + 2) / 4 - kBase[int(f)]; }
}  // namespace

Acquisition* drawFeed = nullptr;
void feedWhileDrawing() { if (drawFeed) drawFeed->poll(); }

const Theme kDark = {
    .bg = rgb(8, 9, 16), .grid = rgb(62, 66, 86), .axis = rgb(98, 104, 132), .frame = rgb(96, 128, 160),
    .trace = rgb(255, 232, 40), .traceDim = rgb(150, 140, 60), .text = rgb(236, 240, 248), .muted = rgb(140, 150, 176),
    .bar = rgb(8, 9, 16), .plaque = rgb(34, 46, 88), .plaqueText = rgb(214, 224, 244),
    .focus = rgb(240, 170, 20), .focusText = rgb(20, 16, 4),
    .time = rgb(255, 224, 90), .volt = rgb(80, 214, 226), .trigger = rgb(255, 136, 40), .ground = rgb(80, 214, 226),
    .cursor = rgb(236, 110, 220), .run = rgb(28, 128, 224), .stop = rgb(206, 48, 44), .wait = rgb(150, 100, 20),
    .bad = rgb(255, 84, 76), .ref = rgb(124, 160, 124)};

const Theme kLight = {
    .bg = rgb(250, 251, 253), .grid = rgb(176, 184, 200), .axis = rgb(120, 130, 152), .frame = rgb(70, 96, 130),
    .trace = rgb(20, 60, 200), .traceDim = rgb(130, 150, 210), .text = rgb(16, 22, 36), .muted = rgb(86, 98, 124),
    .bar = rgb(222, 228, 238), .plaque = rgb(188, 200, 222), .plaqueText = rgb(18, 28, 52),
    .focus = rgb(250, 180, 40), .focusText = rgb(20, 16, 4),
    .time = rgb(120, 78, 0), .volt = rgb(0, 96, 116), .trigger = rgb(214, 84, 0), .ground = rgb(0, 124, 148),
    .cursor = rgb(176, 30, 160), .run = rgb(44, 130, 220), .stop = rgb(206, 48, 44), .wait = rgb(170, 110, 10),
    .bad = rgb(206, 24, 24), .ref = rgb(120, 168, 120)};

int textW(const char* s, Font f) {
    int n = 0;
    while (s[n]) ++n;
    return n * fontW(f);
}

void textColumn(uint16_t* buf, int y0, int h, int x, const TextItem& t) {
    if (x < t.x) return;
    const int w = fontW(t.font), gh = fontH(t.font);
    const int cell = (x - t.x) / w, col = (x - t.x) % w;
    for (int i = 0; i <= cell; ++i) if (!t.text[i]) return;
    hal::spent(700);
    const int c = std::min<int>(uint8_t(t.text[cell]), int(sizeof kFontSmall / sizeof kFontSmall[0]) - 1);
    const uint8_t* g = (t.font == Font::Small ? kFontSmall[c] : t.font == Font::Medium ? kFontMedium[c] : kFontBig[c]) + col * (gh / 2);
    for (int r = 0; r < gh; ++r) {
        const int a = r & 1 ? g[r / 2] >> 4 : g[r / 2] & 15;
        const int y = t.y + r - y0;
        if (a && y >= 0 && y < h) buf[y] = blend(buf[y], t.color, a == 15 ? kOpaque : a * 2);
    }
}

static int glyphAt(int c, int x, int y) {
    if (x < 0 || x >= fontW(Font::Big) || y < 0 || y >= fontH(Font::Big)) return 0;
    const uint8_t v = kFontBig[c][x * fontW(Font::Big) + y / 2];
    return y & 1 ? v >> 4 : v & 15;
}

void stretchedColumn(uint16_t* buf, int y0, int h, int x, int left, int top, int cell, uint16_t color, const char* text) {
    if (x < left) return;
    const int at = (x - left) / cell;
    for (int i = 0; i <= at; ++i) if (!text[i]) return;
    const int c = uint8_t(text[at]);
    // Место в исходной букве, в 1/16 её пикселя: целая часть и доля до соседнего.
    auto source = [cell](int i, int& frac) { const int p = (2 * i + 1) * 8 * fontW(Font::Big) / cell + 8; frac = p % 16; return p / 16 - 1; };
    int fx, fy;
    const int sx = source((x - left) % cell, fx);
    for (int r = std::max(0, y0 - top); r < std::min(2 * cell, y0 + h - top); ++r) {
        const int sy = source(r, fy);
        const int a = (glyphAt(c, sx, sy) * (16 - fx) + glyphAt(c, sx + 1, sy) * fx) * (16 - fy) +
                      (glyphAt(c, sx, sy + 1) * (16 - fx) + glyphAt(c, sx + 1, sy + 1) * fx) * fy;   // 0...3840
        const int k = std::clamp((a - 1920) * cell / 1080 + 16, 0, kOpaque);   // край резче, чем дало бы одно растягивание
        if (k) buf[top + r - y0] = blend(buf[top + r - y0], color, k);
    }
}

void drawPlaque(const Plaque& p, const char* text, const char* right, uint16_t rightColor) {
    uint16_t buf[32];
    const int tw = textW(text, p.font);
    const int tx = p.align == Align::Center ? p.x + (p.w - tw + 1) / 2 : p.x + p.pad;
    const int ty = p.y + textTop(p.h, p.font);
    const TextItem main{int16_t(tx), int16_t(ty), p.font, p.color, text};
    const TextItem side{int16_t(right ? p.x + p.w - p.pad - textW(right, p.font) : 0), int16_t(ty), p.font,
                        rightColor, right ? right : ""};
    for (int i = 0; i < p.w; ++i) {
        // По одному пикселю зазора слева и справа, скругление по углам.
        const int edge = i < p.w - 1 - i ? i : p.w - 1 - i;
        const int cut = edge == 0 ? p.h : edge <= p.radius ? (p.radius + 1 - edge) * (p.radius + 1 - edge) / (p.radius + 1) : 0;
        const int prevCut = edge <= 1 ? p.h : edge - 1 <= p.radius ? (p.radius + 2 - edge) * (p.radius + 2 - edge) / (p.radius + 1) : 0;
        for (int r = 0; r < p.h; ++r) {
            const int d = r < p.h - 1 - r ? r : p.h - 1 - r;
            buf[r] = d < cut ? p.outside : (d == cut || d < prevCut) ? p.border : p.fill;
        }
        if (edge > 1) {
            textColumn(buf, p.y, p.h, p.x + i, main);
            if (right) textColumn(buf, p.y, p.h, p.x + i, side);
        }
        hal::spent(700);
        hal::blit(p.x + i, p.y, 1, p.h, buf);
        if (i % 4 == 3) feedWhileDrawing();                // на 15 млн/с DMA надо остановить не позже чем через 68 мкс
    }
}

}  // namespace dso
