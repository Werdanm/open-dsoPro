// Обмен отладчика против модели прибора: она видит только такты и биты на двух проводах, как настоящий процессор.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "dap.hpp"
#include "net.hpp"
#include "ota.hpp"
#include "store.hpp"
#include "usb.hpp"
#include "ws.hpp"

using Bytes = std::vector<uint8_t>;
int failures = 0, checks = 0;
#define CHECK(x) (++checks, (x) ? void() : (++failures, void(std::printf("FAIL %d: %s\n", __LINE__, #x))))

/** Отладочная часть Cortex-M3 на уровне битов. */
struct Target {
    std::map<uint32_t, uint32_t> memory;
    uint32_t csw = 0, tar = 0, rdbuff = 0, ctrl = 0, now = 0, hz = 0;
    int waits = 0, badParity = 0, clash = 0;                  // ответить WAIT, испортить чётность, оба держат провод
    int cut = -1;                                             // через сколько обращений прибор замолчит
    bool alive = true, on = false, held = false;
    std::vector<uint32_t> writes;
    uint32_t flag = 0, chunks = 0;                            // прибор отдаёт куски: сразу после очистки флага готов следующий

    enum { Lost, Idle, Request, Turn, Ack, Read, ReadTurn, WriteTurn, Write } state = Lost;
    unsigned bit = 0, ones = 0, head = 0, ack = 0;
    uint64_t data = 0;
    bool driven = true;

    void connect(bool v) { on = v; }
    void clock(uint32_t v) { hz = v; }
    void reset(bool v) { held = v; }
    uint8_t state8() const { return 0x83; }
    uint32_t micros() { return now += 1; }
    void sleep(uint32_t us) { now += us; }
    void drive(bool v) { driven = v; }

    uint32_t read() {
        const unsigned a = head >> 3 & 3;
        if (!(head & 2)) return a == 0 ? 0x1BA01477 : a == 1 ? ctrl | (ctrl & 0x50000000) << 1 : a == 3 ? rdbuff : 0;
        const uint32_t old = rdbuff;
        rdbuff = a == 0 ? csw : a == 1 ? tar : memory[tar];
        if (a == 3) step();
        return old;
    }
    void write(uint32_t v) {
        const unsigned a = head >> 3 & 3;
        if (!(head & 2)) { if (a == 1) ctrl = v; return; }
        if (a == 0) csw = v; else if (a == 1) tar = v; else { memory[tar] = v; writes.push_back(tar); if (tar == flag && chunks && --chunks) memory[tar] = chunks == 1 ? 2 : 1; step(); }
    }
    void step() { if (csw & 0x30) tar = (tar & ~0x3FFu) | ((tar + 4) & 0x3FF); }

    void put(bool b) {
        ones = b ? ones + 1 : 0;
        if (!driven) ++clash;
        if (ones >= 50) { state = Lost; return; }
        switch (state) {
            case Lost: if (!b && was50) state = Idle; break;
            case Idle: if (b) { state = Request; head = 1; bit = 1; } break;
            case Request:
                head |= unsigned(b) << bit;
                if (++bit < 8) break;
                if (cut >= 0 && cut-- == 0) alive = false;
                {
                    const unsigned r = head >> 1 & 15, p = (r ^ r >> 1 ^ r >> 2 ^ r >> 3) & 1;
                    if ((head >> 5 & 1) != p || head >> 6 != 2 || !alive) { state = Lost; was50 = false; return; }
                }
                state = Turn;
                break;
            case Write:
                data |= uint64_t(b) << bit;
                if (++bit < 33) break;
                if (__builtin_parityll(data)) { std::printf("чётность записи\n"); ++failures; }
                write(uint32_t(data));
                state = Idle;
                break;
            default: ++clash;
        }
        if (ones == 49) was50 = true;
    }
    bool was50 = false;
    bool get() {
        if (driven) ++clash;
        switch (state) {
            case Turn: state = Ack; bit = 0; ack = waits > 0 ? 2 : 1; if (waits > 0) --waits; return true;
            case Ack: {
                const bool b = ack >> bit & 1;
                if (++bit < 3) return b;
                bit = 0;
                if (ack != 1) state = ReadTurn;
                else if (head & 4) {
                    const uint32_t v = read();
                    data = v | uint64_t(__builtin_parity(v)) << 32;
                    if (badParity && !--badParity) data ^= uint64_t(1) << 32;
                    state = Read;
                } else { state = WriteTurn; data = 0; }
                return b;
            }
            case Read: { const bool b = data >> bit & 1; if (++bit == 33) state = ReadTurn; return b; }
            case ReadTurn: state = Idle; return true;
            case WriteTurn: state = Write; bit = 0; return true;
            default: return true;                             // никто не отвечает, провод подтянут к единице
        }
    }
};
struct Pins : Target {
    uint8_t state() { return state8(); }
    bool crossed = false;                                     // провода перепутаны: прибор ничего не слышит, на SWDIO ноль
    int swaps = 0;
    void swap() { crossed = !crossed; ++swaps; }
    void out(uint32_t v, unsigned n) { if (!crossed) for (; n--; v >>= 1) put(v & 1); }
    uint32_t in(unsigned n) { if (crossed) return 0; uint32_t v = 0; for (unsigned i = 0; i < n; ++i) v |= uint32_t(get()) << i; return v; }
};

struct Rig {
    Pins t;
    dap::Dap<Pins> d{t};
    uint8_t out[dap::kPacket + 16];
    Bytes send(const Bytes& c) {
        CHECK(dap::commandLength(c.data(), c.size()) == c.size());
        for (size_t i = 0; i < c.size(); ++i) if (dap::commandLength(c.data(), i) != dap::kIncomplete) { CHECK(!"обрывок принят за целую команду"); break; }
        const size_t n = d.execute(c.data(), c.size(), out);
        CHECK(n <= dap::kPacket);
        return Bytes(out, out + n);
    }
    void start() {
        CHECK(send({0x02, 1}) == Bytes({2, 1}));
        send({0x04, 0, 100, 0, 100, 0});
        Bytes line{0x12, 136};
        for (int i = 0; i < 7; ++i) line.push_back(255);
        line.push_back(0x9E); line.push_back(0xE7);
        for (int i = 0; i < 7; ++i) line.push_back(255);
        line.push_back(0);
        send(line);
        CHECK(send({5, 0, 1, 2}) == Bytes({5, 1, 1, 0x77, 0x14, 0xA0, 0x1B}));
        CHECK(send({5, 0, 1, 1, 0x12, 0, 0, 0x23}) == Bytes({5, 1, 1}));
    }
};
void add(Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> i * 8)); }
uint32_t word(const Bytes& b, size_t at) { return at + 4 <= b.size() ? dap::u32(b.data() + at) : 0xDEAD0000; }

void transfers() {
    Rig r;
    r.start();
    for (uint32_t i = 0; i < 600; ++i) r.t.memory[0x20000000 + i * 4] = i * 0x01234567 + 5;
    Bytes c{5, 0, 4, 5}; add(c, 0x20000008); c.insert(c.end(), {0x0F, 0x0F, 0x0F});       // три слова подряд
    Bytes a = r.send(c);
    CHECK(a.size() == 15 && a[1] == 4 && a[2] == 1);
    for (uint32_t i = 0; i < 3; ++i) CHECK(word(a, 3 + i * 4) == (i + 2) * 0x01234567 + 5);

    c = {5, 0, 6, 0x0F, 5}; add(c, 0x20000100); c.push_back(0x0D); add(c, 42); c.push_back(5); add(c, 0x20000100); c.insert(c.end(), {0x0F, 0x06});
    a = r.send(c);                                            // чтение, запись, чтение того же, регистр DP
    CHECK(a.size() == 15 && a[1] == 6 && a[2] == 1 && word(a, 3) == 5u * 0x01234567 + 5 && word(a, 7) == 42);

    r.t.waits = 40;                                           // память занята
    c = {5, 0, 2, 5}; add(c, 0x20000004); c.push_back(0x0F);
    CHECK(word(r.send(c), 3) == 0x01234567 + 5);
    r.t.waits = 1 << 30;
    a = r.send(c);
    CHECK(a[1] == 0 && a[2] == 2);
    r.t.waits = 0;
    r.t.badParity = 2;                                        // данные испорчены по дороге: второе чтение это само слово
    a = r.send(c);
    CHECK(a[2] == 8);
    CHECK(word(r.send(c), 3) == 0x01234567 + 5);

    r.t.memory[0x20000100] = 64 * 0x01234567 + 5;
    c = {6, 0, 0x58, 2, 0x0F};                                // 600 слов одной командой, адрес внутри 1 КБ ходит по кругу
    Bytes t{5, 0, 1, 5}; add(t, 0x20000000); r.send(t);
    a = r.send(c);
    CHECK(a.size() == 4 + 2400 && a[1] == 0x58 && a[2] == 2 && a[3] == 1);
    for (uint32_t i = 0; i < 600; ++i) if (word(a, 4 + i * 4) != (i % 256) * 0x01234567 + 5) { CHECK(!"блок"); break; }
    r.t.writes.clear();
    c = {6, 0, 3, 0, 0x0D}; add(c, 7); add(c, 8); add(c, 9);
    r.send(t);
    CHECK(r.send(c) == Bytes({6, 3, 0, 1}));
    CHECK(r.t.writes == std::vector<uint32_t>({0x20000000, 0x20000004, 0x20000008}) && r.t.memory[0x20000008] == 9);
    CHECK(r.send({6, 0, 0, 0, 0x0F}).size() == 4);
    CHECK(r.send({6, 0, 0xFF, 0xFF, 0x0F}) == Bytes({6, 0, 0, 8}));     // ответ не поместился бы
    CHECK(r.t.clash == 0);
}

void matching() {
    Rig r;
    r.start();
    r.t.memory[0x20000010] = 1;
    Bytes c{5, 0, 7, 0x20}; add(c, 3); c.push_back(1); add(c, 0x23000002); c.push_back(5); add(c, 0x20000010);   // как в dap.ts
    c.push_back(0x0F); c.push_back(0x1F); add(c, 1); c.push_back(0x0D); add(c, 0); c.push_back(0x0F);
    Bytes a = r.send(c);
    CHECK(a[1] == 7 && a[2] == 1 && word(a, 3) == 1 && word(a, 7) == 0);
    a = r.send(c);                                            // теперь там 0: до записи дойти не должны
    r.t.writes.clear();
    a = r.send(c);
    CHECK(a[1] == 4 && a[2] == 0x11 && a.size() == 7 && r.t.writes.empty());
}

void ownCommands() {
    Rig r;
    r.start();
    for (uint32_t i = 0; i < 2100; ++i) r.t.memory[0x20000000 + i * 4] = i * 0x01234567 + 5;
    Bytes c{0x80}; add(c, 0x20000008); c.push_back(1500 & 255); c.push_back(1500 >> 8);
    Bytes a = r.send(c);
    CHECK(a.size() == 4 + 6000 && a[1] == 1 && a[2] + a[3] * 256 == 1500);
    for (uint32_t i = 0; i < 1500; ++i) if (word(a, 4 + i * 4) != (i + 2) * 0x01234567 + 5) { CHECK(!"память"); break; }
    c[6] = 0xFF;                                              // не поместилось бы
    a = r.send(c);
    CHECK(a.size() == 4 && a[1] == 8);

    const uint32_t flag = 0x200003F0;                         // кусок переходит границу 1 КБ
    Bytes s{0x81}; add(s, flag); s.push_back(160); s.push_back(0);
    r.t.chunks = 15; r.t.flag = flag; r.t.memory[flag] = 1;   // в ответ влезает 12
    a = r.send(s);
    CHECK(a.size() == 4 + 12 * 640 && a[1] == 12 && a[2] == 1 && a[3] == 1);
    CHECK(word(a, 4) == 253u * 0x01234567 + 5 && word(a, 4 + 11 * 640 + 636) == 412u * 0x01234567 + 5);
    a = r.send(s);
    CHECK(a[1] == 3 && a[2] == 1 && a[3] == 2 && r.t.memory[flag] == 0);
    r.t.writes.clear();
    a = r.send(s);                                            // больше ничего нет: подождали и вернулись, ничего не записав
    CHECK(a == Bytes({0x81, 0, 1, 0}) && r.t.writes.empty());
    r.t.memory[flag] = 2;
    r.t.badParity = 90;                                       // кусок испорчен по дороге: остаётся в приборе
    a = r.send(s);
    CHECK(a[1] == 0 && a[2] == 8 && r.t.memory[flag] == 2);
    r.t.alive = false;
    CHECK(r.send(s)[2] == 7);
    CHECK(r.t.clash == 0);
}

// Обрыв на каждом обращении по очереди. Кусок либо отдан, либо остался в приборе, либо честно сказано, что неясно.
void cutStream() {
    const uint32_t flag = 0x20000100;
    Bytes s{0x81}; add(s, flag); s.push_back(4); s.push_back(0);
    int whole = 0, afterLast = 0;
    for (int cut = 0; cut < 60; ++cut) {
        Rig r;
        r.start();
        for (uint32_t i = 1; i <= 4; ++i) r.t.memory[flag + i * 4] = i;
        r.t.flag = flag; r.t.chunks = 2; r.t.memory[flag] = 1;
        r.t.cut = cut;
        const Bytes a = r.send(s);
        const bool unsure = a[2] != 1 && a[2] & 0x80;
        CHECK(a.size() == 4u + a[1] * 16u);
        const unsigned left = r.t.memory[flag] == 1 ? 2 : r.t.memory[flag] == 2 ? 1 : 0;   // сколько кусков прибор ещё держит
        CHECK(a[1] + left == 2 || (unsure && a[1] + left == 1));
        CHECK((a[3] == 2) == (a[1] == 2));                    // флаг 2 только тогда, когда последний кусок в ответе
        if (a[3] == 2 && a[2] != 1) ++afterLast;
        if (a[2] == 1) ++whole;
    }
    CHECK(afterLast > 0 && whole > 0);
}

void letters() {
    Rig r;
    r.start();
    uint8_t d[] = {0x88, 1, 0, 2, 0, 0xFF, 3}, out[64];
    for (size_t i = 0; i < 6; ++i) CHECK(!dap::letter(d, i).total);
    dap::Letter l = dap::letter(d, 7);
    CHECK(l.total == 6 && l.kind == 1 && l.size == 2);
    CHECK(dap::answer(r.d, l, out) == 8 && Bytes(out, out + 8) == Bytes({0x88, 0, 0, 4, 0, 2, 0, 2}));
    l.size = 1;                                               // команда обрывается: не читать дальше конверта
    CHECK(dap::answer(r.d, l, out) == 5 && out[4] == 0xFF);
    l.kind = 2; CHECK(dap::answer(r.d, l, out) == 4 && !out[1]);
    l.kind = 8; CHECK(dap::answer(r.d, l, out) == 4 && out[1] == 1);
    const uint8_t huge[] = {0x88, 1, 0xFF, 0xFF};
    CHECK(dap::letter(huge, 4).bad);
}

void wires() {
    Rig r;
    r.t.crossed = true;
    r.start();                                                // перепутанные провода программе не видны
    CHECK(!r.t.crossed && r.t.swaps == 1 && r.t.clash == 0);
    r.start();
    CHECK(r.t.swaps == 1);                                    // нашли один раз, дальше не трогаем
    r.t.alive = false;
    r.send({2, 1});
    CHECK(!r.t.crossed && r.t.swaps == 3);                    // прибор выключен: вернулись к прежнему
    r.t.alive = true;
    r.start();
    CHECK(r.t.swaps == 3 && r.t.clash == 0);
}

void broken() {
    Rig r;
    r.t.alive = false;
    r.send({2, 1});
    Bytes a = r.send({5, 0, 1, 2});
    CHECK(a == Bytes({5, 0, 7}));                             // тишина на проводах
    r.t.alive = true;
    r.start();
    CHECK(r.t.clash == 0);
    CHECK(r.send({0x11, 0, 0, 0, 0})[1] == 0xFF);
    CHECK(r.send({0x11, 0x80, 0x84, 0x1E, 0})[1] == 0 && r.t.hz == 2'000'000);
    r.send({0x10, 0, 0x80, 0, 0, 0, 0}); CHECK(r.t.held);
    r.send({0x10, 0x80, 0x80, 0, 0, 0, 0}); CHECK(!r.t.held);
    CHECK(r.send({0, 0xFF}) == Bytes({0, 2, 0, 2}));
    const uint8_t two[] = {3, 0, 1};                          // две команды слитно
    CHECK(dap::commandLength(two, 3) == 1 && dap::commandLength(two + 1, 2) == 2);
    CHECK(dap::commandLength((const uint8_t*)"\x88", 1) == dap::kUnknown);
}

void web() {
    uint8_t d[] = {0x82, 0x83, 1, 2, 3, 4, 6 ^ 1, 7 ^ 2, 8 ^ 3, 0x99};
    for (size_t i = 0; i < 9; ++i) { uint8_t c[10]; std::memcpy(c, d, 10); const auto f = ws::frame(c, i, 100); CHECK(!f.total && !f.bad); }
    const auto f = ws::frame(d, 10, 100);
    CHECK(f.total == 9 && f.code == 2 && f.size == 3 && f.data[0] == 6 && f.data[2] == 8);
    uint8_t open[] = {0x82, 0x03, 1, 2, 3}, big[] = {0x82, 0xFE, 0x40, 0, 0, 0, 0, 0};
    CHECK(ws::frame(open, 5, 100).bad && ws::frame(big, 8, 8192).bad);
    uint8_t h[4];
    CHECK(ws::head(h, 2, 125) == 2 && ws::head(h, 2, 300) == 4 && h[2] == 1 && h[3] == 44);
    const char* r = "GET / HTTP/1.1\r\nHost: dsopro.local:3240\r\nsec-websocket-KEY:  abc \r\n\r\n";
    CHECK(ws::header(r, "Sec-WebSocket-Key") == "abc" && ws::header(r, "Host") == "dsopro.local:3240" && ws::header(r, "Origin").empty());
    CHECK(ws::allowed("http://dsopro.local", "dsopro.local:3240", false) && ws::allowed("http://192.168.0.7", "192.168.0.7", false));
    CHECK(!ws::allowed("http://evil.com", "192.168.0.7", true) && !ws::allowed("http://evil.com", "evil.com", true));
    CHECK(!ws::allowed("https://192.168.0.7.evil.com", "192.168.0.7", true) && !ws::allowed("http://192.168.0.8", "192.168.0.7", true));
    CHECK(ws::allowed("null", "dsopro.local", true) && !ws::allowed("null", "dsopro.local", false) && ws::allowed("", "10.0.0.1:3240", false));
    CHECK(ws::allowed("http://dsopro", "dsopro", false) && !ws::allowed("http://evil", "evil", true) && !ws::allowed("http://dsopro.evil.com", "dsopro.evil.com", true));
    CHECK(ws::allowed({""}, {"dsopro.local"}) && !ws::allowed({"", true}, {"dsopro.local"}) && !ws::allowed({""}, {"", true}) && !ws::allowed({"null"}, {"dsopro.local"}));
    const ws::Field host{"dsopro.local"};
    CHECK(ws::allowed(ws::Field{"null"}, host, true) && !ws::allowed(ws::Field{"http://evil.com"}, host, true) && !ws::allowed(ws::Field{"", true}, host, true));
    CHECK(ws::trim("  a b \t") == "a b" && ws::trim("   ").empty() && ws::trim("").empty());
    CHECK(ws::quoted("a\"\\\n") == "\"a\\\"\\\\\\u000a\"");
}

void shelf() {
    CHECK(store::crc32((const uint8_t*)"123456789", 9) == 0xCBF43926);
    const store::Mark m = store::mark(219448, 7);
    CHECK(store::usable(m, 7) == 219448);
    CHECK(!store::usable(m, 8));                              // плату перепрошили: вшитая прошивка теперь другая
    store::Mark blank, bad = m;
    std::memset(&blank, 0xFF, sizeof blank);
    CHECK(!store::usable(blank, 7) && !store::usable(blank, ~0u));   // загрузка оборвалась: сектор отметки стёрт
    bad.size += 4;
    CHECK(!store::usable(bad, 7));
    CHECK(!store::usable(store::mark(store::kMost + 1, 7), 7) && !store::usable(store::mark(100, 7), 7));
}

void uploads() {
    struct Flash {
        Bytes d = Bytes(store::kSector + store::kMost, 0xFF);
        int left = -1;                                        // через сколько действий flash откажет
        bool fine() { return !left ? false : (left -= left > 0, true); }
        bool erase(size_t at, size_t n) { if (!fine()) return false; std::fill_n(d.begin() + at, n, 0xFF); return true; }
        bool write(size_t at, const void* s, size_t n) {
            if (!fine()) return false;
            for (size_t i = 0; i < n; ++i) d[at + i] &= static_cast<const uint8_t*>(s)[i];   // запись только гасит биты
            return true;
        }
        bool read(size_t at, void* o, size_t n) const { std::copy_n(d.begin() + at, n, static_cast<uint8_t*>(o)); return true; }
    } f;
    const auto file = [](size_t n, uint8_t seed) { Bytes b(n); for (size_t i = 0; i < n; ++i) b[i] = uint8_t(i * 7 + (i >> 8) + seed); return b; };
    store::Shelf s(f);
    const auto load = [&](const Bytes& b, size_t upTo = ~size_t(0)) {
        const uint32_t t = s.begin(b.size());
        for (size_t at = 0; at < b.size() && at < upTo; at += store::kSector)
            if (!s.put(t, at, b.data() + at, std::min(store::kSector, b.size() - at))) return false;
        return t != 0;
    };
    const auto holds = [&](const Bytes& b) { Bytes o(b.size()); return s.size() == b.size() && s.read(0, o.data(), o.size()) && o == b; };
    const Bytes one = file(10'000, 1), two = file(store::kSector * 2, 2);
    s.start(7);
    CHECK(!s.size() && load(one) && holds(one) && load(two) && holds(two));   // второй раз поверх первой, и ровно по границе сектора
    CHECK(!s.begin(100) && !s.begin(store::kMost + 1) && holds(two));         // отказ по размеру прежнюю не трогает
    uint8_t x[8];
    CHECK(!s.read(two.size() - 4, x, 8) && !s.read(two.size() + 1, x, 0));
    { store::Shelf again(f); again.start(7); CHECK(again.size() == two.size()); again.start(8); store::Shelf other(f); other.start(8); CHECK(!other.size()); }
    CHECK(load(one, 4096) && !s.size());                      // оборвалась на середине
    { store::Shelf again(f); again.start(7); CHECK(!again.size()); }
    const uint32_t old = s.begin(one.size());
    CHECK(s.put(old, 0, one.data(), 4096) && !s.put(old, 0, one.data(), 4096) && !s.put(old, 8192, one.data(), 1808) && !s.put(old, 4096, one.data(), 100));
    const uint32_t next = s.begin(two.size());                // начали другую: прежней дальше нельзя, а она своё закончит
    CHECK(!s.put(old, 4096, one.data(), 4096) && !s.put(0, 0, two.data(), 4096));
    CHECK(s.put(next, 0, two.data(), 4096) && !s.size() && s.put(next, 4096, two.data() + 4096, 4096) && holds(two) && !s.put(next, 8192, x, 0));
    for (int i = 0; i < 6; ++i) { f.left = i; CHECK(!load(two) && !s.size()); f.left = -1; }   // отказ flash на любом шаге
    CHECK(load(one) && holds(one));
    CHECK(load(file(store::kMost, 3)) && holds(file(store::kMost, 3)));
}

void network() {
    CHECK(net::power("34") == 34 && net::power("8") == 8 && net::power("78") == 78);
    CHECK(!net::power("") && !net::power("35") && !net::power("84") && !net::power("-4") && !net::power("034") && !net::power("3 "));
    net::Network n;
    CHECK(!net::parse(" home \npass word", n) && n.name == "home" && n.password == "pass word");
    CHECK(!net::parse("cafe\n", n) && n.password.empty());
    CHECK(net::parse("home", n) && net::parse(" \n12345678", n) && net::parse("home\n1234567", n) && net::parse("", n));
    CHECK(net::parse(std::string(33, 'a') + "\n12345678", n) && net::parse("a\n" + std::string(64, 'b'), n) && !net::parse(std::string(32, 'a') + "\n" + std::string(63, 'b'), n));
}

void boardUpdate() {
    struct Flash {
        Bytes d;
        int left = -1, opened = 0, closed = 0;
        bool fine() { return !left ? false : (left -= left > 0, true); }
        bool open() { ++opened; d.clear(); return fine(); }
        bool write(const uint8_t* s, size_t n) { if (!fine()) return false; d.insert(d.end(), s, s + n); return true; }
        bool close() { ++closed; return fine(); }
    } f;
    ota::Receiver r(f);
    Bytes file(ota::kLeast + 100);
    for (size_t i = 0; i < file.size(); ++i) file[i] = uint8_t(i * 5 + (i >> 8));
    file[0] = 0xE9; file[12] = 5; file[13] = 0;
    std::memcpy(&file[ota::kPassportAt], "dsoEsp320.4\0\0\0\0", 16);
    const auto send = [&](const Bytes& b, size_t upTo = ~size_t(0)) {
        uint32_t t = 0;
        auto last = r.Failed;
        for (size_t at = 0; at < b.size() && at < upTo; at += ota::kPiece)
            if (last = r.put(t, b.size(), at, b.data() + at, std::min(ota::kPiece, b.size() - at)); last == r.Failed || last == r.Foreign) break;
        return last;
    };
    CHECK(send(file) == r.Ready && f.d == file && f.closed == 1);
    for (const size_t at : {size_t(0), size_t(12), ota::kPassportAt}) { Bytes b = file; b[at] ^= 1; CHECK(send(b) == r.Foreign); }
    CHECK(send(Bytes(file.begin(), file.begin() + 5000)) == r.Foreign && f.opened == 1);   // чужой файл и слишком короткий flash не трогают
    Bytes huge(ota::kMost + 1); std::copy(file.begin(), file.end(), huge.begin()); CHECK(send(huge) == r.Foreign);
    uint32_t a = 0, b = 0;
    const size_t n = file.size();
    CHECK(r.put(a, n, 0, file.data(), 4096) == r.Taken && r.put(a, n, 8192, &file[8192], 4096) == r.Failed && r.put(a, n, 4096, &file[4096], 100) == r.Failed);
    CHECK(r.put(b, n, 0, file.data(), 4096) == r.Taken && r.put(a, n, 4096, &file[4096], 4096) == r.Failed && r.put(b, n, 4096, &file[4096], 4096) == r.Taken);
    CHECK(send(file, 8192) == r.Taken && f.closed == 1);      // оборвалась: запускать нечего
    for (int i = 0; i < 19; ++i) { f.left = i; CHECK(send(file) == r.Failed); f.left = -1; }   // 1 + 17 кусков + проверка
    CHECK(send(file) == r.Ready);
}

void usbFrames() {
    const auto pack = [](Bytes body) {
        Bytes out(body.size() + usb::kAround);
        std::copy(body.begin(), body.end(), out.begin() + 4);
        CHECK(usb::wrap(out.data(), body.size(), store::crc32) == out.size());
        return out;
    };
    const auto join = [](std::initializer_list<Bytes> parts) { Bytes all; for (const Bytes& p : parts) all.insert(all.end(), p.begin(), p.end()); return all; };
    const auto look = [] [[gnu::noinline]] (const Bytes& d) { return usb::letter(d.data(), d.size(), store::crc32); };
    const Bytes a = pack({2, 0, 9}), text = {'o', 'k', 0xA5, '\n'};
    CHECK(a == Bytes({0xA5, 0x5A, 3, 0, 2, 0, 9, a[7], a[8], a[9], a[10]}));
    for (size_t i = 0; i < a.size(); ++i) { const auto l = look(Bytes(a.begin(), a.begin() + i)); CHECK(!l.total && !l.skip); }   // по байту
    auto l = look(join({text, a, a}));                        // текст впереди, следом ещё кадр
    CHECK(l.skip == 4 && l.total == a.size() && l.size == 3 && l.body[2] == 9);
    CHECK(look(text).skip == 4 && look({'x', 0xA5}).skip == 1);   // последний байт может быть началом кадра
    Bytes bad = a;
    bad[6] ^= 1;
    l = look(join({bad, a}));                                 // испорченный пропускается, следующий цел
    CHECK(l.skip == bad.size() && l.total == a.size());
    l = look(join({{0xA5, 0x5A, 0, 0, 0xA5, 0x5A, 0xFF, 0xFF}, a}));   // невозможная длина
    CHECK(l.skip == 8 && l.total == a.size());
    const Bytes cut = join({Bytes(a.begin(), a.begin() + 6), a});  // хвост не пришёл: пока срок не вышел, это может быть и кадр
    CHECK(look(join({{0xA5, 0x5A, 200, 0, 1}, a})).total == 0);
    CHECK(look(Bytes(cut.begin() + 1, cut.end())).total == a.size());
    const Bytes most = pack(Bytes(usb::kMost, 7));
    CHECK(look(most).size == usb::kMost && look(pack({4})).size == 1);
}

int main() {
    transfers(); matching(); ownCommands(); cutStream(); letters(); wires(); broken(); web(); shelf(); uploads(); network(); boardUpdate(); usbFrames();
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
