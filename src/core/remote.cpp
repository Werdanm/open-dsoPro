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
constexpr uint64_t kPatience = uint64_t(hal::kCpuHz) * 2;     // ПК пропал: не ждать его вечно
bool aborted = false;
uint16_t keyMask = 0;
uint64_t keyUntil = 0;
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
    while (const int n = dso::files::list(from, true, f, 8)) {
        Text t;
        for (int i = 0; i < n; ++i) {
            char name[24];
            dso::put(dso::si(name, f[i].number(), 0, ""), f[i].kind() == dso::FileKind::Png ? ".png" : ".gz");
            t.add(name, f[i].size);
        }
        if (!send(Kind::Text, 0, 0, 0, 0, t.data(), t.size())) return;
        from = f[n - 1].key;
    }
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
}  // namespace

void Text::raw(const char* s) { while (*s && n_ < sizeof buf_) buf_[n_++] = *s++; }
void Text::add(const char* name, const char* value) { raw(name); raw("="); raw(value); raw("\n"); }
void Text::add(const char* name, int64_t value) {
    char b[24];
    char* p = b + sizeof b;
    *--p = 0;
    uint64_t v = value < 0 ? uint64_t(-value) : uint64_t(value);
    do { *--p = char('0' + v % 10); v /= 10; } while (v);
    if (value < 0) *--p = '-';
    add(name, p);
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
    if (keyMask && hal::now() >= keyUntil) keyMask = 0;
    return keyMask;
}
void pollKeys() {
    remoteBox.ticks = uint32_t(hal::now() >> 12);
    if (const uint32_t ms = remoteBox.keyMs) {
        keyMask = uint16_t(remoteBox.keyMask & 0xFFF);
        keyUntil = hal::now() + uint64_t(std::min<uint32_t>(ms, 5000)) * 1000 * hal::kCyclesPerUs;
        remoteBox.keyMs = 0;
    }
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
        default: break;
    }
    finish();
}
}  // namespace remote
