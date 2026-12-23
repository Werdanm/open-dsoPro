#include "sim/debugger.hpp"

#include <winsock2.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/remote.hpp"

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
std::string run(const std::string& c) {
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
            if (addr < kBoxAt || addr + 4 > kBoxAt + offsetof(remote::Box, data)) return "1 out of range";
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
