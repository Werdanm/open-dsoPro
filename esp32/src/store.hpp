// Прошивка осциллографа внутри ESP32. Одна вшита при сборке, вторую в раздел scope кладёт страница.
// Плата в содержимое не вникает: версию и контрольную сумму проверяет страница.
// Отметку в начале раздела пишут последней, поэтому оборванная загрузка просто не считается. Проверяется на ПК.
// Загружают и по Wi-Fi, и по USB (main.cpp, server.cpp), поэтому у каждой загрузки свой номер: начали новую, прежняя получит отказ.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace store {

constexpr size_t kSector = 4096, kLeast = 2048, kMost = 256 * 1024;   // стирается секторами; больше flash осциллографа не бывает

inline uint32_t crc32(const uint8_t* d, size_t n) {
    uint32_t c = ~0u;
    while (n--) { c ^= *d++; for (int i = 0; i < 8; ++i) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0); }
    return ~c;
}

struct Mark {
    char magic[8];
    uint32_t size;
    uint32_t over;                                            // сумма вшитой прошивки, поверх которой загружали
    uint32_t check;
};
inline Mark mark(size_t size, uint32_t over) {
    Mark m{{'d', 's', 'o', 'S', 't', 'o', 'r', '1'}, uint32_t(size), over, 0};
    m.check = crc32(reinterpret_cast<const uint8_t*>(&m), offsetof(Mark, check));
    return m;
}
/** Сколько байт отдавать из раздела. 0: там ничего годного, или с тех пор перепрошили саму плату, и вшитая прошивка новее. */
inline size_t usable(const Mark& m, uint32_t builtIn) {
    if (m.size < kLeast || m.size > kMost) return 0;
    const Mark good = mark(m.size, builtIn);
    return std::memcmp(&good, &m, sizeof m) ? 0 : m.size;
}

/** Раздел с загруженной прошивкой. Flash: erase, write, read, все отвечают, вышло ли. Одновременные вызовы разводит тот, кто зовёт. */
template <class Flash> class Shelf {
public:
    explicit Shelf(Flash& f) : flash(f) {}
    void start(uint32_t over) {
        builtIn = over;
        Mark m;
        if (flash.read(0, &m, sizeof m)) whole = usable(m, builtIn);
    }
    /** Сколько байт загружено. 0: отдавать вшитую. */
    size_t size() const { return whole; }
    bool read(size_t at, void* out, size_t n) const { return at <= whole && n <= whole - at && flash.read(kSector + at, out, n); }

    /** Начать загрузку. Возвращает её номер, 0: такой размер не годится, прежняя прошивка цела. */
    uint32_t begin(size_t size) {
        if (size < kLeast || size > kMost) return 0;
        whole = 0;
        coming = size;
        done = 0;
        if (!++turn) ++turn;
        good = flash.erase(0, kSector);                       // отметка пропадает первой
        return turn;
    }
    /** Следующий кусок: сектор целиком, последний может быть короче. После последнего прошивка считается загруженной. */
    bool put(uint32_t mine, size_t at, const void* d, size_t n) {
        if (!mine || mine != turn || !good || at != done || done == coming || n != (coming - done < kSector ? coming - done : kSector)) return false;
        good = flash.erase(kSector + at, kSector) && flash.write(kSector + at, d, n);
        if (!good) return false;
        done += n;
        if (done < coming) return true;
        const Mark m = mark(coming, builtIn);
        good = flash.write(0, &m, sizeof m);
        if (good) whole = coming;
        return good;
    }

private:
    Flash& flash;
    size_t whole = 0, coming = 0, done = 0;
    uint32_t builtIn = 0, turn = 0;
    bool good = false;
};

}  // namespace store
