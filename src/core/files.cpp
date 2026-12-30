#include "core/files.hpp"

#include <algorithm>
#include <cstring>

#include "core/acquisition.hpp"
#include "core/crc.hpp"

namespace dso {
namespace files {
Acquisition* feed = nullptr;
namespace {

struct Head {                               // как лежит во флеш, младший байт первым
    uint8_t magic[4];
    uint16_t number;
    uint8_t kind, part;
    uint32_t check;                         // сумма полей выше
    uint32_t spare;
    uint32_t size, crc, commit;             // только в первом секторе; commit = сумма этих двух
    uint32_t spare2;
    uint32_t key() const { return fileKey(number, FileKind(kind)); }
};
static_assert(sizeof(Head) == kHead);
constexpr uint8_t kMagic[4] = {'D', 'S', 'F', 1};       // последний байт: версия формата
constexpr uint32_t kLastNumber = 0xFFFE;

uint32_t cursor = 0;                        // откуда искать место: по кругу, чтобы флеш изнашивалась ровно

const uint8_t* bytes(const Head& h) { return reinterpret_cast<const uint8_t*>(&h); }
uint32_t address(uint32_t sector) { return hal::kFilesAt + sector * hal::kSector; }

enum class Is : uint8_t { Blank, Foreign, Ours, Torn };   // Torn: наш, но заголовок не дописан
Is look(uint32_t sector, Head& h) {
    if (feed && sector % 8 == 0) feed->poll();
    hal::flashRead(address(sector), reinterpret_cast<uint8_t*>(&h), sizeof h);
    if (std::all_of(bytes(h), bytes(h) + kHead, [](uint8_t b) { return b == 0xFF; })) return Is::Blank;
    if (std::memcmp(h.magic, kMagic, 4)) return Is::Foreign;
    return h.check == crc32(bytes(h), 8) && h.part < kMaxParts && h.kind && h.kind < 4 ? Is::Ours : Is::Torn;
}
bool committed(const Head& h) { return h.part == 0 && h.commit == crc32(bytes(h) + 16, 8); }

bool wholeBlank(uint32_t sector) {
    uint8_t b[64];
    for (uint32_t at = 0; at < hal::kSector; at += sizeof b) {
        if (feed && at % 1024 == 0) feed->poll();
        hal::flashRead(address(sector) + at, b, sizeof b);
        if (!std::all_of(b, b + sizeof b, [](uint8_t v) { return v == 0xFF; })) return false;
    }
    return true;
}
bool exists(uint32_t key) {
    Head h;
    for (uint32_t s = 0; s < hal::kFileSectors; ++s) if (look(s, h) == Is::Ours && h.key() == key && committed(h)) return true;
    return false;
}

// Чистый сектор, а если таких нет, оставшийся от недописанного или недоудалённого файла. -1 = места нет.
int allocate(uint32_t writing) {
    Head h;
    for (uint32_t i = 0; i < hal::kFileSectors; ++i) {
        const uint32_t s = (cursor + i) % hal::kFileSectors;
        if (look(s, h) == Is::Blank && wholeBlank(s)) { cursor = s + 1; return int(s); }
    }
    for (uint32_t s = 0; s < hal::kFileSectors; ++s) {
        const Is is = look(s, h);
        if (is != Is::Torn && (is != Is::Ours || h.key() == writing || exists(h.key()))) continue;
        if (hal::eraseFileSector(s) && wholeBlank(s)) { cursor = s + 1; return int(s); }
    }
    return -1;
}
}  // namespace

int list(uint32_t from, bool down, FileInfo* out, int n, uint32_t* crc) {
    int found = 0;
    Head h;
    for (uint32_t s = 0; s < hal::kFileSectors; ++s) {
        if (look(s, h) != Is::Ours || !committed(h)) continue;
        const uint32_t k = h.key();
        if (down ? k >= from : k <= from) continue;
        int at = found;
        while (at > 0 && (down ? out[at - 1].key < k : out[at - 1].key > k)) --at;
        if (at == n) continue;
        if (found < n) ++found;
        std::move_backward(out + at, out + found - 1, out + found);
        out[at] = {k, h.size};
        if (!crc) continue;
        std::move_backward(crc + at, crc + found - 1, crc + found);
        crc[at] = h.crc;
    }
    return found;
}

uint32_t nextNumber() {
    Head h;
    uint32_t last = 0, part = 0;
    for (uint32_t s = 0; s < hal::kFileSectors; ++s) {
        if (look(s, h) != Is::Ours || h.key() < last || (h.key() == last && h.part < part)) continue;
        last = h.key();
        part = h.part;
        cursor = s + 1;
    }
    const uint32_t n = (last >> 2) + 1;
    return n <= kLastNumber ? n : 0;
}

uint32_t freeSectors() {
    Head h;
    uint32_t n = 0;
    for (uint32_t s = 0; s < hal::kFileSectors; ++s) n += look(s, h) == Is::Blank;
    return n;
}

bool erase(uint32_t key) {
    // Сначала первый сектор: без него остальные уже ничьи, даже если питание пропадёт.
    Head h;
    bool ok = false;
    for (int pass = 0; pass < 2; ++pass)
        for (uint32_t s = 0; s < hal::kFileSectors; ++s)
            if (look(s, h) == Is::Ours && h.key() == key && (pass || h.part == 0)) {
                const bool gone = hal::eraseFileSector(s) && look(s, h) == Is::Blank;
                if (!pass) ok = gone;
            }
    return ok;
}
}  // namespace files

using files::kData;
using files::kHead;

// ---------------------------------------------------------------- запись

void FileWriter::program(uint32_t at, const uint8_t* d, uint32_t n) {
    uint8_t back[32];
    if (error_ != Error::None) return;
    bool ok = hal::programFile(at, d, n);
    for (uint32_t i = 0; ok && i < n; i += sizeof back) {
        const uint32_t k = std::min<uint32_t>(sizeof back, n - i);
        hal::flashRead(hal::kFilesAt + at + i, back, k);
        ok = std::memcmp(back, d + i, k) == 0;
    }
    if (!ok) error_ = Error::Broken;
}

bool FileWriter::nextSector() {
    const int s = parts_ < files::kMaxParts ? files::allocate(key_) : -1;
    if (s < 0) { error_ = Error::Full; return false; }
    sector_[parts_] = uint16_t(s);
    files::Head h;
    std::memset(&h, 0xFF, sizeof h);
    std::memcpy(h.magic, files::kMagic, 4);
    h.number = uint16_t(key_ >> 2);
    h.kind = uint8_t(key_ & 3);
    h.part = uint8_t(parts_++);
    h.check = crc32(files::bytes(h), 8);
    std::memcpy(page_, &h, sizeof h);
    pageAt_ = 0;
    fill_ = kHead;
    return true;
}

void FileWriter::flush() {
    if (!fill_ || error_ != Error::None) return;
    program(sector_[parts_ - 1] * hal::kSector + pageAt_, page_, fill_);
    pageAt_ += fill_;
    fill_ = 0;
}

void FileWriter::put(uint8_t b) {
    if (error_ != Error::None || (pos_ % kData == 0 && !nextSector())) return;
    page_[fill_++] = b;
    ++pos_;
    if ((pageAt_ + fill_) % sizeof page_ == 0) flush();
}

void FileWriter::patch(uint32_t at, const uint8_t* d, uint32_t n) {
    flush();
    if (error_ != Error::None) return;
    for (uint32_t i = 0; i < n; ++i)
        program(sector_[(at + i) / kData] * hal::kSector + kHead + (at + i) % kData, d + i, 1);
}

uint32_t FileWriter::crcOf(uint32_t from, uint32_t n) const {   // с того, что лежит во флеш
    uint32_t c = 0;
    uint8_t b[64];
    for (uint32_t at = from; at < from + n;) {
        const uint32_t k = std::min<uint32_t>({sizeof b, from + n - at, kData - at % kData});
        hal::flashRead(hal::kFilesAt + sector_[at / kData] * hal::kSector + kHead + at % kData, b, k);
        c = crc32(b, k, c);
        at += k;
    }
    return c;
}

void FileWriter::sum(uint32_t from, uint32_t n, uint32_t at) {
    flush();
    if (error_ != Error::None) return;
    const uint32_t c = crcOf(from, n);
    const uint8_t b[4] = {uint8_t(c >> 24), uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c)};
    patch(at, b, 4);
}

bool FileWriter::commit() {
    flush();
    if (error_ != Error::None || !pos_) return false;
    uint32_t end[3] = {pos_, crcOf(0, pos_), 0};
    end[2] = crc32(reinterpret_cast<const uint8_t*>(end), 8);
    program(sector_[0] * hal::kSector + 16, reinterpret_cast<const uint8_t*>(end), sizeof end);
    done_ = error_ == Error::None;
    return done_;
}

void FileWriter::abort() {
    done_ = true;
    for (uint32_t i = 0; i < parts_; ++i) hal::eraseFileSector(sector_[i]);
}

// ---------------------------------------------------------------- чтение

bool FileReader::open(uint32_t key) {
    files::Head h;
    uint32_t have = 0;
    size_ = 0;
    seek(0);
    for (uint32_t s = 0; s < hal::kFileSectors; ++s) {
        if (files::look(s, h) != files::Is::Ours || h.key() != key) continue;
        sector_[h.part] = uint16_t(s);
        have |= 1u << h.part;
        if (files::committed(h)) { size_ = h.size; crc_ = h.crc; }
    }
    const uint32_t parts = (size_ + kData - 1) / kData;
    if (!size_ || parts > files::kMaxParts || (have & ((1u << parts) - 1)) != (1u << parts) - 1) size_ = 0;
    return size_ != 0;
}

void FileReader::read(uint32_t at, uint8_t* to, uint32_t n) const {
    while (n) {
        const uint32_t k = std::min(n, kData - at % kData);
        hal::flashRead(hal::kFilesAt + sector_[at / kData] * hal::kSector + kHead + at % kData, to, k);
        at += k;
        to += k;
        n -= k;
    }
}

bool FileReader::intact() {
    uint32_t c = 0;
    seek(0);
    while (pos_ < size_) {
        const uint32_t n = std::min<uint32_t>(sizeof buf_, size_ - pos_);
        if (files::feed) files::feed->poll();
        read(pos_, buf_, n);
        c = crc32(buf_, n, c);
        pos_ += n;
    }
    seek(0);
    return size_ && c == crc_;
}

int FileReader::get() {
    if (pos_ >= size_) return -1;
    const uint32_t k = pos_ % sizeof buf_;
    if (!have_ || k == 0) {
        read(pos_ - k, buf_, std::min<uint32_t>(sizeof buf_, size_ - (pos_ - k)));
        have_ = 1;
    }
    ++pos_;
    return buf_[k];
}
uint32_t FileReader::be32() { uint32_t v = 0; for (int i = 0; i < 4; ++i) v = v << 8 | uint8_t(get()); return v; }
uint32_t FileReader::le32() { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= uint32_t(uint8_t(get())) << (8 * i); return v; }

}  // namespace dso
