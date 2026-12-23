// Рисование: цвета, сглаженный текст, плашки. Всё собирается столбцами в маленьком буфере,
// поэтому кадровая память не нужна, а экран не мерцает.
#pragma once
#include <cstdint>

namespace dso {

constexpr uint16_t rgb(int r, int g, int b) {
    return uint16_t(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

struct Theme {
    uint16_t bg, grid, axis, frame, trace, traceDim, text, muted;
    uint16_t bar, plaque, plaqueText, focus, focusText;
    uint16_t time, volt, trigger, ground, cursor, run, stop, wait, bad;
    uint16_t ref;                                    // опорная кривая
};
extern const Theme kDark, kLight;

constexpr int kOpaque = 32;
// alpha 0..32
inline uint16_t blend(uint16_t under, uint16_t over, int alpha) {
    const uint32_t a = (under | uint32_t(under) << 16) & 0x07E0F81F;
    const uint32_t b = (over | uint32_t(over) << 16) & 0x07E0F81F;
    const uint32_t c = (a + ((b - a) * uint32_t(alpha) >> 5)) & 0x07E0F81F;
    return uint16_t(c | c >> 16);
}

enum class Font : uint8_t { Small, Big };            // 7×14 и 8×16
constexpr int fontW(Font f) { return f == Font::Small ? 7 : 8; }
constexpr int fontH(Font f) { return f == Font::Small ? 14 : 16; }
int textW(const char* s, Font f);

struct TextItem {
    int16_t x, y;
    Font font;
    uint16_t color;
    const char* text;
};
// Накладывает на столбец x (строки y0..y0+h) ту часть текста, что в него попадает.
void textColumn(uint16_t* buf, int y0, int h, int x, const TextItem& t);

enum class Align : uint8_t { Left, Center };
struct Plaque {
    int x, y, w, h;
    uint16_t outside, fill, color;
    uint16_t border;                                 // равен fill, если рамки нет
    Font font = Font::Big;
    Align align = Align::Center;
    int radius = 3;
};
// right: необязательный текст у правого края.
void drawPlaque(const Plaque& p, const char* text, const char* right = nullptr, uint16_t rightColor = 0);

}  // namespace dso
