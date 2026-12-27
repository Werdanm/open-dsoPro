#include "core/acquisition.hpp"

#include <algorithm>

namespace dso {
namespace {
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
    if (c.period != cfg_.period) pace_ = 0;           // иначе цена разбора с прошлого захвата ещё верна
    cfg_ = c;
    ringSize_ = cfg_.store == Store::Raw ? cfg_.ring : hal::kSmallRing;
    // Запас нужен, чтобы было где искать триггер.
    const uint32_t cap = cfg_.store == Store::Raw ? ringSize_ : storeCapacity(cfg_.store);
    const uint32_t most = cfg_.store == Store::Raw ? cap * 3 / 4 : cap - kChunk;
    cfg_.pre = std::min(cfg_.pre, most);
    cfg_.post = std::min(cfg_.post, most - cfg_.pre);
    splitDepth();
    scanner_.configure(cfg_.trigger);
    armedAt_ = hal::now();
    skipped_ = false;
    breaks_ = 0;
    if (watchFresh_ || stream()) {
        watchFresh_ = false;
        watchFrom_ = armedAt_;
        watched_ = 0;
        watchBreaks_ = 0;
    }
    state_ = cfg_.roll ? State::Roll : State::Search;
    aimed_ = false;
    resumeAt_ = aim();
    if (!resumeAt_) restartHardware();
}

// Когда начать кусок, чтобы ожидаемое событие встало на место предзаписи. 0: сразу, предсказывать нечего.
uint64_t Acquisition::aim() const {
    if (stream() || cfg_.mode == TrigMode::Single || cfg_.pretrigger < 0 || !every_ || !haveLastTrig_) return 0;
    if (every_ > 30'000ull * hal::kCyclesPerUs) return 0;                                     // ждать дольше, чем рисуется кадр, незачем
    const uint32_t spare = ringSize_ - std::min(ringSize_, deepPre_ + deepPost_ + kWarmup);   // событие годится в любой точке этого запаса
    const uint64_t lead = uint64_t(kWarmup + deepPre_ + spare / 2) * cfg_.period;
    const uint64_t from = std::max(hal::now() + lead, lastTrigTime_ + cfg_.holdoffCycles);
    if (from - lastTrigTime_ > 100'000ull * hal::kCyclesPerUs) return 0;                      // ошибка промежутка уже накопилась
    return lastTrigTime_ + (from - lastTrigTime_ + every_ - 1) / every_ * every_ - lead;
}

// Между двумя пойманными событиями могли быть и непойманные. Поэтому берём наибольший общий делитель промежутков.
void Acquisition::learnInterval(uint64_t interval) {
    constexpr uint64_t kSame = 3 * hal::kCyclesPerUs;        // точнее выборками и кварцами не измерить
    if (interval > 200'000ull * hal::kCyclesPerUs) { every_ = 0; return; }
    uint64_t a = std::max(every_, interval), b = every_ ? std::min(every_, interval) : interval;
    while (b > kSame) {
        const uint64_t rest = a % b;
        if (rest <= kSame || b - rest <= kSame) break;
        a = b;
        b = rest;
    }
    // Частые события попадают на место и сами, а у случайных общего делителя нет, и он вырождается.
    every_ = b > uint64_t(ringSize_ / 2) * cfg_.period ? b : 0;
}

uint32_t Acquisition::searchDepth(const CaptureConfig& c) {
    // Точки HD широкие: полная запись заняла бы четыре экрана, и кадр ждали бы вдвое дольше ради редко нужного запаса.
    return c.store == Store::Hd ? std::max(storeCapacity(c.store) / 2, c.pre + c.post)
         : c.store != Store::Raw ? storeCapacity(c.store)
         : c.live ? c.ring - kStopSlack
                  : c.ring * 3 / 4;                        // остальное: где искать, иначе точку не выбрать
}
uint32_t Acquisition::depth(const CaptureConfig& c) {
    // В ленте, при автонастройке и в Single запись занимает всё, что успело накопиться.
    if (c.roll || c.pretrigger < 0 || c.mode == TrigMode::Single) return c.store == Store::Raw ? c.ring : storeCapacity(c.store);
    return std::max(searchDepth(c), c.pre + c.post);
}

// Делит глубину записи вокруг триггера. Окно важнее процента: на экране не должно быть пустых мест.
void Acquisition::splitDepth() {
    deepPre_ = cfg_.pre;
    deepPost_ = cfg_.post;
    if (cfg_.pretrigger < 0 || cfg_.roll) return;
    const uint32_t depth = searchDepth(cfg_);
    if (depth < cfg_.pre + cfg_.post) return;
    deepPre_ = std::clamp(depth * uint32_t(cfg_.pretrigger) / 100, cfg_.pre, depth - cfg_.post);
    deepPost_ = depth - deepPre_;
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
    waitFrom_ = armedAt_;
    // Удержание: пропускаем столько выборок, сколько осталось до его конца.
    if (cfg_.holdoffCycles && haveLastTrig_) {
        const uint64_t until = lastTrigTime_ + cfg_.holdoffCycles;
        if (until > hwStart_) minTrig_ = (until - hwStart_) / cfg_.period;
        waitFrom_ = std::max(waitFrom_, until);           // пока идёт удержание, триггера и не должно быть: Auto ждёт его конца
    }
    resync(kWarmup);
    hal::samplerStart(cfg_.period, !stream(), ringSize_);
}

// Начать хранилище заново с выборки at: старт или разрыв потока.
void Acquisition::resync(uint64_t at) {
    scanner_.reset();
    edgesFrom_ = scanner_.edges();
    pos_ = base_ = at;
    points_ = 0;
    head_ = cellN_ = cellSum_ = 0;
    cellLo_ = 255;
    cellHi_ = 0;
    seenFrom_ = at;
    settled_ = !chained() || minTrig_ > at;
    preAt_ = at + uint64_t(cfg_.pre) * cfg_.decim;
    minTrig_ = std::max(minTrig_, chained() ? at : preAt_);   // удержанию нужны и события, которым ещё не хватает предзаписи
    fullAt_ = at + uint64_t(deepPre_) * cfg_.decim;
    spare_ = false;
    blind_ = false;
    stretchTo_ = 0;
}

// С начала ожидания, а с удержанием с его конца, прошло время полной записи и ещё us.
bool Acquisition::waited(uint32_t us) const {
    const uint64_t window = uint64_t(deepPre_ + deepPost_) * cfg_.period * cfg_.decim;
    return hal::now() > waitFrom_ + window + uint64_t(us) * hal::kCyclesPerUs;
}

// Ищет триггер в [from, to), учитывая заворот кольца.
bool Acquisition::scanRange(uint64_t from, uint64_t to) {
    const uint64_t first = std::max(from, minTrig_);      // раньше сработать не может: нет предзаписи
    if (to > first) watched_ += (to - first) * cfg_.period;
    // Обычному фронту не важно, что было задолго до разрешённого места. Разбор каждого фронта предзаписи на частом
    // сигнале отставал бы от DMA, начало окна затиралось, и захват начинался бы заново без конца.
    // Импульсу хватает N выборок до разрешённого места: начавшийся раньше уже длиннее. Для «длиннее» поиск начинается заново
    // и помнит, с какой выборки видит уровень: держится дольше N, значит подходит, даже если начала не видели.
    const bool pulse = cfg_.trigger.type >= TrigType::PulseHigh;
    const uint64_t lead = kChunk + (pulse ? cfg_.trigger.width : 0);
    if (from + lead < minTrig_) {
        from = std::min(to, minTrig_ - lead);
        if (pulse && cfg_.trigger.cond == WidthCond::Longer) scanner_.reset();
    }
    // Но и на этом куске фронты разбирать дорого: на 3 МГц за это время приходит ещё 5000 выборок. До разрешённого места обычному
    // фронту нужна только последняя выборка, где уровень ясен: что было до неё, на дальнейший поиск не влияет.
    if (!pulse && from < minTrig_) {
        const uint64_t end = std::min(to, minTrig_);
        uint64_t at = end;
        while (at > from && !scanner_.clear(decode(hal::ring[uint32_t(at - 1) & (ringSize_ - 1)]))) --at;
        hal::spent(uint32_t(end - at + 1) * 20);
        if (at > from) from = at - 1;
    }
    while (from < to) {
        const uint32_t at = uint32_t(from) & (ringSize_ - 1);
        const uint32_t n = uint32_t(std::min<uint64_t>(to - from, ringSize_ - at));
        hal::spent(n * scanCost_ / 2);
        if (scanner_.scan(hal::ring + at, n, from, minTrig_, trigAt_)) { hit(); return true; }
        from += n;
    }
    return false;
}

// Событие, после которого удержание только начинается. true: искать дальше.
bool Acquisition::skipForHoldoff() {
    if (!chained()) return false;
    const bool random = !settled_ && trigAt_ - seenFrom_ < holdoffSamples();
    const bool early = trigAt_ < preAt_;
    settled_ = true;
    if (!early && !random) return false;
    const uint64_t next = trigAt_ + holdoffSamples();
    // Auto не ждёт дольше срока показа: неточное место лучше, чем кадр без триггера.
    if (cfg_.mode == TrigMode::Auto && (missed_ || hwStart_ + std::max(next, preAt_) * cfg_.period >= autoDeadline())) {
        if (!early) return false;
        minTrig_ = preAt_;
    } else {
        minTrig_ = next;
        skipped_ = true;
        // В Normal событие может оказаться единственным. В Raw раннее не сохранить: начало окна ещё не записано.
        if (cfg_.mode == TrigMode::Normal && !(early && cfg_.store == Store::Raw))
            spare_ = spareEnd() >= trigAt_ + uint64_t(cfg_.post) * cfg_.decim;
    }
    return true;
}

// Поиск в потоке. Событие раньше полной предзаписи остаётся в запасе, а искать продолжаем со следующего.
// true: найдено окончательное.
bool Acquisition::look(uint64_t from, uint64_t to) {
    while (scanRange(from, to)) {
        if (skipForHoldoff()) { from = trigAt_; continue; }
        if (cfg_.mode == TrigMode::Single) {
            if (settleSingle()) return true;
            from = trigAt_;
            continue;
        }
        if (trigAt_ >= fullAt_) { spare_ = false; return true; }
        // Экран занимает почти всё кольцо: отложенное событие затёрлось бы раньше, чем допишется правый край.
        const bool fits = spareEnd() >= trigAt_ + uint64_t(cfg_.post) * cfg_.decim;
        spare_ = fits || cfg_.mode == TrigMode::Auto;
        // Без удержания прыгаем сразу к полной предзаписи: разбор каждого фронта частого сигнала отстал бы от DMA.
        // С удержанием идём от события к событию, иначе следующее нашлось бы посреди пачки импульсов.
        minTrig_ = cfg_.holdoffCycles ? trigAt_ + holdoffSamples() : fullAt_;
        if (cfg_.mode == TrigMode::Auto ? takeEarly() : !fits && !repeating()) { spare_ = false; return true; }
        from = trigAt_;
    }
    return false;
}

// Single. Раннее событие остаётся в запасе, пока запись не заполнится. Следующее ищем сразу от места предзаписи: звон
// одиночного события туда обычно не дотягивается, а повторяющийся сигнал попадёт с точностью до периода.
// true: найдено окончательное.
bool Acquisition::settleSingle() {
    const uint64_t n = cfg_.decim, depth = uint64_t(deepPre_ + deepPost_) * n;
    if (!spare_) {
        if (trigAt_ >= fullAt_) return true;
        spare_ = true;
        firstAt_ = trigAt_;
        firstFracQ16_ = trigFracQ16_;
        stretchTo_ = base_ + depth;
        minTrig_ = fullAt_;
        return false;
    }
    spare_ = false;
    // Дальше этого места писать нельзя: первое событие с его окном вышло бы из записи.
    const uint64_t most = firstAt_ + depth - uint64_t(cfg_.pre) * n;
    const uint64_t end = std::min(trigAt_ + uint64_t(deepPost_) * n, most);
    const uint64_t off = trigAt_ + uint64_t(deepPost_) * n - end;   // насколько новое событие правее своего места
    if (trigAt_ + uint64_t(cfg_.post) * n <= most && off < fullAt_ - firstAt_) {
        stretchTo_ = end;
    } else {
        trigAt_ = firstAt_;
        trigFracQ16_ = firstFracQ16_;
    }
    return true;
}

// Auto: ждать замену раннему событию бесполезно.
bool Acquisition::takeEarly() const {
    return missed_ || hwStart_ + minTrig_ * cfg_.period >= autoDeadline();
}

// Поиск отстал от DMA. Начинать заново можно без конца, а Auto должен показать кадр: снимаем его куском с остановкой.
bool Acquisition::leaveLive() {
    if (cfg_.mode != TrigMode::Auto || cfg_.store != Store::Raw) return false;
    hal::samplerStop();
    cfg_.live = false;
    state_ = State::Search;
    splitDepth();
    restartHardware();
    return true;
}

// Докуда можно писать, чтобы окно вокруг запасного события осталось целым.
uint64_t Acquisition::spareEnd() const {
    // В кольце DMA ещё и обгоняет поиск на просматриваемый кусок.
    const uint64_t room = cfg_.store == Store::Raw ? ringSize_ - kStopSlack - kChunk : uint64_t(storeCapacity(cfg_.store) - 1) * cfg_.decim;
    return trigAt_ + room - uint64_t(cfg_.pre) * cfg_.decim;
}

// Прошлый триггер был недавно: на входе повторяющийся сигнал, а не редкое событие.
bool Acquisition::repeating() const {
    const uint64_t depth = uint64_t(deepPre_ + deepPost_) * cfg_.period * cfg_.decim;
    return haveLastTrig_ && hal::now() < lastTrigTime_ + 2 * depth + 2ull * cfg_.holdoffCycles + 100'000ull * hal::kCyclesPerUs;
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

// Широкий гистерезис выбран по прошлому размаху. Если сигнал с тех пор уменьшился, он не сработал бы уже никогда.
void Acquisition::relax() {
    if (!cfg_.relaxed || cfg_.mode != TrigMode::Normal || !waited(200'000)) return;
    scanner_.relax(cfg_.relaxed);
    cfg_.relaxed = 0;
}

Acquisition::State Acquisition::poll() {
    if (state_ == State::Idle || state_ == State::Done) return state_;
    relax();
    if (stream()) pollStream(); else pollBurst();
    return state_;
}

void Acquisition::pollBurst() {
    if (resumeAt_) {
        if (hal::now() < resumeAt_) return;
        resumeAt_ = 0;
        aimed_ = true;
        restartHardware();
        return;
    }
    if (hal::samplerRunning()) return;
    const uint64_t w = hal::samplerWritten();
    const uint64_t oldest = std::max<uint64_t>(w > ringSize_ ? w - ringSize_ : 0, kWarmup);
    minTrig_ = std::max(minTrig_, oldest + cfg_.pre);
    bool found = false;
    // Сначала там, где вокруг события хватит места на всю глубину. Single берёт первое событие, где бы оно ни было.
    // Normal тоже, если сигнал не повторяется: второй просмотр отнял бы время у ожидания редкого события.
    if (cfg_.pretrigger >= 0 && (cfg_.mode == TrigMode::Auto || (cfg_.mode == TrigMode::Normal && repeating()))) {
        const uint64_t any = minTrig_, seen = watched_;
        minTrig_ = std::max(any, oldest + deepPre_);
        found = scanRange(oldest, w - deepPost_);
        minTrig_ = any;
        watched_ = seen;                               // этот же кусок посчитает просмотр целиком
        if (found) {
            if (w - cfg_.post > any) watched_ += (w - cfg_.post - any) * cfg_.period;
        } else {
            if (aimed_) every_ = 0;                    // ожидаемое не пришло
            aimed_ = false;
            // Повторяющийся сигнал вскоре попадёт на место, пробуем ещё. Потом согласны на любое.
            if (!waited(20'000)) {
                // Куски через равное время могут идти в такт сигналу и каждый раз попадать мимо: сдвигаем их.
                const uint64_t pause = (retries_++ & 3) * 40ull * hal::kCyclesPerUs;
                for (const uint64_t t = hal::now(); hal::now() - t < pause;) {}
                restartHardware();
                return;
            }
            scanner_.reset();
        }
    }
    if (!found) found = scanRange(oldest, w - cfg_.post);
    // Single: запись уже снята, первое событие в ней останется. Точку триггера ставим на то, что ближе к предзаписи.
    if (found && cfg_.mode == TrigMode::Single && cfg_.pretrigger >= 0) {
        const uint64_t size = w - oldest, first = trigAt_, seen = watched_;
        const uint64_t place = oldest + std::clamp<uint64_t>(size * uint32_t(cfg_.pretrigger) / 100, cfg_.pre, size - cfg_.post);
        const int32_t frac = trigFracQ16_;
        if (first < place) {
            minTrig_ = place;
            if (!scanRange(first, w - cfg_.post) || trigAt_ - place >= place - first) { trigAt_ = first; trigFracQ16_ = frac; }
            watched_ = seen;
        }
    }
    if (!found) {
        if (cfg_.mode != TrigMode::Auto || !waited(cfg_.pretrigger < 0 ? 40'000 : 60'000)) { restartHardware(); return; }
        trigAt_ = oldest + deepPre_;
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
        if (leaveLive()) return;
        state_ = State::Search;
        restartHardware();
        return;
    }
    // Single переставил триггер, а остановка опоздала: начало окна первого события затёрто. Начинать заново нельзя, пропало бы
    // и второе. Запись оставляем, но опоздание считаем.
    if (stretchTo_ && trigAt_ != firstAt_ && firstAt_ < r.first + cfg_.pre) ++stats_.lateStops;
    finish(triggered, r, 0);
}

bool Acquisition::finishNow() {
    if (state_ == State::Tail && stream()) {
        pollStream();                                  // что уже снято, но ещё не разобрано
        if (state_ == State::Tail) finishStream(true);
    }
    return state_ == State::Done && rec_.triggered;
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
    const uint64_t post = uint64_t(deepPost_) * cfg_.decim;
    const bool single = cfg_.mode == TrigMode::Single;
    // В маленьком кольце нельзя уходить рисовать экран, не догнав DMA: вместе с рисованием она сделала бы полный круг.
    const auto behind = [&] { return cfg_.store != Store::Raw && w - pos_ > kChunk; };
    for (int budget = 16; pos_ < w && (budget > 0 || (budget > -16 && behind())); --budget) {
        if (w - pos_ <= 2 * kChunk) edgesFrom_ = scanner_.edges();
        const uint32_t at = uint32_t(pos_) & (ringSize_ - 1);
        uint32_t n = uint32_t(std::min<uint64_t>({kChunk, w - pos_, ringSize_ - at}));
        // Запись кончается ровно там, где надо: лишнее вытеснило бы начало предзаписи.
        // Single не ищет замену, если отстаёт: разрыв потока стоил бы ему первого события. В кольце важно и место DMA:
        // от конца записи до затирания её начала всего kStopSlack, и отставший поиск остановил бы её слишком поздно.
        const bool raw = cfg_.store == Store::Raw;
        const uint64_t lag = w - pos_;
        if (single && spare_ && (lag > ringSize_ / 2 || (raw && lag > kChunk && w + 4 * kChunk >= stretchTo_))) spare_ = false;
        // Частые фронты разобрать не успеваем. Ждать разрыва нельзя: он выбросил бы всю предзапись, и если она копится дольше,
        // чем поиск идёт от разрыва до разрыва, кадра не было бы никогда. Поэтому пропускаем просмотр, а не данные: догоняем DMA,
        // складывая выборки не глядя, и честно считаем пропуск. В большом кольце отставать можно, пока цело окно до события,
        // в маленьком почти нельзя: разбор ещё одного куска и шаг рисования вместе занимают больше половины круга.
        const uint32_t room = ringSize_ - std::min(ringSize_, cfg_.pre + kGuard + 4 * kChunk);
        const uint32_t limit = raw ? std::clamp(room, 2 * kChunk, ringSize_ / 2) : 2 * kChunk;
        const bool wanted = (state_ == State::Search || spare_) && !gaveUp(), heavy = pace_ > kChunk;
        if (blind_) {
            blind_ = lag > kChunk;
        } else if (wanted && lag > kChunk) {
            // Отставание от рисования поиску не помеха, он его наверстает. Поэтому смотрим, виноваты ли фронты,
            const bool edgy = lag > limit && uint64_t(scanner_.edges() - edgesFrom_) * Scanner::kEdgeCost * 4 > lag * cfg_.period;
            // хватит ли до полного круга места ещё на один такой же кусок
            const bool tight = heavy && lag > limit && lag + pace_ + kGuard > ringSize_;
            // и не пора ли догонять, чтобы отпустить рисование.
            const bool leaving = heavy && !raw && budget <= 0;
            if (edgy || tight || leaving) {
                blind_ = true;
                ++stats_.scanGaps;
                ++watchBreaks_;
                scanner_.reset();               // удержание заново не отсчитываем: на частом фоне кадров стало бы в разы меньше
            }
        }
        const bool search = wanted && !blind_;
        // Целый кусок с частыми фронтами разбирается почти столько же, сколько маленькое кольцо идёт по кругу.
        // Пока цена неизвестна или высока, берём понемногу.
        if (search && ringSize_ <= hal::kSmallRing && (heavy || !pace_)) n = std::min(n, kChunk / 4);
        const bool tail = state_ == State::Tail && (!spare_ || single);
        const bool keep = spare_ && cfg_.mode == TrigMode::Normal;
        if (keep && pos_ < spareEnd()) n = uint32_t(std::min<uint64_t>(n, spareEnd() - pos_));
        if (tail && cfg_.pretrigger >= 0 && pos_ < tailEnd()) n = uint32_t(std::min<uint64_t>(n, tailEnd() - pos_));
        bool torn = w - pos_ > ringSize_ - kGuard;
        const uint64_t before = w;
        if (!torn) {
            const uint64_t from = pos_;
            const uint32_t edges = scanner_.edges();
            hal::spent(kPieceCost);
            const bool found = search && look(from, from + n);
            if (cfg_.store != Store::Raw) append(hal::ring + at, n); else points_ += n;
            pos_ += n;
            w = hal::samplerWritten();
            // Убывает понемногу: лёгкий кусок бывает и посреди удержания, где фронты не разбираются.
            // Мелкий кусок дорог и без фронтов: плата за вызов у него та же, что у целого. Сочти мы его тяжёлым, остались бы
            // на мелких навсегда и отставали из-за них самих. Поэтому тяжёлым кусок делают только фронты.
            if (search && n >= kChunk / 4) {
                const bool edgy = uint64_t(scanner_.edges() - edges) * Scanner::kEdgeCost * 4 > (w - before) * cfg_.period;
                const uint32_t pace = uint32_t((w - before) * kChunk / n);
                pace_ = std::max(edgy ? pace : std::min(pace, kChunk), pace_ - pace_ / 8);
            }
            torn = w - from > ringSize_;               // кусок затёрли прямо во время чтения
            if (found || spare_) state_ = State::Tail;  // запасное событие тоже нельзя бросать ради экрана
        }
        if (torn) {                                    // отстали: честно считаем разрыв
            if (state_ == State::Tail) { ++stats_.lateStops; state_ = State::Search; }
            else ++stats_.scanGaps;
            ++watchBreaks_;
            // Виноваты фронты, если их разбор занял заметную часть времени. Разрыв от медленного экрана искать не мешает.
            if (uint64_t(scanner_.edges() - edgesFrom_) * Scanner::kEdgeCost * 4 > uint64_t(ringSize_) * cfg_.period) ++breaks_;
            if (leaveLive()) return;
            resync(w);
            continue;
        }
        if (state_ == State::Tail && (!spare_ || single) && pos_ >= tailEnd()) {
            finishStream(true);
            return;
        }
        // Частые фронты тормозят поиск, и DMA уходит вперёд дальше обычного запаса. Ждать, пока до конца дойдёт сам поиск, нельзя:
        // начало окна затёрлось бы, запись пропала, и без срабатываний всё повторялось бы без конца. Поэтому в кольце смотрим
        // и на DMA: успеет ли он затереть окно, пока разбирается ещё один такой же кусок.
        const bool closing = cfg_.store == Store::Raw && spare_ && w + (w - before) + kGuard >= trigAt_ - cfg_.pre + ringSize_;
        if (spare_ && cfg_.mode == TrigMode::Normal && (pos_ >= spareEnd() || closing)) {
            if (!repeating()) { finishStream(true); return; }
            if (skipped_) ++watchBreaks_;              // событие ради удержания брошено: обещать 100% уже нельзя
            spare_ = false;
            state_ = State::Search;
        }
    }
    if ((state_ == State::Search || spare_) && points_ >= deepPre_ + deepPost_ && timedOut()) {
        if (spareIntact()) { finishStream(true); return; }
        missed_ = spare_ || skipped_;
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
    // Запись бывает длиннее обещанной глубины на случайный кусок. С ним триггер в памяти стоял бы каждый раз на новом месте.
    // Если точка всё равно не на месте или запись одна (Single), выбрасывать снятое незачем.
    const uint32_t at = uint32_t(std::max<int64_t>(0, r.trigQ16 + 65535) >> 16);
    if (cfg_.pretrigger >= 0 && cfg_.mode != TrigMode::Single && at >= deepPre_ && r.length + 1 >= at + deepPost_) {   // последняя точка Peak и HD могла не успеть собраться
        const uint32_t cut = at - deepPre_;
        r.first += cut;
        r.start = (r.start + cut) % r.capacity;
        r.length = std::min(deepPre_ + deepPost_, r.length - cut);
        r.trigQ16 -= int64_t(cut) << 16;
    }
    rec_ = r;
    if (triggered) {
        const uint64_t at = hwStart_ + trigAt_ * cfg_.period;
        if (haveLastTrig_ && !stream() && at > lastTrigTime_) learnInterval(at - lastTrigTime_);
        lastTrigTime_ = at;
        haveLastTrig_ = true;
        missed_ = false;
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
