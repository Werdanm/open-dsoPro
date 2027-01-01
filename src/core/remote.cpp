#include "core/remote.hpp"

#include <algorithm>
#include <cstring>

#include "core/app.hpp"
#include "core/files.hpp"
#include "core/hal.hpp"

// ПК находит ящик в памяти по этим двум словам, адрес ему знать не нужно.
extern "C" { volatile remote::Box remoteBox = {{0x4F736444, 0x31786F42}, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {}}; }

namespace remote {
bool mirroring = false;
dso::Acquisition* feed = nullptr;

namespace {
constexpr uint32_t kTapMs = 200;                          // дольше это уже удержание
constexpr uint64_t kPatience = uint64_t(hal::kCpuHz) * 2;     // ПК пропал: не ждать его вечно
bool aborted = false;
// Кнопок 12, старшие биты keyMask заняты признаками: в ОЗУ не осталось места и на одно лишнее слово.
constexpr uint16_t kButtons = 0xFFF, kUnseen = 0x1000, kHolding = 0x2000;   // ещё не видели; это удержание
uint16_t keyMask = 0;                                      // нажатые с ПК
uint64_t keyUntil = 0;                                     // пока нажатие не увидели, здесь его длина
uint32_t packed = 0;                                       // байт снимка в data, ещё не отданных

bool taken() {                                             // ждём, пока ПК заберёт прошлый кусок
    if (aborted) return false;
    for (const uint64_t from = hal::now(); remoteBox.full;) {
        hal::idle();
        if (feed) feed->poll();
        if (hal::now() - from > kPatience) { aborted = true; remoteBox.full = 0; return false; }
    }
    return true;
}

void publish(Kind kind, uint32_t bytes, bool last) {       // данные уже в data
    remoteBox.kind = uint32_t(kind);
    remoteBox.bytes = bytes;
    asm volatile("" ::: "memory");            // компилятор не должен поставить full раньше данных
    remoteBox.full = last ? 2 : 1;
}

bool send(Kind kind, int x, int y, int w, int h, const void* data, uint32_t bytes, bool last = false) {
    if (!taken()) return false;
    remoteBox.x = uint32_t(x); remoteBox.y = uint32_t(y);
    remoteBox.w = uint32_t(w); remoteBox.h = uint32_t(h);
    if (bytes) std::memcpy(const_cast<uint8_t*>(remoteBox.data), data, bytes);
    publish(kind, bytes, last);
    return true;
}

// Снимок пишется прямо в ящик: пока full = 0, data принадлежит прибору, и своего буфера не нужно.
void pack(uint32_t byte) {
    if (!packed && !taken()) return;
    remoteBox.data[packed++] = uint8_t(byte);
    if (packed == sizeof(Box::data)) { packed = 0; publish(Kind::Picture, sizeof(Box::data), false); }
}
void pack16(uint32_t v) { pack(v & 0xFF); pack(v >> 8); }
void packRect(int x, int y, int w, int h) { pack16(uint32_t(x)); pack(uint32_t(y)); pack16(uint32_t(w)); pack(uint32_t(h)); }
void packRun(uint32_t count, uint16_t color) { pack(count); pack16(color); }

void sendRecord(const dso::App& app) {
    if (app.running() || !app.inMemory()) return;             // при работе запись затирается
    const dso::Record& r = app.shown();
    uint16_t buf[sizeof(Box::data) / 2];
    const uint32_t width = r.store == dso::Store::Peak ? 2 : 1, most = uint32_t(std::size(buf)) / width;
    for (uint32_t i = 0; i < r.length; i += most) {
        const uint32_t n = std::min(most, r.length - i);
        for (uint32_t k = 0; k < n; ++k) {
            int lo, hi;
            r.span(i + k, lo, hi);
            buf[k * width] = uint16_t(lo);
            if (width == 2) buf[k * 2 + 1] = uint16_t(hi);
        }
        if (!send(Kind::Samples, int(i), 0, int(n), int(width), buf, n * width * 2)) return;
    }
}

void sendFlash() {
    const uint32_t id = hal::flashId(), log2 = id & 0xFF;     // третий байт кода: степень двойки
    if (log2 < 16 || log2 > 24) return;
    uint8_t buf[sizeof(Box::data)];
    const uint32_t size = 1u << log2;
    for (uint32_t a = 0; a < size; a += sizeof buf) {
        const uint32_t n = std::min<uint32_t>(sizeof buf, size - a);
        hal::flashRead(a, buf, n);
        if (!send(Kind::Bytes, int(a), int(size), 0, 0, buf, n)) return;
    }
}

void sendList() {
    uint32_t from = ~0u;
    dso::FileInfo f[8];
    uint32_t crc[8];
    while (const int n = dso::files::list(from, true, f, 8, crc)) {
        Text t;
        for (int i = 0; i < n; ++i) {
            char name[24];
            dso::put(dso::si(name, f[i].number(), 0, ""), f[i].kind() == dso::FileKind::Png ? ".png" : ".gz");
            t.add(name, f[i].size);
            dso::put(name + std::strlen(name), ".crc");
            t.add(name, crc[i]);
        }
        if (!send(Kind::Text, 0, 0, 0, 0, t.data(), t.size())) return;
        from = f[n - 1].key;
    }
    Text t;
    t.add("free", dso::files::freeKb());
    send(Kind::Text, 0, 0, 0, 0, t.data(), t.size());
}

void sendFile(uint32_t key) {
    dso::FileReader in;
    if (!in.open(key)) return;
    uint8_t buf[sizeof(Box::data) / 2];
    for (uint32_t a = 0; a < in.size(); a += sizeof buf) {
        const uint32_t n = std::min<uint32_t>(sizeof buf, in.size() - a);
        in.read(a, buf, n);
        if (!send(Kind::Bytes, int(a), int(in.size()), 0, 0, buf, n)) return;
    }
}

// Файл с ПК. Пишем, только когда захват стоит: запись во флеш надолго занимает процессор.
void receiveFile(const dso::App& app, uint32_t size) {
    Text t;
    const uint32_t number = dso::files::nextNumber();
    if (app.running() || !size || !number) {
        t.add("error", app.running() ? "running" : "refused");
    } else {
        dso::FileWriter w(dso::fileKey(number, dso::FileKind::Raw));
        for (uint32_t a = 0; a < size && w.error() == dso::FileWriter::Error::None;) {
            const uint32_t n = std::min<uint32_t>(sizeof(Box::data), size - a);
            if (!send(Kind::Need, int(a), 0, int(n), 0, nullptr, 0) || !taken()) return;
            for (uint32_t i = 0; i < n; ++i) w.put(remoteBox.data[i]);
            a += n;
        }
        if (w.commit()) t.add("number", number);
        else t.add("error", w.error() == dso::FileWriter::Error::Full ? "no space" : "flash");
    }
    send(Kind::Text, 0, 0, 0, 0, t.data(), t.size());
}

// Надписи и столбцы, пока их забирают, не меняются: кадр строит только App::tick, а отсюда обслуживается лишь захват.
void sendCurve(const dso::App& app) {
    const dso::Scene& s = app.scene();
    {
        Text t;
        const bool drawn = app.reportScreen(t);
        const auto fits = [&](uint32_t bytes) {
            if (t.room() >= bytes) return true;
            if (!send(Kind::Text, 0, 0, 0, 0, t.data(), t.size())) return false;
            t.clear();
            return true;
        };
        if (drawn) {                                          // цвета в порядке полей Theme, по четыре цифры
            constexpr int kColors = sizeof(dso::Theme) / sizeof(uint16_t);
            const uint16_t* const color = &s.theme->bg;
            char hex[kColors * 4 + 1];
            for (int i = 0; i < kColors * 4; ++i) hex[i] = "0123456789abcdef"[color[i / 4] >> (12 - i % 4 * 4) & 15];
            hex[kColors * 4] = 0;
            if (!fits(sizeof hex + 8)) return;
            t.add("theme", hex);
        }
        for (int i = 0; drawn && i < s.texts; ++i) {
            if (!fits(80)) return;                            // самая длинная надпись вместе с числами перед ней
            t.add(s.text[i]);
            if (feed) feed->poll();
        }
        if (!send(Kind::Text, 0, 0, 0, 0, t.data(), t.size(), !drawn) || !drawn) return;
    }
    constexpr int kMost = int(sizeof(Box::data) / sizeof(dso::Column));
    dso::Column c[kMost];
    for (int ref = s.ref ? 1 : 0; ref >= 0; --ref)            // луч последним: он есть всегда
        for (int x = 0; x < dso::kWaveW; x += kMost) {
            const int n = std::min(kMost, dso::kWaveW - x);
            for (int i = 0; i < n; ++i)
                if (!ref) c[i] = s.view ? s.view->col[x + i] : dso::Column{1, 0};
                else if (!s.ref->column(x + i, s.refStep, s.time.trigX, c[i])) c[i] = {1, 0};
            if (!send(Kind::Columns, x, ref, n, 0, c, uint32_t(n) * sizeof c[0], !ref && x + n == dso::kWaveW)) return;
        }
}
}  // namespace

void Text::raw(const char* s) { while (*s && n_ < sizeof buf_) buf_[n_++] = *s++; }
void Text::add(const char* name, const char* value) { raw(name); raw("="); raw(value); raw("\n"); }
void Text::add(const char* name, int64_t value) { raw(name); raw("="); number(value, "\n"); }
void Text::add(const dso::TextItem& t) {
    raw("text=");
    for (const int v : {int(t.x), int(t.y), int(t.font), int(t.color)}) number(v, ",");
    raw(t.text);
    raw("\n");
}
void Text::number(int64_t value, const char* end) {
    char b[24];
    char* p = b + sizeof b;
    *--p = 0;
    uint64_t v = value < 0 ? uint64_t(-value) : uint64_t(value);
    do { *--p = char('0' + v % 10); v /= 10; } while (v);
    if (value < 0) *--p = '-';
    raw(p);
    raw(end);
}

void sendPixels(int x, int y, int w, int h, const uint16_t* px) {
    packRect(x, y, w, h);
    for (const uint16_t* const end = px + w * h; px < end;) {
        const uint16_t color = *px;
        uint32_t n = 1;
        while (n < 255 && px + n < end && px[n] == color) ++n;
        packRun(n, color);
        px += n;
    }
}
void sendFill(int x, int y, int w, int h, uint16_t color) { packRect(x, y, w, h); packRun(0, color); }
void finish() {
    if (packed) publish(Kind::Picture, packed, true);     // остаток снимка, он же последний кусок
    else send(Kind::End, 0, 0, 0, 0, nullptr, 0, true);
    packed = 0;
}

uint16_t keys() {
    if (keyMask & kUnseen) { keyUntil += hal::now(); keyMask &= uint16_t(~kUnseen); }
    else if (keyMask && hal::now() >= keyUntil) keyMask = 0;
    return keyMask & kButtons;
}
void pollKeys() {
    remoteBox.ticks = uint32_t(hal::now() >> 12);
    const uint32_t ms = remoteBox.keyMs;
    if (!ms) return;
    // Удержание новая команда сменяет без отпускания: так его продлевают и добавляют к нему вторую кнопку. Короткое нажатие
    // всегда кончается само, иначе два подряд слились бы в одно. Пока не готово, команда ждёт в ящике.
    if (keyMask && (!(keyMask & kHolding) || keyMask & kUnseen || hal::now() >= keyUntil)) return;
    keyMask = uint16_t((remoteBox.keyMask & kButtons) | kUnseen | (ms > kTapMs ? kHolding : 0));
    keyUntil = uint64_t(std::min<uint32_t>(ms, 5000)) * 1000 * hal::kCyclesPerUs;
    remoteBox.keyMs = 0;
}

void service(dso::App& app, void (*board)(Text&)) {
    pollKeys();
    const Cmd cmd = Cmd(remoteBox.cmd);
    if (cmd == Cmd::None) return;
    const uint32_t arg = remoteBox.arg;
    remoteBox.cmd = 0;
    aborted = false;
    switch (cmd) {
        case Cmd::Info: {                     // один кусок без ожидания: захвату не мешает
            Text t;
            if (arg) board(t); else app.report(t);
            send(Kind::Text, 0, 0, 0, 0, t.data(), t.size(), true);
            return;
        }
        case Cmd::Shot: app.requestShot(); return;            // прибор сам выберет момент
        case Cmd::Record: sendRecord(app); break;
        case Cmd::Flash: sendFlash(); break;
        case Cmd::Files: case Cmd::Get:
            feed = dso::files::feed = app.keepFeeding();
            if (cmd == Cmd::Get) sendFile(arg); else sendList();
            finish();
            feed = dso::files::feed = nullptr;
            return;
        case Cmd::Put: receiveFile(app, arg); break;
        case Cmd::Delete: {
            uint32_t crc = 0;
            for (int i = 0; i < 4; ++i) crc |= uint32_t(remoteBox.data[i]) << i * 8;
            const char* const why = app.removeFile(arg, &crc);
            Text t;
            if (why) t.add("error", why); else t.add("deleted", 1);
            send(Kind::Text, 0, 0, 0, 0, t.data(), t.size(), true);
            return;
        }
        case Cmd::Reset: {
            const char* const why = app.resetSettings();
            Text t;
            if (why) t.add("error", why); else t.add("reset", 1);
            send(Kind::Text, 0, 0, 0, 0, t.data(), t.size(), true);
            return;
        }
        case Cmd::Calibrate: {
            const char* why = nullptr;
            if (arg == 1) app.endVolts();
            if (arg == 2) {
                int32_t v[6];
                for (int i = 0; i < 24; ++i) reinterpret_cast<uint8_t*>(v)[i] = remoteBox.data[i];
                why = app.writeVolts(v);
            }
            if (arg == 3) why = app.adjustZero();
            if (arg >= 8 && arg < 13) app.watchVolts(int(arg - 8));
            Text t;
            app.reportCalibration(t);
            if (why) t.add("error", why);
            send(Kind::Text, 0, 0, 0, 0, t.data(), t.size(), true);
            return;
        }
        case Cmd::Curve:
            feed = app.capturing();
            sendCurve(app);
            feed = nullptr;
            return;
        default: break;
    }
    finish();
}
}  // namespace remote
