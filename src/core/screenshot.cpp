#include "core/screenshot.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "core/acquisition.hpp"
#include "core/crc.hpp"
#include "core/deflate.hpp"
#include "core/remote.hpp"

namespace dso {
namespace {
constexpr int kW = 320, kH = 240, kRow = kW + 1;          // строка PNG: байт фильтра и точки
static_assert(kRow == int(Deflate::kUp));
constexpr uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};

// Цвета экрана по возрастанию. Больше 256 не бывает почти никогда, лишние заменяет ближайший.
struct Palette {
    uint16_t* color;
    int n = 0;
    int find(uint16_t c) const { return int(std::lower_bound(color, color + n, c) - color); }
    void add(uint16_t c) {
        const int i = find(c);
        if ((i < n && color[i] == c) || n == 256) return;
        std::memmove(color + i + 1, color + i, size_t(n - i) * 2);
        color[i] = c;
        ++n;
    }
    uint8_t index(uint16_t c) const {
        const int i = find(c);
        if (i < n && color[i] == c) return uint8_t(i);
        int best = 0, least = 1 << 30;
        for (int k = 0; k < n; ++k) {
            const int d = std::abs((c >> 11) - (color[k] >> 11)) * 2 + std::abs((c >> 5 & 63) - (color[k] >> 5 & 63)) +
                          std::abs((c & 31) - (color[k] & 31)) * 2;
            if (d < least) { least = d; best = k; }
        }
        return uint8_t(best);
    }
};

struct Strip {                                            // куда попадает нарисованное
    Palette palette;
    uint8_t* rows = nullptr;                              // nullptr: пока только собираем цвета
    int y0 = 0, y1 = kH;
} strip;

bool tap(int x, int y, int w, int h, const uint16_t* px, uint16_t color) {
    uint16_t was = 0;
    int index = -1;
    for (int r = std::max(y, strip.y0); r < std::min(y + h, strip.y1); ++r) {
        if (!px && !strip.rows) { strip.palette.add(color); break; }
        uint8_t* const to = strip.rows ? strip.rows + (r - strip.y0) * kRow + 1 + x : nullptr;
        for (int c = 0; c < w; ++c) {
            const uint16_t v = px ? px[(r - y) * w + c] : color;
            if (index < 0 || v != was) {
                was = v;
                index = 0;
                if (to) index = strip.palette.index(v); else strip.palette.add(v);
            }
            if (to) to[c] = uint8_t(index);
        }
    }
    return true;                                          // на сам экран не выводить
}

struct Crc {                                              // сумма блока PNG, по байту
    FileWriter& out;
    uint32_t v = 0;
    void put(uint8_t b) { v = crc32(&b, 1, v); out.put(b); }
};
void chunk(FileWriter& out, const char* type, const uint8_t* d, uint32_t n) {
    out.be32(n);
    Crc c{out};
    for (int i = 0; i < 4; ++i) c.put(uint8_t(type[i]));
    for (uint32_t i = 0; i < n; ++i) c.put(d[i]);
    out.be32(c.v);
}
}  // namespace

void saveScreen(FileWriter& out, uint8_t* scratch, uint32_t bytes, uint16_t background,
                void (*draw)(void* ctx, int y0, int y1), void* ctx) {
    strip = {};
    strip.palette.color = reinterpret_cast<uint16_t*>(scratch);
    uint8_t* const above = scratch + 512;                 // строка над полосой, за ней сама полоса
    const int most = std::min(24, int((bytes - 512) / kRow) - 1);
    strip.palette.add(background);
    hal::tap = tap;
    draw(ctx, 0, kH);

    out.put(kSignature, 8);
    const uint8_t head[13] = {0, 0, kW >> 8, kW & 255, 0, 0, 0, kH, 8, 3, 0, 0, 0};   // 8 бит, палитра
    chunk(out, "IHDR", head, sizeof head);
    out.be32(uint32_t(strip.palette.n) * 3);
    Crc plte{out};
    for (char c : {'P', 'L', 'T', 'E'}) plte.put(uint8_t(c));
    for (int i = 0; i < strip.palette.n; ++i) {
        const uint16_t c = strip.palette.color[i];
        const int r = c >> 11, g = c >> 5 & 63, b = c & 31;
        plte.put(uint8_t(r << 3 | r >> 2));
        plte.put(uint8_t(g << 2 | g >> 4));
        plte.put(uint8_t(b << 3 | b >> 2));
    }
    out.be32(plte.v);

    // Длина сжатых данных станет известна в конце: оставляем под неё FF и допишем поверх.
    const uint32_t lengthAt = out.size();
    out.be32(0xFFFFFFFF);
    out.put("IDAT", 4);
    out.put(0x78);
    out.put(0x01);
    Deflate z(out);
    uint32_t a = 1, b = 0;                                // Adler-32
    strip.rows = above + kRow;
    for (int y = 0; y < kH;) {
        const int n = std::min(most, kH - y);
        strip.y0 = y;
        strip.y1 = y + n;
        for (int r = 0; r < n; ++r) {
            strip.rows[r * kRow] = 0;                     // фильтр «без изменений»
            std::memset(strip.rows + r * kRow + 1, strip.palette.index(background), kW);
        }
        hal::tap = tap;
        draw(ctx, y, y + n);
        hal::tap = nullptr;
        remote::pollKeys();                               // часы для ПК не должны стоять
        for (int i = 0; i < n * kRow; ++i) { a = (a + strip.rows[i]) % 65521; b = (b + a) % 65521; }
        hal::spent(uint32_t(n * kRow) * 120);
        z.block([above](uint32_t i) { return above[i]; }, y ? 0 : kRow, kRow, uint32_t(n + 1) * kRow, kRow, y + n == kH);
        std::memcpy(above, above + n * kRow, kRow);
        y += n;
    }
    z.finish();
    out.be32(b << 16 | a);
    const uint32_t n = out.size() - lengthAt - 8;
    const uint8_t length[4] = {uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
    out.be32(0xFFFFFFFF);                                 // и сумма: её считаем по уже записанному
    out.patch(lengthAt, length, 4);
    out.sum(lengthAt + 4, n + 4, lengthAt + 8 + n);
    chunk(out, "IEND", nullptr, 0);
}

// ---------------------------------------------------------------- просмотр

namespace {
struct Viewer {
    uint16_t color[256];
    uint16_t px[32];
    int x = -1, y = 0;                                    // -1: ждём байт фильтра
    static bool take(void* ctx, uint8_t b) { return static_cast<Viewer*>(ctx)->put(b); }
    bool put(uint8_t b) {
        if (y >= kH) return false;
        if (x < 0) { x = 0; return b == 0; }
        px[x % 32] = color[b];
        if (++x % 32 == 0) hal::blit(x - 32, y, 32, 1, px);
        if (x == kW) {
            x = -1;
            ++y;
            if (files::feed) files::feed->poll();
        }
        return true;
    }
};
}  // namespace

bool showPicture(FileReader& in) {
    in.seek(0);
    for (uint8_t s : kSignature) if (in.get() != s) return false;
    Viewer v{.color = {}, .px = {}};
    for (uint32_t at = 8; at + 12 <= in.size();) {
        in.seek(at);
        const uint32_t n = in.be32(), type = in.be32();
        if (n > in.size()) return false;
        if (type == 0x49484452) {                         // IHDR: только наш размер, 8 бит с палитрой
            if (in.be32() != uint32_t(kW) || in.be32() != uint32_t(kH) || in.get() != 8 || in.get() != 3) return false;
        } else if (type == 0x504C5445) {                  // PLTE
            for (uint32_t i = 0; i < n / 3 && i < 256; ++i) {
                const int r = in.get(), g = in.get(), b = in.get();
                v.color[i] = uint16_t((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
            }
        } else if (type == 0x49444154) {                  // IDAT
            in.get();
            in.get();
            return inflate(in, Viewer::take, &v) && v.y == kH;
        }
        at += n + 12;
    }
    return false;
}

}  // namespace dso
