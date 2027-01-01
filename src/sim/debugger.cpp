#include "sim/debugger.hpp"

#include <winsock2.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../../tools/generator/src/command.hpp"
#include "core/hal.hpp"
#include "core/remote.hpp"
#include "sim/sim.hpp"

extern "C" volatile remote::Box remoteBox;

namespace debugger {
namespace {
constexpr uint32_t kRam = 0x20000000, kRamSize = 48 * 1024, kBoxAt = kRam + 0x2A40;   // ящик где-то в середине
SOCKET client = INVALID_SOCKET;
std::string in;

uint32_t read(uint32_t a) {
    if (a < kBoxAt || a + 4 > kBoxAt + sizeof(remote::Box)) return 0;
    uint32_t v;
    std::memcpy(&v, const_cast<uint8_t*>(reinterpret_cast<volatile uint8_t*>(&remoteBox)) + (a - kBoxAt), 4);
    return v;
}
}  // namespace

// Вместо ESP32 с tools/generator: те же команды и тот же сигнал. Нужен для tools/bench.py --sim и --gen.
std::string generate(const char* line) {
    static gen::Command c;
    static gen::Upload upload;
    static double from = 0;                               // нулевой импульс, его самого нет
    static std::vector<double> at;                        // Random: когда каждый импульс, секунды
    const double t = double(hal::now()) / hal::kCpuHz;
    if (!std::strcmp(line, "id")) return "0 ok dsogen 9";
    if (!std::strcmp(line, "freq")) return "0 ok " + (c.kind == gen::Kind::Square ? std::to_string(c.hz) + " " + std::to_string(c.duty) : "0 0");
    if (!std::strcmp(line, "sent") && c.kind == gen::Kind::Random) {
        const auto n = std::upper_bound(at.begin(), at.end(), t) - at.begin();
        return "0 ok " + std::to_string(n) + (n < std::ptrdiff_t(at.size()) ? " 1" : " 0");
    }
    if (!std::strcmp(line, "sent")) {
        uint64_t n = c.kind == gen::Kind::Pulses ? uint64_t((t - from) * 1e6 / c.periodUs) : 0;
        const bool busy = c.kind == gen::Kind::Pulses && (!c.count || n < c.count);
        if (c.count && n > c.count) n = c.count;
        return "0 ok " + std::to_string(n) + (busy ? " 1" : " 0");
    }
    if (!std::strncmp(line, "data ", 5)) return upload.load(line + 5) ? "0 ok" : "0 err data";
    gen::Command next;
    if (!gen::parse(line, next)) return "0 err command";
    c = next;
    from = t;
    switch (c.kind) {
        case gen::Kind::Off: sim::setSignal([](double) { return 0.0; }); break;
        case gen::Kind::Square:
            sim::setSignal([c = c](double at) { const double x = at * c.hz; return (x - std::floor(x)) * 1000 < c.duty ? 3.3 : 0.0; });
            break;
        case gen::Kind::Pwm:
            sim::setSignal([c = c, t0 = from](double at) {
                const double x = (at - t0) * c.hz, period = std::floor(x);
                return (x - period) * 1000 < gen::sweepDuty(c, float(std::fmod(period / c.hz * 1000, c.sweepMs))) ? 3.3 : 0.0; });
            break;
        case gen::Kind::Random: {
            at.clear();
            gen::Gaps gaps{c.seed};
            double when = from;
            for (uint32_t i = 0; i < c.count; ++i) at.push_back(when += gaps.next(c.periodUs, c.untilUs) * 1e-6);
            sim::setSignal([times = at, width = c.widthNs * 1e-9](double t) {
                const auto next = std::upper_bound(times.begin(), times.end(), t);
                return next != times.begin() && t - next[-1] < width ? 3.3 : 0.0; });
            break;
        }
        case gen::Kind::Dc: {
            std::vector<uint8_t> table(gen::kSamples);
            gen::levelTable(c, table.data());
            sim::setSignal([v = 0.08 + table[0] * 3.1 / 255](double) { return v; });
            break;
        }
        case gen::Kind::Sine: case gen::Kind::Wave: {
            const bool sine = c.kind == gen::Kind::Sine;
            std::vector<uint8_t> table(gen::kSamples);
            (sine ? gen::sineTable : gen::waveTable)(c, table.data());
            sim::setSignal([table, rate = sine ? double(c.hz) * gen::kPerPeriod : double(gen::waveRate(c))](double at) {
                return 0.08 + table[size_t(uint64_t(at * rate) % gen::kSamples)] * 3.1 / 255; });
            break;
        }
        case gen::Kind::Table: {
            std::vector<uint8_t> table(gen::kSamples);
            upload.fill(c, table.data());
            sim::setSignal([table, rate = double(c.rate)](double at) {
                return 0.08 + table[size_t(uint64_t(at * rate) % gen::kSamples)] * 3.1 / 255; });
            break;
        }
        case gen::Kind::Pulses:
            sim::setSignal([c = c, t0 = from](double at) {
                const double us = (at - t0) * 1e6;
                if (us < c.periodUs) return 0.0;
                const uint64_t n = uint64_t(us / c.periodUs);
                if (c.count && n > c.count) return 0.0;
                return (us - double(n) * c.periodUs) * 1000 < c.width(uint32_t(n)) ? 3.3 : 0.0; });
            break;
        case gen::Kind::Train: {
            double total = 0;
            for (const gen::Group& g : c.groups) total += double(g.repeat) * (g.highNs + g.lowNs);
            sim::setSignal([c = c, t0 = from, total](double at) {
                double ns = std::fmod((at - t0) * 1e9, total);
                if (ns < 0) return 0.0;
                for (const gen::Group& g : c.groups) {
                    const double period = double(g.highNs) + g.lowNs, all = period * g.repeat;
                    if (ns < all) return std::fmod(ns, period) < g.highNs ? 3.3 : 0.0;
                    ns -= all;
                }
                return 0.0; });
            break;
        }
    }
    return "0 ok";
}

namespace {
std::string run(const std::string& c) {
    if (c.rfind("gen ", 0) == 0) return generate(c.c_str() + 4);
    if (c.rfind("volts ", 0) == 0) { sim::setSignal([v = std::atof(c.c_str() + 6)](double) { return v; }); return "0 ok"; }   // любое: ЦАП генератора выше 3,3 В не даёт
    char name[32] = {};
    unsigned addr = 0, width = 0;
    int used = 0;
    if (std::sscanf(c.c_str(), "%31s %x %u %n", name, &addr, &width, &used) < 3 || width != 32 || addr % 4) return "1 bad command";
    const char* p = c.c_str() + used;
    if (!std::strcmp(name, "read_memory")) {
        const unsigned n = unsigned(std::atoi(p));
        if (addr < kRam || addr + n * 4 > kRam + kRamSize) return "1 out of range";
        std::string out = "0";
        char b[16];
        for (unsigned i = 0; i < n; ++i) { std::snprintf(b, sizeof b, " 0x%x", read(addr + i * 4)); out += b; }
        return out;
    }
    if (!std::strcmp(name, "write_memory") && *p == '{') {
        char* q = const_cast<char*>(p + 1);
        for (; *q && *q != '}'; addr += 4) {
            const uint32_t v = uint32_t(std::strtoul(q, &q, 0));
            if (addr < kBoxAt || addr + 4 > kBoxAt + sizeof(remote::Box)) return "1 out of range";
            reinterpret_cast<volatile uint32_t*>(&remoteBox)[(addr - kBoxAt) / 4] = v;
            while (*q == ' ') ++q;
        }
        return "0 ";
    }
    return "1 unknown command";
}
}  // namespace

bool listen(uint16_t port) {
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w)) return false;
    const SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);              // только этот компьютер
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) || ::listen(s, 1)) return false;
    fd_set f;
    FD_ZERO(&f);
    FD_SET(s, &f);
    const timeval t{30, 0};                                   // никто не пришёл: не висеть вечно
    if (select(0, &f, nullptr, nullptr, &t) > 0) client = accept(s, nullptr, nullptr);
    closesocket(s);
    return client != INVALID_SOCKET;
}

bool serve(int waitMs) {
    fd_set f;
    FD_ZERO(&f);
    FD_SET(client, &f);
    const timeval t{0, waitMs * 1000};
    if (select(0, &f, nullptr, nullptr, &t) <= 0) return true;
    char b[4096];
    const int n = recv(client, b, sizeof b, 0);
    if (n <= 0) return false;
    in.append(b, size_t(n));
    for (size_t e; (e = in.find('\x1a')) != std::string::npos; in.erase(0, e + 1)) {
        const std::string c = in.substr(0, e);               // set c [catch {КОМАНДА} r]; format ...
        const size_t from = c.find("catch {"), to = c.rfind("} r]");
        std::string out = from == std::string::npos || to == std::string::npos ? "1 bad wrapper" : run(c.substr(from + 7, to - from - 7));
        out += '\x1a';
        send(client, out.data(), int(out.size()), 0);
    }
    return true;
}
}  // namespace debugger
