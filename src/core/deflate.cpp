#include "core/deflate.hpp"

#include <algorithm>
#include <cstring>

namespace dso {
namespace {
constexpr uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
struct Item { uint16_t key, symbol; };

// Длины кодов на месте (алгоритм Моффата и Катаяйнена): на входе частоты по возрастанию, на выходе длины.
void codeLengths(Item* a, int n) {
    if (n == 1) { a[0].key = 1; return; }
    a[0].key = uint16_t(a[0].key + a[1].key);
    int root = 0, leaf = 2;
    auto take = [&](int next, bool any) {
        if (leaf >= n || ((any || root < next) && a[root].key < a[leaf].key)) {
            const uint16_t k = a[root].key;
            a[root++].key = uint16_t(next);
            return k;
        }
        return a[leaf++].key;
    };
    for (int next = 1; next < n - 1; ++next) {
        const uint16_t x = take(next, true);
        a[next].key = x;
        const uint16_t y = take(next, false);
        a[next].key = uint16_t(x + y);
    }
    a[n - 2].key = 0;
    for (int i = n - 3; i >= 0; --i) a[i].key = uint16_t(a[a[i].key].key + 1);
    int open = 1, depth = 0, next = n - 1;
    root = n - 2;
    while (open > 0) {
        int used = 0;
        while (root >= 0 && a[root].key == depth) { ++used; --root; }
        while (open > used) { a[next--].key = uint16_t(depth); --open; }
        open = 2 * used;
        ++depth;
    }
}
}  // namespace

void Deflate::bits(uint32_t v, uint32_t n) {
    acc_ |= v << n_;
    n_ += n;
    while (n_ >= 8) { out_.put(uint8_t(acc_)); acc_ >>= 8; n_ -= 8; }
}

__attribute__((noinline)) void Deflate::build(uint16_t* code, uint8_t* len, uint32_t count, uint32_t limit) {
    Item a[kSymbols];
    int n = 0;
    for (uint32_t i = 0; i < count; ++i) {
        len[i] = 0;
        if (!code[i]) continue;
        int at = n++;
        for (; at > 0 && a[at - 1].key > code[i]; --at) a[at] = a[at - 1];
        a[at] = {code[i], uint16_t(i)};
    }
    if (!n) return;
    codeLengths(a, n);
    // Слишком длинные коды укорачиваем за счёт соседей, пока сумма 2^-длина снова не станет единицей.
    uint16_t many[17] = {};
    for (int i = 0; i < n; ++i) ++many[std::min<uint32_t>(a[i].key, limit)];
    if (n > 1) {
        uint32_t total = 0;
        for (uint32_t i = 1; i <= limit; ++i) total += uint32_t(many[i]) << (limit - i);
        for (; total > 1u << limit; --total) {
            --many[limit];
            for (uint32_t i = limit - 1; i; --i) if (many[i]) { --many[i]; many[i + 1] = uint16_t(many[i + 1] + 2); break; }
        }
    }
    for (uint32_t i = 1, at = uint32_t(n); i <= limit; ++i)
        for (uint32_t k = many[i]; k; --k) len[a[--at].symbol] = uint8_t(i);
    uint32_t next[17] = {}, c = 0;
    for (uint32_t i = 1; i <= limit; ++i) { c = (c + many[i - 1]) << 1; next[i] = c; }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t v = len[i] ? next[len[i]]++ : 0, r = 0;
        for (uint32_t k = len[i]; k; --k) { r = r << 1 | (v & 1); v >>= 1; }   // в потоке старший бит кода первый
        code[i] = uint16_t(r);
    }
}

// Заголовок блока: длины кодов, сами сжатые кодом Хаффмана с повторами.
__attribute__((noinline)) void Deflate::begin(Table& t, bool last) {
    build(t.code, t.len, kSymbols, 15);
    uint16_t code[19] = {};
    uint8_t len[19];
    constexpr uint32_t kAll = kSymbols + kDistances;
    auto at = [&](uint32_t i) -> uint32_t { return i < kSymbols ? t.len[i] : i == kSymbols || i == kAll - 1; };
    auto pack = [&](auto emit) {
        for (uint32_t i = 0; i < kAll;) {
            const uint32_t v = at(i);
            uint32_t run = 1;
            while (i + run < kAll && at(i + run) == v) ++run;
            if (v == 0 && run >= 11) { run = std::min<uint32_t>(run, 138); emit(18, run - 11, 7); }
            else if (v == 0 && run >= 3) emit(17, run - 3, 3);
            else if (i && at(i - 1) == v && run >= 3) { run = std::min<uint32_t>(run, 6); emit(16, run - 3, 2); }
            else { run = 1; emit(v, 0, 0); }
            i += run;
        }
    };
    pack([&](uint32_t s, uint32_t, uint32_t) { ++code[s]; });
    build(code, len, 19, 7);
    uint32_t n = 19;
    while (n > 4 && !len[kOrder[n - 1]]) --n;
    bits(last, 1);
    bits(2, 2);
    bits(kSymbols - 257, 5);
    bits(kDistances - 1, 5);
    bits(n - 4, 4);
    for (uint32_t i = 0; i < n; ++i) bits(len[kOrder[i]], 3);
    pack([&](uint32_t s, uint32_t extra, uint32_t more) { bits(code[s], len[s]); bits(extra, more); });
}

// ---------------------------------------------------------------- распаковка

namespace {
struct Codes { uint16_t* count; uint16_t* symbol; };

class Inflater {
public:
    Inflater(FileReader& in, bool (*put)(void*, uint8_t), void* ctx) : in_(in), put_(put), ctx_(ctx) {}
    bool run() {
        for (;;) {
            const uint32_t last = bits(1), type = bits(2);
            if (bad_) return false;
            if (type == 0) { if (!stored()) return false; }
            else if (type == 3 || !(type == 1 ? fixed() : dynamic()) || !body()) return false;
            if (last) return true;
        }
    }

private:
    uint32_t bits(uint32_t n) {
        while (n_ < n) {
            const int b = in_.get();
            if (b < 0) { bad_ = true; return 0; }
            acc_ |= uint32_t(b) << n_;
            n_ += 8;
        }
        const uint32_t v = acc_ & ((1u << n) - 1);
        acc_ >>= n;
        n_ -= n;
        return v;
    }
    bool out(uint8_t b) {
        window_[at_++ % sizeof window_] = b;
        return put_(ctx_, b);
    }
    bool stored() {
        acc_ = n_ = 0;
        const uint32_t n = bits(16), inv = bits(16);
        if (bad_ || n != (~inv & 0xFFFF)) return false;
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t b = uint8_t(bits(8));
            if (bad_ || !out(b)) return false;
        }
        return true;
    }
    // Возвращает, сколько кодов осталось незанятыми; меньше нуля = таблица невозможна.
    static int build(Codes c, const uint8_t* len, uint32_t n) {
        std::fill(c.count, c.count + 16, uint16_t(0));
        for (uint32_t i = 0; i < n; ++i) ++c.count[len[i]];
        int left = 1;
        uint16_t from[16];
        from[1] = 0;
        for (int i = 1; i < 16; ++i) {
            left = left * 2 - c.count[i];
            if (left < 0) return left;
            if (i < 15) from[i + 1] = uint16_t(from[i] + c.count[i]);
        }
        for (uint32_t i = 0; i < n; ++i) if (len[i]) c.symbol[from[len[i]]++] = uint16_t(i);
        return left;
    }
    int decode(Codes c) {
        int code = 0, first = 0, index = 0;
        for (int l = 1; l < 16; ++l) {
            code |= int(bits(1));
            if (bad_) return -1;
            const int n = c.count[l];
            if (code - n < first) return c.symbol[index + code - first];
            index += n;
            first = (first + n) << 1;
            code <<= 1;
        }
        return -1;
    }
    bool fixed() {
        uint8_t len[288];
        for (int i = 0; i < 288; ++i) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        build(lit_(), len, 288);
        std::fill(len, len + 30, uint8_t(5));
        build(dist_(), len, 30);
        return true;
    }
    __attribute__((noinline)) bool dynamic() {
        const uint32_t nl = bits(5) + 257, nd = bits(5) + 1, nc = bits(4) + 4;
        if (bad_ || nl > 286 || nd > 30) return false;
        uint8_t len[316] = {};
        for (uint32_t i = 0; i < nc; ++i) len[kOrder[i]] = uint8_t(bits(3));
        if (bad_ || build(lit_(), len, 19) != 0) return false;
        for (uint32_t i = 0; i < nl + nd;) {
            const int s = decode(lit_());
            if (s < 0) return false;
            if (s < 16) { len[i++] = uint8_t(s); continue; }
            if (s == 16 && i == 0) return false;
            const uint8_t v = s == 16 ? len[i - 1] : 0;
            const uint32_t n = s == 16 ? 3 + bits(2) : s == 17 ? 3 + bits(3) : 11 + bits(7);
            if (bad_ || i + n > nl + nd) return false;
            std::fill(len + i, len + i + n, v);
            i += n;
        }
        if (!len[256] || build(lit_(), len, nl) < 0) return false;
        return build(dist_(), len + nl, nd) >= 0;
    }
    bool body() {
        for (;;) {
            const int s = decode(lit_());
            if (s < 0) return false;
            if (s < 256) { if (!out(uint8_t(s))) return false; continue; }
            if (s == 256) return true;
            const uint32_t k = uint32_t(s - 257);
            if (k > 28) return false;
            uint32_t len = 258;
            if (k < 8) len = k + 3;
            else if (k < 28) { const uint32_t e = (k >> 2) - 1; len = ((4 + (k & 3)) << e) + 3 + bits(e); }
            const int c = decode(dist_());
            if (c < 0 || c > 29) return false;
            uint32_t d = uint32_t(c) + 1;
            if (c > 3) { const uint32_t e = (uint32_t(c) >> 1) - 1; d = ((2 + (uint32_t(c) & 1)) << e) + 1 + bits(e); }
            if (bad_ || d > sizeof window_ || d > at_) return false;
            while (len--) if (!out(window_[(at_ - d) % sizeof window_])) return false;
        }
    }
    Codes lit_() { return {litCount_, litSymbol_}; }
    Codes dist_() { return {distCount_, distSymbol_}; }

    FileReader& in_;
    bool (*put_)(void*, uint8_t);
    void* ctx_;
    uint32_t acc_ = 0, n_ = 0, at_ = 0;
    bool bad_ = false;
    uint16_t litCount_[16], litSymbol_[288], distCount_[16], distSymbol_[30];
    uint8_t window_[512];
};
}  // namespace

bool inflate(FileReader& in, bool (*put)(void*, uint8_t), void* ctx) { return Inflater(in, put, ctx).run(); }

}  // namespace dso
