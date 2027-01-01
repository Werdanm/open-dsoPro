#include "core/view.hpp"

#include <algorithm>

#include "core/hal.hpp"
#include "core/reference.hpp"

namespace dso {
namespace {
void join(Column& c, Column p) {
    if (p.lo > p.hi) return;
    c.lo = std::min(c.lo, p.hi);
    c.hi = std::max(c.hi, p.lo);
}
// Столбец, соединённый с соседом слева, чтобы крутой фронт не рвался.
bool joined(const View& v, int x, Column& c) {
    c = v.col[x];
    if (c.lo > c.hi) return false;
    if (x > 0) join(c, v.col[x - 1]);
    return true;
}
constexpr int kPen = 13;                                  // половина толщины луча, 1/16 пикселя
constexpr uint64_t kBigDot = 65536 / 4;                   // от четырёх пикселей между выборками точка 3×3

// Строки, которые займёт штрих.
Rows strokeRows(const Vertical& v, Column c, int pen) {
    const int top = v.rowQ4(c.hi) - pen + 8, bottom = v.rowQ4(c.lo) + pen + 8;
    if (bottom <= 0 || top >= kWaveH * 16) return {};
    return {std::clamp(top >> 4, 0, kWaveH - 1), std::clamp((bottom - 1) >> 4, 0, kWaveH - 1)};
}
// Вертикальный штрих; края сглажены по доле пикселя.
// Только строки from...to. coarse: меньше оттенков. С двумя кривыми иначе набралось бы больше 256 цветов, а в PNG их столько.
void stroke(uint16_t* buf, const Vertical& v, Column c, int pen, uint16_t color, bool coarse, int from, int to) {
    const int top = v.rowQ4(c.hi) - pen + 8, bottom = v.rowQ4(c.lo) + pen + 8;
    const Rows rows = strokeRows(v, c, pen);
    for (int r = std::max(rows.top, from); r <= std::min(rows.bottom, to); ++r) {
        const int cover = std::min(bottom, r * 16 + 16) - std::max(top, r * 16);
        const int alpha = std::clamp(cover, 0, 16) * 2;
        buf[r] = blend(buf[r], color, coarse ? (alpha + 4) & ~7 : alpha);
    }
}
}  // namespace

uint32_t isqrt(uint64_t v) {
    uint64_t r = 0, bit = 1ull << 62;
    while (bit > v) bit >>= 2;
    for (; bit; bit >>= 2) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; } else r >>= 1;
    }
    return uint32_t(r);
}

Column extent(const Record& r, int64_t from, int64_t to) {
    const int64_t i0 = from >> 16, i1 = (to + 0xFFFF) >> 16;
    if (i0 < 0 || i1 > int64_t(r.length) - 1) return {1, 0};
    int lo = 255 * 16, hi = 0;
    for (int64_t i = i0; i <= i1; ++i) {
        int p, q;
        r.span(uint32_t(i), p, q);
        lo = std::min(lo, p);
        hi = std::max(hi, q);
    }
    return {uint16_t(lo), uint16_t(hi)};
}

void View::build(const Record& r, const Horizontal& h, Acquisition* feed) {
    const uint64_t sppQ16 = h.sppQ16;
    dot = h.curve != Curve::Dots || sppQ16 >= 65536 ? 0 : sppQ16 > kBigDot ? 1 : 2;
    const int64_t last = int64_t(r.length) - 1;
    for (int x = 0; x < kWaveW; ++x) {
        hal::spent(uint32_t(sppQ16 >> 16) * 15 + 70);
        if (feed && x % 32 == 0) feed->poll();
        const int64_t a = r.trigQ16 + int64_t(x - h.trigX) * int64_t(sppQ16);
        const int64_t b = a + int64_t(sppQ16);
        if (dot) {                                        // столбец без выборки остаётся пустым
            const int64_t i = (a + 0xFFFF) >> 16;
            int lo = 1, hi = 0;
            if (i >= 0 && i <= last && i << 16 < b) r.span(uint32_t(i), lo, hi);
            col.set(x, {uint16_t(lo), uint16_t(hi)});
            continue;
        }
        const int64_t i0 = a >> 16, i1 = (b + 0xFFFF) >> 16;
        if (i0 < 0 || i1 > last) { col.set(x, {1, 0}); continue; }
        int lo, hi;
        if (sppQ16 >= 65536 || r.store == Store::Peak) {
            col.set(x, extent(r, a, b));
            continue;
        } else {                                          // точек меньше, чем пикселей
            const bool line = h.curve == Curve::Lines;
            const int u = line ? lineAt(r, a) : curveAt(r, a), v = line ? lineAt(r, b) : curveAt(r, b);
            lo = std::min(u, v);
            hi = std::max(u, v);
            if (line && (i0 + 1) << 16 < b) {             // излом внутри столбца: сама выборка не должна потеряться
                const int mid = r.q4(uint32_t(i0 + 1));
                lo = std::min(lo, mid);
                hi = std::max(hi, mid);
            }
        }
        col.set(x, {uint16_t(lo), uint16_t(hi)});
    }
}

// Подъёмы для точек Peak. В одной точке могут быть сразу и низ, и верх волны, поэтому середина точки не годится:
// у короткого импульса она лежит ровно на пороге счёта. Подъём видим по максимуму точки, а следующий ждём, пока волна
// побывает внизу и хотя бы одна точка целиком не окажется под серединой. Тогда импульс на стыке двух точек не сосчитан дважды.
// Для провалов то же самое вверх ногами.
struct PeakEdges {
    bool deep = false, armed = false;
    uint32_t edges = 0;
    int prev = 0;
    int64_t first = 0, last = 0, highAtFirst = 0, highAtLast = 0;   // Q8

    // near: край точки, который первым пройдёт середину, far: противоположный.
    void add(uint32_t i, int near, int far, int mid, int low, int64_t high) {
        if (armed && near >= mid) {
            const int64_t t = (int64_t(i - 1) << 8) + ((mid - prev) << 8) / (near - prev);
            if (edges++ == 0) { first = t; highAtFirst = high; }
            last = t;
            highAtLast = high;
            armed = deep = false;
        } else {
            deep |= far <= low;
            armed |= deep && near < mid;
        }
        prev = near;
    }
};

Measurement measure(const Record& r, int64_t from, int64_t to, Acquisition* feed, bool frequency) {
    Measurement m;
    const uint32_t i0 = uint32_t(std::clamp<int64_t>(from, 0, r.length));
    const uint32_t i1 = uint32_t(std::clamp<int64_t>(to, i0, r.length));
    const uint32_t n = i1 - i0;
    if (n < 8) return m;
    auto breathe = [&](uint32_t i) {
        if (i % 1024) return;
        hal::spent(1024 * 20);
        if (feed) feed->poll();
    };
    int lo = 255 * 16, hi = 0;
    uint32_t sum = 0;                                     // 24576 × 4080 помещается в 32 бита
    uint64_t sq = 0;
    const bool pairs = r.store == Store::Peak;
    for (uint32_t i = i0; i < i1; ++i) {
        int p, q;
        breathe(i);
        r.span(i, p, q);
        lo = std::min(lo, p);
        hi = std::max(hi, q);
        sum += uint32_t(p + q) / 2;
        sq += pairs ? uint32_t(p * p + q * q) / 2 : uint32_t(p * p);
    }
    m.valid = true;
    m.minQ4 = uint16_t(lo);
    m.maxQ4 = uint16_t(hi);
    m.min = uint8_t(lo / 16);
    m.max = uint8_t((hi + 15) / 16);
    m.meanQ8 = uint32_t(uint64_t(sum) * 16 / n);
    m.meanQ16 = uint32_t(uint64_t(sum) * 4096 / n);
    m.meanSqQ8 = sq / n;
    if (!frequency || hi - lo < 8 * 16 || r.lost) return m;

    // Частота: от первого до последнего подъёма через середину, с гистерезисом 1/4 размаха.
    // Подъём засчитан, только если выборка попала в нижнюю четверть. Треугольник там четверть периода, поэтому при четырёх выборках
    // на период и меньше часть подъёмов пропадает. Спад без гистерезиса не пропадёт, пока в каждую половину периода попадает выборка.
    // Шум даёт лишние спады, только когда у середины несколько выборок подряд, поэтому спадам верим, где на период их меньше пяти.
    const int mid = (lo + hi) / 2, low = mid - (hi - lo) / 4;
    bool armed = false;
    uint32_t edges = 0;
    struct Plain { uint32_t falls = 0; int64_t highQ8 = 0; } plain, atFirst, atLast;   // без гистерезиса: спады и время выше середины
    int64_t plainUpQ8 = 0;
    int64_t firstQ8 = 0, lastQ8 = 0, upQ8 = 0, downQ8 = 0, highQ8 = 0, highAtLast = 0;
    bool high = false;
    int prev = r.q4(i0);
    PeakEdges rise, fall;
    uint32_t wide = 0;                                    // точек Peak, в которые попала большая часть волны
    for (uint32_t i = i0 + 1; i < i1; ++i) {
        breathe(i);
        if (pairs) {
            int p, q;
            r.span(i, p, q);
            wide += (q - p) * 2 > hi - lo;
            rise.add(i, q, p, mid, low, highQ8);
            fall.add(i, -p, -q, -mid, low - 2 * mid, highQ8);
            // Какая часть точки выше середины: внутри точки волну считаем прямой.
            highQ8 += p >= mid ? 256 : q <= mid ? 0 : ((q - mid) << 8) / (q - p);
            continue;
        }
        const int c = r.q4(i);
        if (c <= low) armed = true;
        if (prev >= mid && c < mid) {
            downQ8 = (int64_t(i - 1) << 8) + ((prev - mid) << 8) / (prev - c);
            ++plain.falls;
            plain.highQ8 += downQ8 - plainUpQ8;
        } else if (prev < mid && c >= mid) {
            plainUpQ8 = (int64_t(i - 1) << 8) + ((mid - prev) << 8) / (c - prev);
        }
        if (armed && c >= mid) {
            armed = false;
            const int64_t t = (int64_t(i - 1) << 8) + (c > prev ? ((mid - prev) << 8) / (c - prev) : 0);
            atLast = plain;
            if (edges++ == 0) { firstQ8 = t; atFirst = plain; }
            lastQ8 = upQ8 = t;
            highAtLast = highQ8;
            high = true;
        } else if (high && c <= low) {                    // конец импульса: где он пересёк середину
            high = false;
            highQ8 += downQ8 - upQ8;
        }
        prev = c;
    }
    if (pairs) {                                          // у импульсов виден только подъём, у провалов только спад
        const PeakEdges& e = fall.edges > rise.edges ? fall : rise;
        edges = e.edges;
        firstQ8 = e.first;
        lastQ8 = e.last;
        highAtLast = e.highAtLast - e.highAtFirst;
    }
    // Точка шире половины волны: частота по таким точкам была бы выдуманной.
    if (edges >= 2 && lastQ8 > firstQ8 && wide * 4 < n) {
        const uint64_t span = uint64_t(lastQ8 - firstQ8);
        m.periodic = true;
        const uint32_t falls = atLast.falls - atFirst.falls;
        if (falls > edges - 1 && uint64_t(falls) * 5 * 256 > span) {
            edges = falls + 1;
            highAtLast = atLast.highQ8 - atFirst.highQ8;
        }
        const uint64_t cyc = span * r.period;             // Q8
        const uint64_t num = uint64_t(edges - 1) * hal::kCpuHz * 256;
        m.freqMilliHz = num / cyc * 1000 + num % cyc * 1000 / cyc;
        static_assert(hal::kCpuHz == 120'000'000);         // 10^12 / 120 МГц / 256 = 3125 / 96
        m.periodPs = std::max<uint64_t>(1, cyc * 3125 / 96 / (edges - 1));
        m.dutyPermille = uint16_t(std::min<uint64_t>(1000, (uint64_t(highAtLast) * 1000 + span / 2) / span));
    }
    return m;
}

static void popupColumn(uint16_t* plot, const Popup& p, int x, const Theme& t) {
    constexpr int kTop = (kPlotH - Popup::kH) / 2, kRadius = 4;
    if (x < p.x || x >= p.x + p.w) return;
    if (p.small) {
        hal::spent(1500);
        const int edge = std::min(x - p.x, p.x + p.w - 1 - x);
        const int cut = edge == 0 ? 3 : edge < 3 ? 1 : 0;
        std::fill(plot + Popup::kSmallTop + cut, plot + Popup::kSmallTop + Popup::kSmallH - cut, p.color);
        int left = p.x + Popup::kSmallMargin;
        const auto write = [&](const char* s) {
            textColumn(plot, 0, kPlotH, x, {int16_t(left), int16_t(Popup::kSmallTop + (Popup::kSmallH - fontH(Font::Big)) / 2), Font::Big, t.focusText, s});
            left += textW(s, Font::Big);
        };
        if (*p.caption) { write(p.caption); write(Popup::kColon); }
        write(p.value);
        return;
    }
    hal::spent(8300);
    const int edge = std::min(x - p.x, p.x + p.w - 1 - x);
    const int cut = edge < kRadius ? (kRadius - edge) * (kRadius - edge) / kRadius : 0;
    const int line = edge < kRadius ? 2 : 1;               // на скруглении рамка толще, иначе в ней были бы дыры
    const uint16_t fill = blend(t.bg, t.plaque, 20);
    for (int r = cut; r < Popup::kH - cut; ++r)
        plot[kTop + r] = edge == 0 || r < cut + line || r >= Popup::kH - cut - line ? p.color : fill;
    auto centered = [&](const char* s, int cell) { return p.x + (p.w - textW(s, Font::Small) / fontW(Font::Small) * cell) / 2; };
    stretchedColumn(plot, 0, kPlotH, x, centered(p.caption, Popup::kCaption), kTop + 5, Popup::kCaption, t.plaqueText, p.caption);
    stretchedColumn(plot, 0, kPlotH, x, centered(p.value, Popup::kValue), kTop + 4 + 2 * Popup::kCaption, Popup::kValue, p.color, p.value);
}

void Box::add(const Box& b) {
    if (b.x0 == b.x1) return;
    if (x0 == x1) { *this = b; return; }
    x0 = std::min(x0, b.x0);
    x1 = std::max(x1, b.x1);
    y0 = std::min(y0, b.y0);
    y1 = std::max(y1, b.y1);
}

struct Print {
    uint32_t h = 2166136261u;
    void add(uint32_t v) { h = (h ^ v) * 16777619u; h ^= h >> 15; }
    void word(const char* t) { do add(uint8_t(*t)); while (*t++); }
    void text(const TextItem& t) {
        add(uint32_t(t.x) << 16 | uint16_t(t.y));
        add(uint32_t(t.font) << 16 | t.color);
        word(t.text);
    }
};

uint32_t cornerPart(const Scene& s, Box& place) {
    Print p;
    place = {};
    for (int i = s.texts - s.corners; i < s.texts; ++i) {
        const TextItem& t = s.text[i];
        p.text(t);
        const int y = t.y - kFieldY;                       // фон приглушён на столбец шире букв с каждой стороны
        place.add({int16_t(t.x - 1), int16_t(t.x + textW(t.text, t.font) + 1), uint8_t(y), uint8_t(y + fontH(t.font))});
    }
    if (s.popup && s.popup->small) {
        const Popup& plate = *s.popup;
        p.word(plate.caption);
        p.word(plate.value);
        constexpr int kTop = Popup::kSmallTop - 1;         // строка 0 поля идёт сразу за рамкой
        place.add({int16_t(plate.x), int16_t(plate.x + plate.w), uint8_t(kTop), uint8_t(kTop + Popup::kSmallH)});
    }
    return p.h ? p.h : 1;
}

uint32_t stillPart(const Scene& s, int end) {
    Print p;
    const auto add = [&p](uint32_t v) { p.add(v); };
    const auto word = [&p](const char* t) { p.word(t); };
    for (const int v : {end, int(s.grid), s.groundY, s.seenTop, s.seenBottom, s.levelY, s.trigX, s.widthX, int(s.widthActive), int(s.levelActive) | int(s.positionActive) << 1 | int(s.cursors) << 2,
                        s.cursorActive, s.texts - s.corners}) add(uint32_t(v));
    add(uint32_t(reinterpret_cast<uintptr_t>(s.theme)));
    if (s.cursors) for (int i = 0; i < 2; ++i) { add(uint32_t(s.cursorX[i])); add(uint32_t(s.cursorY[i])); }
    for (int i = 0; i < s.texts - s.corners; ++i) p.text(s.text[i]);
    const bool window = s.popup && !s.popup->small;         // плашка учтена в cornerPart
    add(window);
    if (window) {
        for (const int v : {s.popup->x, s.popup->w, int(s.popup->color)}) add(uint32_t(v));
        word(s.popup->caption);
        word(s.popup->value);
    }
    add(s.ref != nullptr);
    if (s.ref) {
        for (const int v : {int(s.refStep), int(s.refStep >> 32), int(s.refScale.pxPerCodeQ12), s.refScale.ground, s.refScale.groundY, s.time.trigX, s.ref->trigX}) add(uint32_t(v));
        for (const Column c : s.ref->col) add(uint32_t(c.lo) << 16 | c.hi);
        hal::spent(kWaveW * 10);
    }
    return p.h ? p.h : 1;
}

void drawField(const Scene& s, int from, int to, Painted* was, bool only) {
    const Theme& t = *s.theme;
    uint16_t plot[kPlotH];
    uint8_t alpha[kWaveH], levels[16];
    if (s.map) s.map->alphas(levels);
    const uint16_t veil = blend(t.bg, t.muted, 7);        // чего АЦП не видит
    for (int sx = from; sx < to; ++sx) {
        const int x = sx - kFieldX;
        const bool side = x < 0 || x >= kWaveW;
        if (side && only) continue;                       // на полях луча не бывает
        uint16_t* const buf = plot + 1;                   // строка 0 поля

        // Сначала узнаём, где пройдёт луч: от этого зависит, какие строки собирать.
        Rows beam;
        Column c;
        bool line = false;
        const int spread = s.view && s.view->dot ? s.view->dot - 1 : 0;   // крупная точка заходит в соседние столбцы
        const auto dotPen = [&](int i) { return !spread ? 16 : i == x ? 24 : 14; };
        if (side) {
        } else if (s.map) {
            beam = s.map->lit(x);
        } else if (s.dwell) {
            if (!dwellColumn(*s.dwell, s.time, s, x, alpha, &beam)) beam = {};
        } else if (s.view && s.view->dot) {
            for (int i = std::max(x - spread, 0); i <= std::min(x + spread, kWaveW - 1); ++i)
                if (const Column d = s.view->col[i]; d.lo <= d.hi) beam.add(strokeRows(s, d, dotPen(i)));
        } else if (s.view && joined(*s.view, x, c)) {
            line = true;
            beam = strokeRows(s, c, kPen);
        }
        int r0 = -1, r1 = kWaveH;                         // строки, которые выводим, вместе с рамкой
        if (was && !side) {
            Rows both = beam;
            if (only && was->top[x] <= was->bottom[x]) both.add({was->top[x], was->bottom[x]});
            was->top[x] = uint8_t(beam.empty() ? 1 : beam.top);
            was->bottom[x] = uint8_t(beam.empty() ? 0 : beam.bottom);
            if (only) {
                if (sx >= s.patch.x0 && sx < s.patch.x1) both.add({s.patch.y0, s.patch.y1 - 1});
                if (both.empty()) continue;
                r0 = both.top;
                r1 = both.bottom;
            }
        }
        const int a = std::max(r0, 0), b = std::min(r1, kWaveH - 1);
        // Весь столбец вместе с выводом 12 200 тактов, измерено на приборе. Доли постоянной части и строк оценены.
        hal::spent(uint32_t(900 + 27 * (r1 - r0 + 1) + 20 * (std::max(0, std::min(b + 1, s.seenTop) - a) + std::max(0, b + 1 - std::max(a, s.seenBottom)))));
        // Каждая step-я строка от first.
        const auto dots = [&](int first, int step, uint16_t color) {
            for (int r = first >= a ? first : first + (a - first + step - 1) / step * step; r <= b; r += step) buf[r] = color;
        };
        const auto dot = [&](int r, uint16_t color) { if (r >= a && r <= b) buf[r] = color; };
        if (side) {
            const bool frame = x == -1 || x == kWaveW;
            std::fill(plot, plot + kPlotH, frame ? t.frame : t.bar);
            // Метки: слева ноль вольт, справа уровень триггера. Остриём к полю.
            const bool left = x < 0;
            const int tip = left ? -2 - x : x - kWaveW - 1;       // 0 у рамки, 7 у края экрана
            const int row = std::clamp(left ? s.groundY : s.levelY, 0, kWaveH - 1);
            const int half = std::min(tip, 5);
            const uint16_t color = left ? (s.positionActive ? t.focus : t.ground) : (s.levelActive ? t.focus : t.trigger);
            if (tip >= 0 && tip < 8)
                for (int d = -half; d <= half; ++d)
                    if (row + d >= -1 && row + d <= kWaveH) buf[row + d] = color;
        } else {
            std::fill(buf + r0, buf + r1 + 1, t.bg);
            if (r0 < 0) plot[0] = t.frame;
            if (r1 >= kWaveH) plot[kPlotH - 1] = t.frame;
            if (s.grid != Grid::Off) {
                const bool axis = x == kWaveW / 2;
                const bool nearAxis = x >= kWaveW / 2 - 2 && x <= kWaveW / 2 + 2;
                if (s.grid == Grid::Full) {
                    if (x % kDivX == 0) dots(5, 5, t.grid);
                    if (x % 6 == 0) dots(kDivY, kDivY, t.grid);
                }
                if (axis) dots(0, 1, t.axis);
                if (nearAxis) dots(5, 5, t.axis);
                dot(kWaveH / 2, t.axis);
                if (x % 6 == 0) for (int d = -2; d <= 2; ++d) dot(kWaveH / 2 + d, t.axis);
            }
            for (int r = a; r <= std::min(b, s.seenTop - 1); ++r) buf[r] = blend(buf[r], veil, 24);
            for (int r = std::max(a, s.seenBottom); r <= b; ++r) buf[r] = blend(buf[r], veil, 24);
            if (s.levelY >= a && s.levelY <= b && x % 6 < 3)
                buf[s.levelY] = blend(buf[s.levelY], t.trigger, s.levelActive ? kOpaque : 18);
            if (s.trigX >= 0 && s.trigX < kWaveW) {
                if (x == s.trigX) for (int r = (a + 1) & ~1; r <= b; r += 2) buf[r] = blend(buf[r], t.trigger, 14);
                const int off = x > s.trigX ? x - s.trigX : s.trigX - x;
                for (int r = a; r < std::min(7 - off, b + 1); ++r) buf[r] = s.positionActive ? t.focus : t.trigger;
            }
            // Импульс кончается в точке срабатывания, поэтому граница ширины стоит левее неё. Начало импульса левее границы = длиннее.
            // Метка вверху: пустая половинка стрелки срабатывания, прямой край на границе, скос внутрь ширины.
            if (const int off = x - s.widthX; s.widthX >= 0 && off >= 0 && off <= 6) {
                const uint16_t color = s.widthActive ? t.focus : t.trigger;
                dot(0, color);
                dot(6 - off, color);
                if (off == 0) for (int r = a; r <= std::min(6, b); ++r) buf[r] = color;
            }
            if (s.widthActive && s.widthX != Scene::kNoWidth) {
                if (x == s.widthX) for (int r = a; r <= b; ++r) buf[r] = t.focus;
                if (s.widthX < 0 && x < 5) for (int d = -x; d <= x; ++d) dot(s.levelY + d, t.focus);   // граница за полем: стрелка туда
            }
            Column q;
            if (s.ref && s.ref->column(x, s.refStep, s.time.trigX, q)) {
                hal::spent(600);
                if (Column p; x > 0 && s.ref->column(x - 1, s.refStep, s.time.trigX, p)) join(q, p);
                stroke(buf, s.refScale, q, kPen, t.ref, true, a, b);
            }
            const uint16_t color = s.dimmed ? t.traceDim : t.trace;
            if (s.map) {
                hal::spent(uint32_t(beam.bottom - beam.top + 1) * 8);
                for (int r = beam.top; r <= beam.bottom; ++r)
                    if (const int l = s.map->level(x, r)) buf[r] = blend(buf[r], t.trace, levels[l]);
            } else if (s.dwell) {
                for (int r = beam.top; r <= beam.bottom; ++r) if (alpha[r]) buf[r] = blend(buf[r], t.trace, alpha[r]);
            } else if (line) {
                stroke(buf, s, c, kPen, color, s.ref, a, b);
            } else if (s.view && s.view->dot) {
                for (int i = std::max(x - spread, 0); i <= std::min(x + spread, kWaveW - 1); ++i)
                    if (const Column d = s.view->col[i]; d.lo <= d.hi) stroke(buf, s, d, dotPen(i), color, s.ref, a, b);
            }
            if (s.cursors) {
                for (int k = 0; k < 2; ++k) {
                    if (x == s.cursorX[k]) for (int r = a; r <= b; ++r) if (s.cursorActive == k || r % 4 < 2) buf[r] = t.cursor;
                    if (s.cursorActive == k + 2 || x % 4 < 2) dot(s.cursorY[k], t.cursor);
                }
            }
        }
        const int y0 = kPlotY + 1 + r0, h = r1 - r0 + 1;  // что выводим, в строках экрана
        for (int i = 0; i < s.texts; ++i) {
            const TextItem& it = s.text[i];
            if (it.y >= y0 + h || it.y + fontH(it.font) <= y0) continue;
            if (sx < it.x - 1 || sx > it.x + textW(it.text, it.font)) continue;
            // Слегка приглушаем то, что под текстом: показания читаются и поверх луча.
            hal::spent(800);
            for (int y = std::max<int>(it.y, y0); y < std::min(it.y + fontH(it.font), y0 + h); ++y) plot[y - kPlotY] = blend(plot[y - kPlotY], t.bg, 17);
            textColumn(buf + r0, y0, h, sx, it);
        }
        if (s.popup) popupColumn(plot, *s.popup, sx, t);
        hal::blit(sx, y0, 1, h, buf + r0);
        feedWhileDrawing();                               // столбец с текстом рисуется до 0,2 мс
    }
}

}  // namespace dso
