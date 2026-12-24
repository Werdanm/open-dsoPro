#include "core/acquisition.hpp"

#include <algorithm>

namespace dso {
namespace {
constexpr uint32_t kChunk = 512;
constexpr uint32_t kGuard = 256;    // ближе к голове DMA не подпускаем

// Точка Peak: младший байт минимум, старший максимум. Точка HD: среднее × 16.
inline uint16_t peakCell(uint32_t lo, uint32_t hi) { return uint16_t(lo | hi << 8); }
inline uint16_t hdCell(uint32_t sum, uint32_t decim) { return uint16_t((sum * 16 + decim / 2) / decim); }

// Горячий цикл Peak и HD: точки, все выборки которых уже здесь.
void foldCells(const uint16_t* p, uint32_t cells, uint32_t decim, bool peak, uint16_t* out) {
    for (uint16_t* const end = out + cells; out != end;) {
        const uint16_t* const next = p + decim;
        uint32_t c = decode(*p++);
        if (peak) {
            uint32_t lo = c, hi = c;
            while (p != next) {
                c = decode(*p++);
                if (c < lo) lo = c;
                if (c > hi) hi = c;
            }
            *out++ = peakCell(lo, hi);
        } else {
            while (p != next) c += decode(*p++);
            *out++ = hdCell(c, decim);
        }
    }
}
}  // namespace

void Acquisition::start(const CaptureConfig& c) {
    hal::samplerStop();
    cfg_ = c;
    ringSize_ = cfg_.store == Store::Raw ? cfg_.ring : hal::kSmallRing;
    // Запас нужен, чтобы было где искать триггер.
    const uint32_t cap = cfg_.store == Store::Raw ? ringSize_ : storeCapacity(cfg_.store);
    const uint32_t most = cfg_.store == Store::Raw ? cap * 3 / 4 : cap - kChunk;
    cfg_.pre = std::min(cfg_.pre, most);
    cfg_.post = std::min(cfg_.post, most - cfg_.pre);
    scanner_.configure(cfg_.trigger);
    armedAt_ = hal::now();
    if (watchFresh_ || stream()) {
        watchFresh_ = false;
        watchFrom_ = armedAt_;
        watched_ = 0;
        watchBreaks_ = 0;
    }
    state_ = cfg_.roll ? State::Roll : State::Search;
    restartHardware();
}

int Acquisition::watchPercent() const {
    const uint64_t total = hal::now() - watchFrom_;
    if (watchFresh_ || total < 50'000ull * hal::kCyclesPerUs) return -1;
    if (stream() && watchBreaks_ == 0) return 100;
    return int(std::min<uint64_t>(99, watched_ * 100 / total));
}

uint32_t Acquisition::benchmark(Store store, uint32_t period) {
    CaptureConfig c;
    c.period = period;
    c.store = store;
    c.decim = store == Store::Packed ? 1 : 3;
    c.mode = TrigMode::Normal;
    c.trigger.type = TrigType::PulseHigh;
    c.trigger.width = 0;                               // не сработает: импульсов короче нуля нет
    c.trigger.level = 250;                             // иначе итог зависел бы от шума на входе при включении
    start(c);
    const uint64_t t0 = hal::now();
    for (int i = 0; i < 8; ++i) {
        scanRange(pos_, pos_ + kChunk);
        append(hal::ring + (pos_ & (ringSize_ - kChunk)), kChunk);
        pos_ += kChunk;
    }
    const uint64_t t = hal::now() - t0;
    stop();
    return uint32_t(t * 10 / (8 * kChunk));
}

uint32_t Acquisition::benchmarkSearch(uint32_t period) {
    CaptureConfig c;
    c.period = period;
    c.live = true;
    c.mode = TrigMode::Normal;
    c.trigger.level = 250;                             // обычное ожидание: сигнал далеко от уровня
    start(c);
    // Место в кольце, куда DMA за время замера не дойдёт, а данные там похожи на тишину.
    for (uint32_t i = 0; i < kChunk; ++i) hal::ring[ringSize_ / 2 + i] = 0;
    uint64_t ignored = 0;
    const uint64_t t0 = hal::now();
    for (int i = 0; i < 4; ++i) {
        scanner_.scan(hal::ring + ringSize_ / 2, kChunk, 0, 0, ignored);
        hal::spent(kChunk * scanCost_ / 2);
    }
    const uint64_t t = hal::now() - t0;
    stop();
    return uint32_t(t * 10 / (4 * kChunk));
}

void Acquisition::stop() {
    hal::samplerStop();
    state_ = State::Idle;
}

void Acquisition::restartHardware() {
    hwStart_ = hal::now();
    minTrig_ = 0;
    // Удержание: пропускаем столько выборок, сколько осталось до его конца.
    if (cfg_.holdoffCycles && haveLastTrig_) {
        const uint64_t until = lastTrigTime_ + cfg_.holdoffCycles;
        if (until > hwStart_) minTrig_ = (until - hwStart_) / cfg_.period;
    }
    resync(kWarmup);
    hal::samplerStart(cfg_.period, !stream(), ringSize_);
}

// Начать хранилище заново с выборки at: старт или разрыв потока.
void Acquisition::resync(uint64_t at) {
    scanner_.reset();
    pos_ = base_ = at;
    points_ = 0;
    head_ = cellN_ = cellSum_ = 0;
    cellLo_ = 255;
    cellHi_ = 0;
    minTrig_ = std::max(minTrig_, at + uint64_t(cfg_.pre) * cfg_.decim);
}

bool Acquisition::timedOut() const {
    if (cfg_.mode != TrigMode::Auto) return false;
    const uint64_t window = uint64_t(cfg_.pre + cfg_.post) * cfg_.period * cfg_.decim;
    return hal::now() - armedAt_ > window + 40'000ull * hal::kCyclesPerUs;
}

// Ищет триггер в [from, to), учитывая заворот кольца.
bool Acquisition::scanRange(uint64_t from, uint64_t to) {
    const uint64_t first = std::max(from, minTrig_);      // раньше сработать не может: нет предзаписи
    if (to > first) watched_ += (to - first) * cfg_.period;
    // Обычному фронту не важно, что было задолго до разрешённого места. Разбор каждого фронта предзаписи на частом
    // сигнале отставал бы от DMA, начало окна затиралось, и захват начинался бы заново без конца.
    // Импульсу нужны все фронты: по ним измеряется ширина.
    if (cfg_.trigger.type <= TrigType::Both && from + kChunk < minTrig_) from = std::min(to, minTrig_ - kChunk);
    while (from < to) {
        const uint32_t at = uint32_t(from) & (ringSize_ - 1);
        const uint32_t n = uint32_t(std::min<uint64_t>(to - from, ringSize_ - at));
        hal::spent(n * scanCost_ / 2);
        if (scanner_.scan(hal::ring + at, n, from, minTrig_, trigAt_)) { hit(); return true; }
        from += n;
    }
    return false;
}

// Где именно между двумя выборками сигнал пересёк уровень: убирает дрожание картинки.
// Считаем сразу: к концу записи этих выборок в кольце уже не будет.
void Acquisition::hit() {
    const int a = decode(hal::ring[uint32_t(trigAt_ - 1) & (ringSize_ - 1)]);
    const int b = decode(hal::ring[uint32_t(trigAt_) & (ringSize_ - 1)]);
    const int level = scanner_.config().level;
    trigFracQ16_ = 0;
    if (a != b && (level - a) * (level - b) <= 0) trigFracQ16_ = ((level - a) * 65536) / (b - a) - 65536;
}

Acquisition::State Acquisition::poll() {
    if (state_ == State::Idle || state_ == State::Done) return state_;
    if (stream()) pollStream(); else pollBurst();
    return state_;
}

void Acquisition::pollBurst() {
    if (hal::samplerRunning()) return;
    const uint64_t w = hal::samplerWritten();
    const uint64_t oldest = std::max<uint64_t>(w > ringSize_ ? w - ringSize_ : 0, kWarmup);
    minTrig_ = std::max(minTrig_, oldest + cfg_.pre);
    bool found = scanRange(oldest, w - cfg_.post);
    if (!found) {
        if (!timedOut()) { restartHardware(); return; }
        trigAt_ = oldest + cfg_.pre;
        trigFracQ16_ = 0;
    }
    finish(found, ringRecord(w), 0);
}

// В запись входит всё, что цело в кольце, а не только видимое окно: пригодится после STOP.
Record Acquisition::ringRecord(uint64_t written) const {
    const uint64_t oldest = std::max<uint64_t>(written > ringSize_ ? written - ringSize_ : 0, kWarmup);
    Record r;
    r.first = oldest;
    r.length = uint32_t(written - oldest);
    r.start = uint32_t(oldest) & (ringSize_ - 1);
    r.capacity = ringSize_;
    return r;
}

void Acquisition::finishStream(bool triggered) {
    hal::samplerStop();
    if (cfg_.store != Store::Raw) { finish(triggered, stored(storeCapacity(cfg_.store)), base_); return; }
    const Record r = ringRecord(hal::samplerWritten());
    if (trigAt_ < r.first + cfg_.pre) {                // остановились поздно, начало окна затёрто
        ++stats_.lateStops;
        ++watchBreaks_;
        state_ = State::Search;
        restartHardware();
        return;
    }
    finish(triggered, r, 0);
}

// Складывает кусок выборок в хранилище.
void Acquisition::append(const uint16_t* p, uint32_t n) {
    hal::spent(n * (scanCost_ - scanCost_ / 2));
    const uint32_t cap = storeCapacity(cfg_.store);
    uint32_t head = head_;
    if (cfg_.store == Store::Packed) {
        uint8_t* const out = hal::store();
        if (cfg_.decim > 1) {                          // медленная лента: одна выборка из середины точки
            for (uint32_t i = 0; i < n; ++i) {
                if (cellN_ == cfg_.decim / 2) {
                    out[head] = decode(p[i]);
                    if (++head == cap) head = 0;
                    ++points_;
                }
                if (++cellN_ == cfg_.decim) cellN_ = 0;
            }
            head_ = head;
            return;
        }
        points_ += n;
        while (n) {
            const uint32_t k = std::min(n, cap - head);
#pragma GCC unroll 8
            for (uint32_t i = 0; i < k; ++i) out[head + i] = decode(p[i]);
            p += k;
            n -= k;
            head += k;
            if (head == cap) head = 0;
        }
        head_ = head;
        return;
    }
    const bool peak = cfg_.store == Store::Peak;
    uint16_t* const out = hal::ring + hal::kSmallRing;  // обе точки по 2 байта
    while (n) {
        if (cellN_ == 0 && n >= cfg_.decim) {
            const uint32_t cells = std::min(n / cfg_.decim, cap - head);
            foldCells(p, cells, cfg_.decim, peak, out + head);
            p += cells * cfg_.decim;
            n -= cells * cfg_.decim;
            points_ += cells;
            head += cells;
            if (head == cap) head = 0;
            continue;
        }
        const uint32_t k = std::min(n, cfg_.decim - cellN_);
        if (peak) {
            uint32_t lo = cellLo_, hi = cellHi_;
            for (uint32_t i = 0; i < k; ++i) {
                const uint32_t c = decode(p[i]);
                if (c < lo) lo = c;
                if (c > hi) hi = c;
            }
            cellLo_ = uint8_t(lo);
            cellHi_ = uint8_t(hi);
        } else {
            uint32_t sum = 0;
            for (uint32_t i = 0; i < k; ++i) sum += decode(p[i]);
            cellSum_ += sum;
        }
        p += k;
        n -= k;
        cellN_ += k;
        if (cellN_ < cfg_.decim) break;
        out[head] = peak ? peakCell(cellLo_, cellHi_) : hdCell(cellSum_, cfg_.decim);
        cellN_ = cellSum_ = 0;
        cellLo_ = 255;
        cellHi_ = 0;
        ++points_;
        if (++head == cap) head = 0;
    }
    head_ = head;
}

void Acquisition::pollStream() {
    uint64_t w = hal::samplerWritten();
    const uint64_t post = uint64_t(cfg_.post) * cfg_.decim;
    for (int budget = 16; budget > 0 && pos_ < w; --budget) {
        const uint32_t at = uint32_t(pos_) & (ringSize_ - 1);
        const uint32_t n = uint32_t(std::min<uint64_t>({kChunk, w - pos_, ringSize_ - at}));
        bool torn = w - pos_ > ringSize_ - kGuard;
        if (!torn) {
            const uint64_t from = pos_;
            const bool found = state_ == State::Search && scanRange(from, from + n);
            if (cfg_.store != Store::Raw) append(hal::ring + at, n); else points_ += n;
            pos_ += n;
            w = hal::samplerWritten();
            torn = w - from > ringSize_;               // кусок затёрли прямо во время чтения
            if (found) state_ = State::Tail;
        }
        if (torn) {                                    // отстали: честно считаем разрыв
            if (state_ == State::Tail) { ++stats_.lateStops; state_ = State::Search; }
            else ++stats_.scanGaps;
            ++watchBreaks_;
            resync(w);
            continue;
        }
        if (state_ == State::Tail && pos_ >= trigAt_ + post) {
            finishStream(true);
            return;
        }
    }
    if (state_ == State::Search && points_ >= cfg_.pre + cfg_.post && timedOut()) {
        trigAt_ = pos_ - post;
        trigFracQ16_ = 0;
        finishStream(false);
    }
}

// Последние точки хранилища, не больше most.
Record Acquisition::stored(uint32_t most) const {
    Record r;
    r.store = cfg_.store;
    r.capacity = storeCapacity(cfg_.store);
    r.length = uint32_t(std::min<uint64_t>({points_, most, r.capacity}));
    r.first = points_ - r.length;
    r.start = head_ >= r.length ? head_ - r.length : head_ + r.capacity - r.length;
    r.period = cfg_.period * cfg_.decim;
    r.basePeriod = cfg_.store == Store::Packed ? r.period : cfg_.period;   // пропущенные выборки не в счёт
    r.trigQ16 = int64_t(r.length) << 16;               // лента: «сейчас» у правого края
    return r;
}

// origin: выборка, с которой начата нулевая точка.
void Acquisition::finish(bool triggered, Record r, uint64_t origin) {
    r.period = cfg_.period * cfg_.decim;
    r.basePeriod = cfg_.store == Store::Packed ? r.period : cfg_.period;
    r.triggered = triggered;
    r.lost = hal::samplerLost();
    // Точка из N выборок стоит в их середине.
    const int64_t t = (int64_t(trigAt_ - origin) << 16) + trigFracQ16_ - int64_t(cfg_.decim - 1) * 32768;
    r.trigQ16 = t / int64_t(cfg_.decim) - (int64_t(r.first) << 16);
    rec_ = r;
    if (triggered) {
        lastTrigTime_ = hwStart_ + trigAt_ * cfg_.period;
        haveLastTrig_ = true;
    }
    ++stats_.records;
    if (rec_.lost) ++stats_.lostRecords;
    state_ = State::Done;
}

Record Acquisition::rollStop() {
    hal::samplerStop();
    pollStream();
    Record r = stored(storeCapacity(cfg_.store));
    r.lost = hal::samplerLost();
    state_ = State::Idle;
    return r;
}

}  // namespace dso
