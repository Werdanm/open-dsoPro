"""Собирает src/core/font/font_data.hpp из JetBrains Mono (OFL 1.1).
   python tools/make_font.py JetBrainsMono-Medium.ttf JetBrainsMono-Bold.ttf [preview.png]
Глиф: столбцы сверху вниз, 4 бита прозрачности на пиксель, младшая половина байта сверху."""
import sys
from PIL import Image, ImageDraw, ImageFont

EXTRA = {5: "Δ", 6: "›", 7: "✓", 127: "µ"}      # 1..4, 8 и 9 рисуем сами
RUS = 128                                        # дальше кириллица, тот же порядок в core/lang.hpp
EXTRA |= {RUS + i: c for i, c in enumerate([chr(0x410 + i) for i in range(64)] + ['Ё', 'ё'])}
COUNT = RUS + 66
S = 8                                            # запас разрешения для значков


def icon(code, w, h):
    im = Image.new("L", (w * S, h * S), 0)
    d = ImageDraw.Draw(im)
    top, bot, t = h * .24, h * .76, 1.35
    def line(*pts):
        d.line([(x * S, y * S) for x, y in pts], fill=255, width=int(t * S), joint="curve")
    m = w / 2
    if code == 1: line((.4, bot), (m, bot), (m, top), (w - .4, top)); a = [(m - 2.4, h * .56), (m + 2.4, h * .56), (m, h * .36)]
    if code == 2: line((.4, top), (m, top), (m, bot), (w - .4, bot)); a = [(m - 2.4, h * .44), (m + 2.4, h * .44), (m, h * .64)]
    if code == 3: line((.2, bot), (1.8, bot), (1.8, top), (w - 1.8, top), (w - 1.8, bot), (w - .2, bot)); a = []
    if code == 4: line((.2, top), (1.8, top), (1.8, bot), (w - 1.8, bot), (w - 1.8, top), (w - .2, top)); a = []
    if a: d.polygon([(x * S, y * S) for x, y in a], fill=255)
    return im.resize((w, h), Image.LANCZOS)


def eye(code, w, h):
    """Глаз шириной в две буквы: 8 левая половина, 9 правая."""
    im = Image.new("L", (2 * w * S, h * S), 0)
    d = ImageDraw.Draw(im)
    cy, half, up, t = h * .48, w - 1, h * .29, 1.5          # центр, полуширина, полувысота, толщина линии
    r = (half * half + up * up) / (2 * up)                  # веки: дуги двух окружностей через уголки глаза
    lens = lambda x, y, rr: x * x + (abs(y) + r - up) ** 2 <= rr * rr
    px = im.load()
    for j in range(im.height):
        for i in range(im.width):
            x, y = (i + .5) / S - w, (j + .5) / S - cy
            if lens(x, y, r) and not lens(x, y, r - t) or x * x + y * y <= (h * .13) ** 2:
                px[i, j] = 255
    return im.resize((2 * w, h), Image.LANCZOS).crop((0, 0, w, h) if code == 8 else (w, 0, 2 * w, h))


def build(path, size, w, h, base):
    font = ImageFont.truetype(path, size)
    out = []
    for c in range(COUNT):
        if 1 <= c <= 4:
            im = icon(c, w, h)
        elif c in (8, 9):
            im = eye(c, w, h)
        else:
            im = Image.new("L", (w, h), 0)
            ch = EXTRA.get(c) or (chr(c) if 32 <= c < 127 else None)
            if ch:
                off = (w - font.getlength(ch)) / 2
                ImageDraw.Draw(im).text((off, base), ch, font=font, fill=255, anchor="ls")
        px = im.load()
        g = []
        for x in range(w):
            for y in range(0, h, 2):
                # Восемь ступеней, а не шестнадцать: глаз не отличит, а снимок экрана укладывается в палитру PNG.
                hi = lambda v: min(15, (v + 16) // 34 * 2)
                g.append(hi(px[x, y]) | hi(px[x, y + 1]) << 4)
        out.append((g, im))
    return out


FONTS = [("Small", 1, 11, 7, 14, 11), ("Medium", 2, 13, 8, 16, 12), ("Big", 2, 15, 9, 18, 14)]
lines = ["// Создано tools/make_font.py из JetBrains Mono. Лицензия: OFL.txt рядом.",
         "#pragma once", "#include <cstdint>", "", "namespace dso {", ""]
sheet = Image.new("L", (32 * 9, len(FONTS) * 7 * 18), 0)
for n, (name, arg, size, w, h, base) in enumerate(FONTS):
    glyphs = build(sys.argv[arg], size, w, h, base)
    lines.append(f"inline constexpr uint8_t kFont{name}[{COUNT}][{w * h // 2}] = {{")
    lines += ["    {" + ",".join(map(str, g)) + "}," for g, _ in glyphs]
    lines += ["};", ""]
    for i, (_, im) in enumerate(glyphs):
        sheet.paste(im, (i % 32 * 9, (n * 7 + i // 32) * 18))
lines += ["}  // namespace dso", ""]
open("src/core/font/font_data.hpp", "w", encoding="utf-8", newline="\n").write("\n".join(lines))
if len(sys.argv) > 3:
    sheet.resize((sheet.width * 4, sheet.height * 4), Image.NEAREST).save(sys.argv[3])
