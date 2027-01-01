// CMSIS-DAP, стандартный набор команд отладчика, поверх SWD: двух проводов к процессору прибора.
// Написано по описанию CMSIS-DAP и ADIv5. О железе не знает, поэтому проверяется на ПК: test/main.cpp.
//
// Pins должен уметь: out(v, n) и in(n) до 32 тактов с выводом или вводом, младший бит первым, drive(on) отпустить или занять SWDIO,
// swap() поменять SWCLK и SWDIO местами, clock(hz), micros(), sleep(us), pins(value, select) и reset(on).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dap {

constexpr size_t kPacket = 8192;                             // больше не бывает ни команды, ни ответа
constexpr size_t kIncomplete = 0, kUnknown = SIZE_MAX;
constexpr uint8_t kOk = 1, kWait = 2, kError = 8, kMismatch = 16;
constexpr uint32_t kPatienceUs = 5000;                       // сколько терпеть WAIT. Счёт в повторах зависел бы от частоты
constexpr uint32_t kChunkUs = 100'000;                       // и сколько ждать от прибора следующего куска

// Свои команды, номера для них отведены стандартом. Нужны, чтобы реже ходить по Wi-Fi: там каждый обмен стоит 5 мс.
//   0x80 адрес(4) слов(2)          прочитать память. Ответ: 0x80, код, прочитано слов(2), слова
//   0x81 адрес флага(4) слов(2)    забрать готовые куски, сколько влезет в ответ. Слово флага: 0 = не готов, 1 = готов, 2 = готов последний,
//                                  за ним сам кусок; забрав кусок, пишем во флаг 0. Ответ: 0x81, кусков, код, флаг последнего забранного,
//                                  куски подряд. Флаг 2 в ответе значит, что забрано всё, даже если код говорит о сбое после этого.
//                                  К коду прибавлено kUnsure, если неясно, узнал ли прибор, что кусок забрали.
constexpr uint8_t kReadMemory = 0x80, kStream = 0x81, kUnsure = 0x80;

inline uint32_t u16(const uint8_t* p) { return p[0] | p[1] << 8; }
inline uint32_t u32(const uint8_t* p) { return u16(p) | u16(p + 2) << 16; }
inline void put32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }

/** Сколько байт занимает первая команда. По TCP команды идут слитно, границ между ними нет. */
inline size_t commandLength(const uint8_t* d, size_t n) {
    const auto whole = [&](size_t size) { return n < size ? kIncomplete : size; };
    if (!n) return kIncomplete;
    switch (d[0]) {
        case 0x03: case 0x07: case 0x0A: return 1;
        case 0x00: case 0x02: case 0x13: return whole(2);
        case 0x01: case 0x09: return whole(3);
        case 0x11: return whole(5);
        case 0x04: case 0x08: return whole(6);
        case 0x10: return whole(7);
        case 0x12: return n < 2 ? kIncomplete : whole(2 + ((d[1] ? d[1] : 256) + 7) / 8);
        case 0x05: {
            if (n < 3) return kIncomplete;
            size_t at = 3;
            for (unsigned i = 0; i < d[2]; ++i) {
                if (at >= n) return kIncomplete;
                at += !(d[at] & 2) || d[at] & 0x10 ? 5 : 1;   // за записью и образцом для сравнения идёт слово
            }
            return whole(at);
        }
        case kReadMemory: case kStream: return whole(7);
        case 0x06: return n < 5 ? kIncomplete : whole(5 + (d[4] & 2 ? 0 : u16(d + 2) * 4));
        case 0x1D: {
            if (n < 2) return kIncomplete;
            size_t at = 2;
            for (unsigned i = 0; i < d[1]; ++i) {
                if (at >= n) return kIncomplete;
                const unsigned bits = d[at] & 63 ? d[at] & 63 : 64;
                at += d[at] & 0x80 ? 1 : 1 + (bits + 7) / 8;
            }
            return whole(at);
        }
        default: return kUnknown;
    }
}

template <class Pins>
class Dap {
public:
    explicit Dap(Pins& pins) : p_(pins) {}

    /** Одна целая команда. Возвращает длину ответа, он не длиннее kPacket. */
    size_t execute(const uint8_t* d, size_t n, uint8_t* out) {
        out[0] = d[0];
        out[1] = 0;
        switch (d[0]) {
            case 0x00: return info(d[1], out);
            case 0x01: return 2;
            case 0x02:
                if (d[1] > 1) return 2;                       // только SWD; 0 = на выбор отладчика
                p_.connect(true);
                findWires();
                out[1] = 1;
                return 2;
            case 0x03: p_.connect(false); return 2;
            case 0x04: idle_ = d[1]; waits_ = u16(d + 2); matches_ = u16(d + 4); return 2;
            case 0x05: return transfer(d, out);
            case 0x06: return block(d, n, out);
            case kReadMemory: return memory(u32(d + 1), u16(d + 5), out);
            case kStream: return stream(u32(d + 1), u16(d + 5), out);
            case 0x07: return 0;
            case 0x08: { uint32_t v = u32(d + 2); out[1] = access(0, &v) == kOk ? 0 : 0xFF; return 2; }
            case 0x09: p_.sleep(u16(d + 1)); return 2;
            case 0x0A: out[2] = 0; return 3;
            case 0x10: {
                if (d[2] & 0x80) p_.reset(!(d[1] & 0x80));
                const uint32_t us = u32(d + 3);
                p_.sleep(us < 3'000'000 ? us : 3'000'000);
                out[1] = p_.state();
                return 2;
            }
            case 0x11: if (const uint32_t hz = u32(d + 1)) p_.clock(hz); else out[1] = 0xFF; return 2;
            case 0x12: bits(d + 2, d[1] ? d[1] : 256); return 2;
            case 0x13: turn_ = (d[1] & 3) + 1; return 2;
            case 0x1D: return sequence(d, out);
            default: out[0] = 0xFF; return 1;
        }
    }

private:
    static size_t text(const char* s, uint8_t* out) {
        const size_t n = std::strlen(s) + 1;
        out[1] = uint8_t(n);
        std::memcpy(out + 2, s, n);
        return 2 + n;
    }
    static size_t info(uint8_t id, uint8_t* out) {
        switch (id) {
            case 1: return text("open-dsoPro", out);
            case 2: return text("open-dsoPro CMSIS-DAP", out);
            case 4: return text("2.1.0", out);
            case 9: return text(kFirmware, out);
            case 0xF0: out[1] = 1; out[2] = 1; return 3;      // умеем только SWD
            case 0xFE: out[1] = 1; out[2] = 4; return 3;
            case 0xFF: out[1] = 2; out[2] = 0; out[3] = 2; return 4;   // 512. Кому нужно больше, тот узнаёт нас по строке 9
            default: return 2;
        }
    }

    void bits(const uint8_t* d, unsigned n) {
        for (; n > 8; n -= 8) p_.out(*d++, 8);
        p_.out(*d, n);
    }
    size_t sequence(const uint8_t* d, uint8_t* out) {
        size_t in = 2, at = 2;
        for (unsigned k = 0; k < d[1]; ++k) {
            const uint8_t what = d[in++];
            const unsigned n = what & 63 ? what & 63 : 64;
            if (what & 0x80) {
                p_.drive(false);
                for (unsigned i = 0; i < n; i += 8) out[at++] = uint8_t(p_.in(n - i < 8 ? n - i : 8));
            } else {
                p_.drive(true);
                bits(d + in, n);
                in += (n + 7) / 8;
            }
        }
        p_.drive(true);
        return at;
    }

    /** Отвечает ли прибор, если подключиться заново. Номер отладочной части читается всегда, памяти это не касается. */
    bool answers() {
        for (int i = 0; i < 7; ++i) p_.out(0xFF, 8);
        p_.out(0xE79E, 16);                                   // с JTAG на SWD
        for (int i = 0; i < 7; ++i) p_.out(0xFF, 8);
        p_.out(0, 8);
        uint32_t id = 0;
        return once(2, &id) == kOk && id && ~id;
    }
    /** SWCLK и SWDIO могли припаять наоборот. Прибор молчит: пробуем так, а если и это не помогло, оставляем как было. */
    void findWires() {
        if (answers()) return;
        p_.swap();
        if (!answers()) p_.swap();
    }

    /** Одно обращение без повторов. request: бит 0 AP или DP, бит 1 чтение, биты 2-3 адрес. */
    uint8_t once(uint8_t request, uint32_t* v) {
        const unsigned r = request & 15, parity = (r ^ r >> 1 ^ r >> 2 ^ r >> 3) & 1;
        p_.out(0x81 | r << 1 | parity << 5, 8);               // старт, запрос, чётность, 0, 1
        p_.drive(false);
        const unsigned ack = p_.in(turn_ + 3) >> turn_;
        if (ack == kOk) {
            if (r & 2) {
                const uint32_t got = p_.in(32), sum = p_.in(1 + turn_) & 1;
                p_.drive(true);
                if (sum != uint32_t(__builtin_parity(got))) return kError;
                if (v) *v = got;
            } else {
                p_.in(turn_);
                p_.drive(true);
                p_.out(*v, 32);
                p_.out(uint32_t(__builtin_parity(*v)), 1);
            }
            for (unsigned i = 0; i < idle_; ++i) p_.out(0, 1);
            return kOk;
        }
        if (ack != kWait && ack != 4) { p_.in(32); p_.in(1); }                // ответа нет: если это всё-таки были данные, дать им кончиться
        p_.in(turn_);
        p_.drive(true);
        return uint8_t(ack);
    }

    uint8_t access(uint8_t request, uint32_t* v) {
        const uint32_t from = p_.micros();
        for (uint32_t i = 0;; ++i) {
            const uint8_t ack = once(request, v);
            if (ack != kWait || (i >= waits_ && p_.micros() - from > kPatienceUs)) return ack;
        }
    }

    static constexpr uint8_t kRdbuff = 0x0E;                  // чтение AP отдаёт результат прошлого чтения, последний лежит здесь
    void settle() { p_.out(0, 8); }   // отладочной части нужны такты, чтобы закончить начатое

    size_t transfer(const uint8_t* d, uint8_t* out) {
        const uint8_t* in = d + 3;
        size_t at = 3;
        unsigned done = 0;
        uint8_t ack = kOk;
        bool posted = false, wrote = false;
        uint32_t v = 0;
        const auto store = [&] { put32(out + at, v); at += 4; };
        for (; done < d[2]; ++done) {
            const uint8_t r = *in++;
            if (r & 2) {
                const bool match = r & 0x10, next = (r & 1) && !match;
                if (posted) {
                    ack = access(next ? r : kRdbuff, &v);
                    if (ack != kOk) break;
                    store();
                    posted = next;
                    if (next) continue;                       // этим же обращением заказано следующее слово
                }
                if (match) {
                    const uint32_t want = u32(in);
                    in += 4;
                    if (r & 1 && (ack = access(r, nullptr)) != kOk) break;
                    const uint32_t from = p_.micros();
                    for (uint32_t i = 0;; ++i) {
                        if ((ack = access(r, &v)) != kOk) break;
                        if ((v & mask_) == want) break;
                        if (i >= matches_ && p_.micros() - from > kPatienceUs) { ack |= kMismatch; break; }
                    }
                    if (ack != kOk) break;
                } else if (r & 1) {
                    if ((ack = access(r, nullptr)) != kOk) break;
                    posted = true;
                } else {
                    if ((ack = access(r, &v)) != kOk) break;
                    store();
                }
                wrote = false;
            } else {
                if (posted) {
                    posted = false;
                    if ((ack = access(kRdbuff, &v)) != kOk) break;
                    store();
                }
                v = u32(in);
                in += 4;
                if (r & 0x20) { mask_ = v; continue; }
                if ((ack = access(r, &v)) != kOk) break;
                wrote = true;
            }
        }
        if (ack == kOk && posted) { if ((ack = access(kRdbuff, &v)) == kOk) store(); }
        else if (ack == kOk && wrote) ack = access(kRdbuff, nullptr);
        settle();
        out[1] = uint8_t(done);
        out[2] = ack;
        return at;
    }

    size_t block(const uint8_t* d, size_t n, uint8_t* out) {
        const unsigned count = u16(d + 2);
        const uint8_t r = d[4];
        unsigned done = 0;
        uint8_t ack = kOk;
        size_t at = 4;
        uint32_t v = 0;
        if (4 + count * 4 > kPacket || n < 5) ack = kError;
        else if (r & 2) {
            if (count && r & 1) ack = access(r, nullptr);
            for (; done < count && ack == kOk; ++done) {
                ack = access(r & 1 && done + 1 == count ? kRdbuff : r, &v);
                if (ack != kOk) break;
                put32(out + at, v);
                at += 4;
            }
        } else {
            for (; done < count; ++done) {
                v = u32(d + 5 + done * 4);
                if ((ack = access(r, &v)) != kOk) break;
            }
            if (ack == kOk && count) ack = access(kRdbuff, nullptr);
        }
        settle();
        out[1] = uint8_t(done);
        out[2] = uint8_t(done >> 8);
        out[3] = ack;
        return at;
    }

    static constexpr uint8_t kCsw = 0x01, kTar = 0x05, kDrw = 0x0D, kDrwRead = 0x0F;
    static constexpr uint32_t kStay = 0x23000002, kGrow = 0x23000012;     // слова по 32 бита; адрес стоит на месте или растёт сам
    uint8_t set(uint8_t request, uint32_t v) { return access(request, &v); }

    /** Прочитать count слов. done: сколько прочитано верно. */
    uint8_t words(uint32_t a, unsigned count, uint8_t* out, unsigned& done) {
        uint8_t ack = kOk;
        for (done = 0; done < count;) {
            unsigned part = (0x400 - (a & 0x3FF)) / 4;        // сам адрес растёт только внутри 1 КБ
            if (part > count - done) part = count - done;
            if ((ack = set(kTar, a)) != kOk || (ack = access(kDrwRead, nullptr)) != kOk) return ack;
            for (unsigned i = 1; i <= part; ++i, ++done) {
                uint32_t v = 0;
                if ((ack = access(i == part ? kRdbuff : kDrwRead, &v)) != kOk) return ack;
                put32(out + done * 4, v);
            }
            a += part * 4;
        }
        return ack;
    }
    size_t memory(uint32_t a, unsigned count, uint8_t* out) {
        unsigned done = 0;
        uint8_t ack = kError;
        if (4 + count * 4 <= kPacket && (ack = set(kCsw, kGrow)) == kOk) ack = words(a, count, out + 4, done);
        settle();
        out[1] = ack;
        out[2] = uint8_t(done);
        out[3] = uint8_t(done >> 8);
        return 4 + done * 4;
    }
    size_t stream(uint32_t flag, unsigned count, uint8_t* out) {
        size_t at = 4;
        uint8_t ack = count && 4 + count * 4 <= kPacket ? kOk : kError, chunks = 0;
        uint32_t v = 0, last = 0;
        while (ack == kOk && last != 2 && at + count * 4 <= kPacket && chunks < 255) {
            if ((ack = set(kCsw, kStay)) != kOk || (ack = set(kTar, flag)) != kOk || (ack = access(kDrwRead, nullptr)) != kOk) break;
            for (const uint32_t from = p_.micros(); (ack = access(kDrwRead, &v)) == kOk && !v && p_.micros() - from < kChunkUs;) p_.sleep(20);
            if (ack != kOk || !v) break;
            unsigned done = 0;
            if ((ack = access(kRdbuff, nullptr)) != kOk || (ack = set(kCsw, kGrow)) != kOk || (ack = words(flag + 4, count, out + at, done)) != kOk) break;
            if ((ack = set(kTar, flag)) != kOk) break;        // до этого места прибор ещё не знает, что кусок забрали
            if ((ack = set(kDrw, 0)) != kOk || (ack = access(kRdbuff, nullptr)) != kOk) { ack |= kUnsure; break; }
            at += count * 4;
            ++chunks;
            last = v;
        }
        if (ack == kOk) ack = set(kCsw, kGrow);
        settle();
        out[1] = chunks;
        out[2] = ack;
        out[3] = uint8_t(last);
        return at;
    }

public:
    static constexpr const char* kFirmware = "open-dsoPro esp32 0.1";
private:
    Pins& p_;
    unsigned idle_ = 0, turn_ = 1;
    uint32_t waits_ = 100, matches_ = 0, mask_ = 0;
};

// elaphureLink 1.0, так говорит OpenOCD. Команды идут в конверте: 0x88, вид, длина(2, старший байт первым), содержимое.
// В ответе вместо вида 0 или ошибка.
constexpr uint8_t kEnvelope = 0x88, kPlain = 1, kEnter = 2;     // обычная команда отладчика, начало работы
struct Letter { size_t total = 0; uint8_t kind = 0; const uint8_t* data = nullptr; size_t size = 0; bool bad = false; };

/** total = 0: пришёл не весь. */
inline Letter letter(const uint8_t* d, size_t n) {
    Letter l;
    if (n < 4) return l;
    l.size = size_t(d[2] << 8 | d[3]);
    l.bad = l.size > kPacket;
    if (l.bad || n < 4 + l.size) return l;
    l.kind = d[1];
    l.data = d + 4;
    l.total = 4 + l.size;
    return l;
}
template <class Probe>
size_t answer(Probe& probe, const Letter& l, uint8_t* out) {
    size_t n = 0;
    uint8_t status = 0;
    if (l.kind == kPlain) {
        const size_t whole = commandLength(l.data, l.size);
        if (whole == kUnknown || whole == kIncomplete) { out[4] = 0xFF; n = 1; }
        else n = probe.execute(l.data, l.size, out + 4);
    } else if (l.kind != kEnter) status = 1;                  // ускоренная запись flash и прочее: не умеем, OpenOCD обойдётся
    out[0] = kEnvelope; out[1] = status; out[2] = uint8_t(n >> 8); out[3] = uint8_t(n);
    return 4 + n;
}

}  // namespace dap
