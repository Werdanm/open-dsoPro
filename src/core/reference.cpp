#include "core/reference.hpp"

#include <algorithm>

namespace dso {
namespace {
bool some(Column c) { return c.lo <= c.hi; }
Column between(Column a, Column b, int f, int whole) {
    return {uint16_t(a.lo + (b.lo - a.lo) * f / whole), uint16_t(a.hi + (b.hi - a.hi) * f / whole)};
}
}  // namespace

bool Reference::take(const View& v) {
    int last = -1;
    if (std::none_of(v.col.begin(), v.col.end(), some)) return false;
    for (int x = 0; x < kWaveW; ++x) {
        col.set(x, v.col[x]);
        if (!some(col[x])) continue;
        // Отдельные точки соединяем: иначе на другой развёртке они разошлись бы.
        if (v.dot && last >= 0) for (int i = last + 1; i < x; ++i) col.set(i, between(col[last], col[x], i - last, x - last));
        last = x;
    }
    return on = true;
}

bool Reference::column(int x, int64_t step, int trig, Column& c) const {
    const int64_t a = (int64_t(trigX) << 16) + (x - trig) * step;
    c = {0xFFFF, 0};
    if (step >= 65536) {
        const int64_t from = std::max<int64_t>(a >> 16, 0), to = std::min<int64_t>((a + step - 1) >> 16, kWaveW - 1);
        for (int64_t i = from; i <= to; ++i) {
            if (!some(col[i])) continue;
            c.lo = std::min(c.lo, col[i].lo);
            c.hi = std::max(c.hi, col[i].hi);
        }
        return some(c);
    }
    const int64_t mid = a + step / 2 - 32768;             // между серединами столбцов по прямой
    if (mid < -32768 || mid >= (int64_t(kWaveW) << 16) - 32768) return false;
    const int64_t i = mid >> 16;
    const Column p = col[std::max<int64_t>(i, 0)], q = col[std::min<int64_t>(i + 1, kWaveW - 1)];
    if (!some(p) || !some(q)) return false;
    c = between(p, q, int(mid & 0xFFFF) >> 4, 4096);
    return true;
}

}  // namespace dso
