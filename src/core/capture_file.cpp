#include "core/capture_file.hpp"

#include <algorithm>
#include <cstring>

#include "core/crc.hpp"
#include "core/deflate.hpp"
#include "core/scales.hpp"

namespace dso {
namespace {
constexpr uint32_t kHeader = 64, kBlock = 4096;
constexpr uint8_t kMagic[5] = {'D', 'S', 'O', 'R', 1};    // последний байт: версия формата
constexpr uint32_t planes(Store s) { return s == Store::Peak || s == Store::Hd ? 2 : 1; }

template <class T> void put(uint8_t* h, uint32_t at, T v) {
    for (uint32_t i = 0; i < sizeof v; ++i) h[at + i] = uint8_t(uint64_t(v) >> (8 * i));
}
template <class T> T get(const uint8_t* h, uint32_t at) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < sizeof(T); ++i) v |= uint64_t(h[at + i]) << (8 * i);
    return T(v);
}

void encode(const CaptureInfo& c, uint8_t* h) {
    std::memset(h, 0, kHeader);
    std::memcpy(h, kMagic, sizeof kMagic);
    h[5] = uint8_t(c.rec.store);
    h[6] = uint8_t(c.rec.triggered | c.x10 << 1 | c.ac << 2);
    h[7] = uint8_t(c.gain);
    put(h, 8, c.rec.length);
    put(h, 12, c.rec.period);
    put(h, 16, c.rec.basePeriod);
    put(h, 20, uint32_t(hal::kCpuHz));
    put(h, 24, c.rec.trigQ16);
    put(h, 32, c.rec.lost);
    put(h, 36, c.uvPerCode);
    put(h, 40, int16_t(c.ground));
    put(h, 42, int16_t(c.groundPx));
    put(h, 44, int32_t(c.trigX));
    put(h, 48, c.levelUv);
    h[52] = uint8_t(c.tb);
    h[53] = uint8_t(c.range);
    h[54] = c.type;
    h[55] = c.cond;
    put(h, 56, c.widthNs);
}

// Номера уходят в таблицы и размеры буферов без проверок, поэтому всё негодное отвергаем здесь.
bool decode(const uint8_t* h, CaptureInfo& c) {
    if (std::memcmp(h, kMagic, sizeof kMagic) || h[5] > uint8_t(Store::Hd) || get<uint32_t>(h, 20) != hal::kCpuHz) return false;
    Record r;
    r.store = Store(h[5]);
    r.triggered = h[6] & 1;
    r.length = get<uint32_t>(h, 8);
    r.period = get<uint32_t>(h, 12);
    r.basePeriod = get<uint32_t>(h, 16);
    r.trigQ16 = get<int64_t>(h, 24);
    r.lost = get<uint32_t>(h, 32);
    r.capacity = storeCapacity(r.store);
    c.x10 = h[6] & 2;
    c.ac = h[6] & 4;
    c.gain = h[7];
    c.uvPerCode = get<int32_t>(h, 36);
    c.ground = get<int16_t>(h, 40);
    c.groundPx = get<int16_t>(h, 42);
    c.trigX = get<int32_t>(h, 44);
    c.levelUv = get<int32_t>(h, 48);
    c.tb = int8_t(h[52]);                                 // 255 = 100 нс/дел
    c.range = h[53];
    c.type = h[54];
    c.cond = h[55];
    c.widthNs = get<uint32_t>(h, 56);
    c.rec = r;
    if (r.length < 2 || r.length > r.capacity || !r.basePeriod || r.period < r.basePeriod || r.period > 1u << 30 ||
        r.trigQ16 < -65536 || r.trigQ16 > int64_t(r.length + 1) << 16) return false;
    if (c.tb < kFastest || c.tb >= kTimebases || c.range >= kRangeCount || c.gain > 4 || c.uvPerCode < 1 || c.ground < -255 || c.ground > 510 ||
        c.groundPx < -95 || c.groundPx > 95) return false;
    return (windowCycles(c.tb) << 16) / kWaveW / r.period >= 512;     // иначе на пиксель не придётся и доли точки
}

// Содержимое до сжатия: заголовок, затем разности соседних точек. Они мельче самих значений,
// поэтому сжимаются. Две половины Peak и HD идут одна за другой, у каждой своё распределение.
struct Payload {
    const uint8_t* header;
    const Record& r;
    uint8_t operator()(uint32_t k) const {
        if (k < kHeader) return header[k];
        k -= kHeader;
        const bool second = k >= r.length;
        const uint32_t i = second ? k - r.length : k;
        int lo, hi, was = 0, unused;
        r.span(i, lo, hi);
        if (r.store == Store::Peak && second) return uint8_t((hi - lo) / 16);
        if (i) r.span(i - 1, was, unused);
        if (r.store != Store::Hd) return uint8_t((lo - was) / 16);
        return uint8_t(uint32_t(lo - was) >> (second ? 8 : 0));
    }
};

struct Loader {
    CaptureInfo* info;
    bool* spoiled;
    uint32_t k = 0, crc = 0;
    int last = 0;
    uint8_t header[kHeader];

    static bool take(void* ctx, uint8_t b) { return static_cast<Loader*>(ctx)->put(b); }
    uint32_t total() const { return kHeader + info->rec.length * planes(info->rec.store); }
    bool put(uint8_t b) {
        crc = crc32(&b, 1, crc);
        if (k < kHeader) {
            header[k++] = b;
            return k < kHeader || decode(header, *info);
        }
        if (k >= total()) return false;
        *spoiled = true;
        const Record& r = info->rec;
        uint32_t i = k++ - kHeader;
        const bool second = i >= r.length;
        if (second) i -= r.length;
        if (i == 0) last = 0;
        uint16_t* const words = hal::ring + hal::kSmallRing;
        switch (r.store) {
            case Store::Raw: last += b; hal::ring[i] = encodeRaw(uint8_t(last)); break;
            case Store::Packed: last += b; hal::store()[i] = uint8_t(last); break;
            case Store::Peak:
                if (second) { hal::store()[2 * i + 1] = uint8_t(hal::store()[2 * i] + b); break; }
                last += b;
                hal::store()[2 * i] = uint8_t(last);
                break;
            case Store::Hd:
                if (!second) { words[i] = b; break; }     // младшие байты ждут старших
                last = (last + (words[i] | b << 8)) & 0xFFFF;
                words[i] = uint16_t(std::min(last, 255 * 16));
                break;
        }
        return true;
    }
};
}  // namespace

void saveCapture(FileWriter& out, const CaptureInfo& c, uint32_t number) {
    uint8_t h[kHeader];
    encode(c, h);
    const Payload bytes{h, c.rec};
    const uint32_t total = kHeader + c.rec.length * planes(c.rec.store);
    const uint8_t gz[10] = {0x1F, 0x8B, 8, 8, 0, 0, 0, 0, 0, 0xFF};
    out.put(gz, sizeof gz);
    char name[24];
    char* const end = put(si(put(name, "dso"), int64_t(number), 0, ""), ".raw");
    out.put(name, uint32_t(end - name) + 1);
    Deflate z(out);
    for (uint32_t at = 0; at < total;) {
        // Граница блоков совпадает с границей половин: таблицы кодов у них разные.
        const uint32_t half = kHeader + c.rec.length, stop = at < half ? half : total;
        const uint32_t to = std::min(stop, at + kBlock);
        hal::spent((to - at) * 500);
        z.block(bytes, 0, at, to, 0, to == total);
        at = to;
    }
    z.finish();
    uint32_t crc = 0;
    for (uint32_t k = 0; k < total; ++k) { const uint8_t b = bytes(k); crc = crc32(&b, 1, crc); }
    out.le32(crc);
    out.le32(total);
}

bool loadCapture(FileReader& in, CaptureInfo& c, bool& spoiled) {
    spoiled = false;
    in.seek(0);
    uint8_t h[10];
    for (uint8_t& b : h) b = uint8_t(in.get());
    if (h[0] != 0x1F || h[1] != 0x8B || h[2] != 8 || (h[3] & ~8)) return false;
    if (h[3] & 8) for (int b; (b = in.get()) != 0;) if (b < 0) return false;
    Loader l{.info = &c, .spoiled = &spoiled, .header = {}};
    if (!inflate(in, Loader::take, &l) || l.k < kHeader || l.k != l.total()) return false;
    const uint32_t crc = in.le32(), size = in.le32();
    return crc == l.crc && size == l.k;
}

}  // namespace dso
