#include "core/remote.hpp"

#include <algorithm>
#include <cstring>

#include "core/app.hpp"
#include "core/hal.hpp"

// ПК находит ящик в памяти по этим двум словам, адрес ему знать не нужно.
extern "C" { volatile remote::Box remoteBox = {{0x4F736444, 0x31786F42}, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {}}; }

namespace remote {
bool mirroring = false;
dso::Acquisition* feed = nullptr;

namespace {
constexpr uint64_t kPatience = uint64_t(hal::kCpuHz) * 2;     // ПК пропал: не ждать его вечно
bool aborted = false;
uint16_t keyMask = 0;
uint64_t keyUntil = 0;

bool send(Kind kind, int x, int y, int w, int h, const void* data, uint32_t bytes, bool last = false) {
    if (aborted) return false;
    for (const uint64_t from = hal::now(); remoteBox.full;) {
        hal::idle();
        if (feed) feed->poll();
        if (hal::now() - from > kPatience) { aborted = true; remoteBox.full = 0; return false; }
    }
    remoteBox.kind = uint32_t(kind);
    remoteBox.x = uint32_t(x); remoteBox.y = uint32_t(y);
    remoteBox.w = uint32_t(w); remoteBox.h = uint32_t(h);
    remoteBox.bytes = bytes;
    if (bytes) std::memcpy(const_cast<uint8_t*>(remoteBox.data), data, bytes);
    asm volatile("" ::: "memory");            // компилятор не должен поставить full раньше данных
    remoteBox.full = last ? 2 : 1;
    return true;
}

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
    const int rows = std::max(1, int(sizeof(Box::data) / 2) / w);
    for (int r = 0; r < h; r += rows) {
        const int n = std::min(rows, h - r);
        send(Kind::Pixels, x, y + r, w, n, px + r * w, uint32_t(w * n * 2));
    }
}
void sendFill(int x, int y, int w, int h, uint16_t color) { send(Kind::Fill, x, y, w, h, &color, 2); }
void finish() { send(Kind::End, 0, 0, 0, 0, nullptr, 0, true); }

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
        default: break;
    }
    finish();
}
}  // namespace remote
