// Сжатие deflate (gzip, PNG) при 2 КБ памяти.
//
// Обычные программы ищут повторы в последних 32 КБ. Здесь проверяются только два места: предыдущий байт
// (ровная заливка) и тот же байт строкой выше (PNG). Остальное даёт код Хаффмана: частым байтам короткие
// коды, редким длинные, своя таблица на каждый блок. Результат читает любая программа.
#pragma once
#include <cstdint>

#include "core/files.hpp"

namespace dso {

class Deflate {
public:
    explicit Deflate(FileWriter& out) : out_(out) {}

    // Байты get(from) ... get(to - 1). up: расстояние до строки выше, 0 = не искать.
    // Повторы ищутся не раньше floor. Каждый байт запрашивается несколько раз.
    template <class Get>
    __attribute__((noinline)) void block(Get get, uint32_t floor, uint32_t from, uint32_t to, uint32_t up, bool last) {
        Table t{};
        tokens(get, floor, from, to, up, [&](uint32_t len, uint32_t v) { ++t.code[len ? lengthCode(len).symbol : v]; });
        ++t.code[kEnd];
        begin(t, last);
        tokens(get, floor, from, to, up, [&](uint32_t len, uint32_t v) {
            if (!len) { symbol(t, v); return; }
            const Length c = lengthCode(len);
            symbol(t, c.symbol);
            bits(c.extra, c.bits);
            if (v == 1) bits(0, 1); else { bits(1, 1); bits(v - 257, 7); }
        });
        symbol(t, kEnd);
    }
    void finish() { if (n_) bits(0, 8 - n_); }            // до целого байта

    static constexpr uint32_t kUp = 321;                  // единственное значение up, кроме 0: строка PNG

private:
    static constexpr uint32_t kSymbols = 286, kEnd = 256, kDistances = 17;
    struct Table { uint16_t code[kSymbols]; uint8_t len[kSymbols]; };   // code: сначала сколько раз встретился, потом сам код
    struct Length { uint32_t symbol, extra, bits; };
    static Length lengthCode(uint32_t len) {
        if (len == 258) return {285, 0, 0};
        const uint32_t v = len - 3;
        if (v < 8) return {257 + v, 0, 0};
        const uint32_t e = uint32_t(29 - __builtin_clz(v));
        return {257 + (e << 2) + (v >> e), v & ((1u << e) - 1), e};
    }
    template <class Get, class Emit>
    static void tokens(Get& get, uint32_t floor, uint32_t from, uint32_t to, uint32_t up, Emit emit) {
        for (uint32_t i = from; i < to;) {
            uint32_t best = 0, dist = 0;
            for (uint32_t d : {uint32_t(1), up}) {
                if (!d || i < floor + d) continue;
                uint32_t n = 0;
                while (n < 258 && i + n < to && get(i + n) == get(i + n - d)) ++n;
                if (n > best) { best = n; dist = d; }
            }
            if (best < 4) { emit(0, get(i)); ++i; } else { emit(best, dist); i += best; }
        }
    }
    static void build(uint16_t* code, uint8_t* len, uint32_t count, uint32_t limit);
    void begin(Table& t, bool last);
    void symbol(const Table& t, uint32_t s) { bits(t.code[s], t.len[s]); }
    void bits(uint32_t v, uint32_t n);

    FileWriter& out_;
    uint32_t acc_ = 0, n_ = 0;
};

// Распаковка. Понимает всё, где повторы не дальше 512 байт: свои файлы и сжатые scope.py.
// put вернул false: прекратить. Возвращает true, если поток дочитан до конца.
bool inflate(FileReader& in, bool (*put)(void*, uint8_t), void* ctx);

}  // namespace dso
