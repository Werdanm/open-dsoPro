// Файлы во внешней SPI-флеш, в области осциллограмм стока: 300 секторов по 4 КБ с адреса 0.
//
// Сток считает сектор занятым, если его первые 4 байта не FF. Мы берём только полностью чистые
// секторы и стираем только свои, поэтому его осциллограммы остаются целы.
//
// Файл занимает несколько секторов в любых местах. В начале каждого заголовок: чей он и какой по счёту.
// Размер и контрольная сумма дописываются в первый сектор последними. Пока их нет, файла не существует:
// обрыв питания портит только то, что записывалось, а его секторы потом займёт другой файл.
#pragma once
#include <cstdint>

#include "core/hal.hpp"

namespace dso {

class Acquisition;

enum class FileKind : uint8_t { None, Png, Raw };

struct FileInfo {
    uint32_t key = 0, size = 0;             // key: номер × 4 + вид, у новых больше
    uint32_t number() const { return key >> 2; }
    FileKind kind() const { return FileKind(key & 3); }
};
constexpr uint32_t fileKey(uint32_t number, FileKind k) { return number << 2 | uint32_t(k); }

namespace files {
constexpr uint32_t kHead = 32, kData = hal::kSector - kHead;   // заголовок и содержимое сектора
constexpr uint32_t kMaxParts = 16;

extern Acquisition* feed;                   // этот захват идёт, пока мы читаем флеш: его надо обслуживать

// До n файлов подряд, ближайших к from: down = старше него, иначе новее. Возвращает, сколько нашлось.
// crc: сюда же контрольные суммы. Номер удалённого файла достаётся следующему, и отличает их только сумма.
int list(uint32_t from, bool down, FileInfo* out, int n, uint32_t* crc = nullptr);
uint32_t nextNumber();                      // для нового файла; 0 = номера кончились
uint32_t freeSectors();
inline uint32_t freeKb() { return freeSectors() * (kData / 1000); }
bool erase(uint32_t key);
}  // namespace files

class FileWriter {
public:
    enum class Error : uint8_t { None, Full, Broken };
    explicit FileWriter(uint32_t key) : key_(key) {}
    ~FileWriter() { if (!done_) abort(); }
    void put(uint8_t b);
    void put(const void* d, uint32_t n) { for (uint32_t i = 0; i < n; ++i) put(static_cast<const uint8_t*>(d)[i]); }
    void be32(uint32_t v) { for (int s = 24; s >= 0; s -= 8) put(uint8_t(v >> s)); }
    void le32(uint32_t v) { for (int s = 0; s < 32; s += 8) put(uint8_t(v >> s)); }
    uint32_t size() const { return pos_; }
    // Дописать место, оставленное байтами FF: флеш умеет сбрасывать биты без стирания.
    void patch(uint32_t at, const uint8_t* d, uint32_t n);
    void sum(uint32_t from, uint32_t n, uint32_t at);   // CRC-32 записанного куска туда же, старшим байтом вперёд
    bool commit();                          // без этого файла не будет
    Error error() const { return error_; }

private:
    void abort();
    uint32_t crcOf(uint32_t from, uint32_t n) const;
    bool nextSector();
    void flush();
    void program(uint32_t at, const uint8_t* d, uint32_t n);

    uint32_t key_, pos_ = 0;
    uint16_t sector_[files::kMaxParts];
    uint32_t parts_ = 0, pageAt_ = 0, fill_ = 0;   // место страницы внутри сектора и сколько в ней набрано
    Error error_ = Error::None;
    bool done_ = false;
    uint8_t page_[256];
};

class FileReader {
public:
    bool open(uint32_t key);
    bool intact();                          // контрольная сумма всего файла сходится
    uint32_t size() const { return size_; }
    void seek(uint32_t at) { pos_ = at; have_ = 0; }
    int get();                              // следующий байт, -1 = конец
    uint32_t be32();
    uint32_t le32();
    void read(uint32_t at, uint8_t* to, uint32_t n) const;

private:
    uint16_t sector_[files::kMaxParts];
    uint32_t size_ = 0, crc_ = 0, pos_ = 0, have_ = 0;
    uint8_t buf_[64];
};

}  // namespace dso
