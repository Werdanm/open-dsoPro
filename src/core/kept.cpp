#include "core/kept.hpp"

#include <algorithm>
#include <cstring>

namespace dso {

void Kept::keep(const Record& r, uint64_t sppQ16, int trigX, bool averaging) {
    clear();
    const uint32_t room = averaging ? kBesideAverage : kBytes;
    // По краям ещё по четыре точки: по ним кривая доходит до края экрана.
    const int64_t left = (r.trigQ16 - int64_t(trigX) * int64_t(sppQ16)) >> 16;
    int64_t from = std::clamp<int64_t>(left - 4, 0, r.length);
    int64_t to = std::clamp<int64_t>(left + int64_t(sppQ16 * kWaveW >> 16) + 5, 0, r.length);
    if (from >= to) return;
    const bool twoBytes = r.store == Store::Peak || r.store == Store::Hd;
    const int64_t deep = std::min(std::min(kDeep, room / (twoBytes ? 2 : 1)), r.length);
    if (to - from < deep) {
        from = std::max<int64_t>(0, from - (deep - (to - from)) / 2);
        to = std::min<int64_t>(r.length, from + deep);
        from = to - deep;
    }
    const uint32_t n = uint32_t(to - from), first = uint32_t(from);

    Record k = r;
    k.first = k.start = 0;
    uint32_t group = 1;
    if (r.store == Store::Raw) k.store = Store::Packed;
    if (n * (twoBytes ? 2 : 1) > room) {
        if (!twoBytes) k.store = Store::Peak;
        group = (n * 2 + room - 1) / room;
    }
    k.length = (n + group - 1) / group;
    k.capacity = storeCapacity(k.store);
    k.period = r.period * group;
    // Точка из нескольких прежних стоит в их середине.
    k.trigQ16 = (r.trigQ16 - (from << 16) - int64_t(group - 1) * 32768) / int64_t(group);
    if (r.trigQ16 == to << 16) k.trigQ16 = int64_t(k.length) << 16;   // конец ленты остаётся концом

    uint8_t* const out = tail();
    hal::spent(n * (twoBytes ? 40 : 18));
    // Всё это время прибор не ждёт событие. Точки в один байт, а таких в окне до 20 тысяч, читаем напрямую, без Record::span().
    const auto bytes = [&](auto code) {
        uint32_t at = r.start + first;
        if (at >= r.capacity) at -= r.capacity;
        const auto next = [&] { const int c = code(at); if (++at == r.capacity) at = 0; return c; };
        if (group == 1) {
            for (uint32_t i = 0; i < n; ++i) out[i] = uint8_t(next());
            return;
        }
        for (uint32_t left = n, i = 0; left; ++i) {
            const uint32_t count = std::min(group, left);
            left -= count;
            int lo = 255, hi = 0;
            for (uint32_t j = 0; j < count; ++j) {
                const int c = next();
                if (c < lo) lo = c;
                if (c > hi) hi = c;
            }
            out[2 * i] = uint8_t(lo);
            out[2 * i + 1] = uint8_t(hi);
        }
    };
    if (r.store == Store::Raw) {
        bytes([in = hal::ring](uint32_t at) { return int(decode(in[at])); });
    } else if (r.store == Store::Packed) {
        bytes([in = hal::store()](uint32_t at) { return int(in[at]); });
    } else {
        uint16_t* const words = reinterpret_cast<uint16_t*>(out);
        for (uint32_t i = 0, at = first; i < k.length; ++i) {
            const uint32_t count = std::min(group, uint32_t(to) - at);
            int lo = 255 * 16, hi = 0, sum = 0;
            for (uint32_t j = 0; j < count; ++j, ++at) {
                int a, b;
                r.span(at, a, b);
                lo = std::min(lo, a);
                hi = std::max(hi, b);
                sum += a;
            }
            if (k.store == Store::Hd) words[i] = uint16_t(sum / int(count));
            else { out[2 * i] = uint8_t(lo / 16); out[2 * i + 1] = uint8_t(hi / 16); }
        }
    }
    rec_ = k;
    wide_ = !averaging;
}

// Хвост лежит сразу за хранилищем, поэтому для чтения это та же запись, только начинается за его концом.
Record Kept::peek() const {
    Record r = rec_;
    const uint32_t size = r.store == Store::Packed ? 1 : 2;
    r.start = hal::kStoreBytes / size;
    r.capacity = (hal::kStoreBytes + kBytes) / size;
    return r;
}

Record Kept::restore() {
    const Record r = rec_;
    std::memcpy(hal::store(), tail(), r.length * (r.store == Store::Packed ? 1 : 2));
    clear();
    return r;
}

}  // namespace dso
