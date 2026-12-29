// Рисование: цвета, сглаженный текст, плашки. Всё собирается столбцами в маленьком буфере,
// поэтому кадровая память не нужна, а экран не мерцает.
#pragma once
#include <cstdint>

namespace dso {
class Acquisition;

// Этот захват идёт, пока мы рисуем: его надо обслуживать и посреди куска экрана. Плашка рисуется до 3 мс,
// а маленькое кольцо проходит по кругу за 1,6 мс (измерено на приборе).
extern Acquisition* drawFeed;
void feedWhileDrawing();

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

// 7×14, 8×16 и 9×18. Почти весь экран набран крупным, остальные там, где он не помещается.
enum class Font : uint8_t { Small, Medium, Big };
constexpr int fontW(Font f) { return 7 + int(f); }
constexpr int fontH(Font f) { return 2 * fontW(f); }
// Самый крупный шрифт, которым letters знаков входят в width пикселей.
constexpr Font fontFor(int letters, int width) {
    return letters * fontW(Font::Big) <= width ? Font::Big : letters * fontW(Font::Medium) <= width ? Font::Medium : Font::Small;
}
int textW(const char* s, Font f);

struct TextItem {
    int16_t x, y;
    Font font;
    uint16_t color;
    const char* text;
};
// Накладывает на столбец x (строки y0..y0+h) ту часть текста, что в него попадает.
void textColumn(uint16_t* buf, int y0, int h, int x, const TextItem& t);

// Надпись крупнее самого большого шрифта: его же буквы, растянутые до cell×2cell со сглаживанием.
// Для нескольких слов на экране это дешевле, чем держать во флеш ещё один шрифт.
void stretchedColumn(uint16_t* buf, int y0, int h, int x, int left, int top, int cell, uint16_t color, const char* text);

// Крупное окно посреди поля с новым значением или, если small, плашка вверху в одну строку. На плашке же и подсказка
// о зажатой кнопке. Рисует их drawField поверх графика. Ради плашки полный кадр не нужен, выводится только её место.
struct Popup {
    static constexpr int kValue = 23, kCaption = 12, kMargin = 12;   // ширина букв и поля по бокам
    static constexpr int kH = 2 * kValue + 2 * kCaption + 10;
    static constexpr int kSmallTop = 14, kSmallH = 24, kSmallMargin = 8;   // строка от верхней рамки поля
    static constexpr const char* kColon = ": ";
    int x = 0, w = 0;
    uint16_t color = 0;
    bool small = false;
    const char* caption = "";                        // на плашке через двоеточие; пусто, когда всё ясно и без названия
    char value[20] = {};
};

enum class Align : uint8_t { Left, Center };
struct Plaque {
    int x, y, w, h;
    uint16_t outside, fill, color;
    uint16_t border;                                 // равен fill, если рамки нет
    Font font = Font::Big;
    Align align = Align::Center;
    int radius = 3;
    int pad = 6;                                     // от края до текста, когда он не по центру
};
// right: необязательный текст у правого края.
void drawPlaque(const Plaque& p, const char* text, const char* right = nullptr, uint16_t rightColor = 0);

}  // namespace dso
