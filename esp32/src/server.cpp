// Порт 3240: команды отладчика. По первым байтам видно, кто пришёл: браузер (WebSocket) или OpenOCD (elaphureLink).
#include "server.hpp"

#include <Arduino.h>
#include <atomic>
#include <lwip/sockets.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>

#include "dap.hpp"
#include "pins.hpp"
#include "ws.hpp"

namespace {
constexpr uint16_t kPort = 3240;
constexpr uint8_t kLink[4] = {0x8A, 0x65, 0x6C, 0x70};       // приветствие elaphureLink
constexpr uint16_t kBusy = 4001, kFromDisk = 4003;           // почему отказали, страница переводит их в слова: dap.ts
SwdPins pins;
dap::Dap<SwdPins> probe(pins);
uint8_t in[dap::kPacket + 2048], out[dap::kPacket + 16];
size_t have = 0;
std::atomic<bool> taken = false;

bool sendAll(int s, const uint8_t* d, size_t n) {
    while (n) {
        const int k = send(s, d, n, 0);
        if (k <= 0) return false;
        d += k;
        n -= size_t(k);
    }
    return true;
}
bool more(int s) {
    if (have == sizeof in) return false;
    const int k = recv(s, in + have, sizeof in - have, 0);
    if (k <= 0) return false;
    have += size_t(k);
    return true;
}
void drop(size_t n) { have -= n; memmove(in, in + n, have); }

/** Сколько ждать следующих байтов, 0 = без срока. */
void patience(int s, int seconds) {
    const timeval t{seconds, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
}
void refuse(int s) {
    static const char no[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    sendAll(s, reinterpret_cast<const uint8_t*>(no), sizeof no - 1);
}
/** Согласиться на WebSocket. */
bool greet(int s, std::string_view key) {
    const std::string text = std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t hash[20], code[40];
    size_t size = 0;
    mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), reinterpret_cast<const uint8_t*>(text.data()), text.size(), hash);
    mbedtls_base64_encode(code, sizeof code, &size, hash, sizeof hash);
    const std::string hello = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                              std::string(reinterpret_cast<char*>(code), size) + "\r\n\r\n";
    return sendAll(s, reinterpret_cast<const uint8_t*>(hello.data()), hello.size());
}
/** Согласиться и сразу закрыть с причиной: ответ с ошибкой браузер странице не показывает. */
void dismiss(int s, std::string_view key, uint16_t why) {
    const uint8_t bye[] = {0x88, 2, uint8_t(why >> 8), uint8_t(why)};
    if (!greet(s, key) || !sendAll(s, bye, sizeof bye)) return;
    shutdown(s, SHUT_WR);
    patience(s, 1);
    uint8_t rest[64];
    for (int i = 0; i < 8 && recv(s, rest, sizeof rest, 0) > 0; ++i) {}   // иначе непрочитанное оборвало бы связь раньше, чем дойдёт причина
}
/** Ключ WebSocket, если этой странице можно. Пустой: ответ уже отправлен. */
std::string_view admit(int s, std::string_view request) {
    const std::string_view key = ws::header(request, "Sec-WebSocket-Key"), origin = ws::header(request, "Origin"), host = ws::header(request, "Host");
    if (key.empty() || key.size() > 64 || !ws::allowed(origin, host, true)) { refuse(s); return {}; }
    if (!ws::allowed(origin, host, fileAllowed())) { dismiss(s, key, kFromDisk); return {}; }
    return key;
}

void browser(int s) {
    std::string_view request;
    for (;;) {
        request = {reinterpret_cast<char*>(in), have};
        const size_t end = request.find("\r\n\r\n");
        if (end != std::string_view::npos) { request = request.substr(0, end + 4); break; }
        if (have > 4000 || !more(s)) return;
    }
    const std::string_view key = admit(s, request);
    if (key.empty() || !greet(s, key)) return;
    drop(request.size());
    patience(s, 0);
    for (;;) {
        const ws::Frame f = ws::frame(in, have, dap::kPacket);
        if (f.bad) return;
        if (!f.total) { if (!more(s)) return; continue; }
        // Ответ пишем с запасом впереди: заголовок кадра встанет вплотную, и всё уйдёт одной отправкой.
        uint8_t* const body = out + 4;
        size_t n = 0;
        uint8_t kind = 2;
        if (f.code == 8) return;
        if (f.code == 9 && f.size < 126) { kind = 10; n = f.size; memcpy(body, f.data, n); }
        else if (f.code == 2) {
            const size_t whole = dap::commandLength(f.data, f.size);
            if (whole == dap::kUnknown || whole == dap::kIncomplete) { body[0] = 0xFF; n = 1; }
            else n = probe.execute(f.data, f.size, body);
        }
        drop(f.total);
        if (!n && kind == 2) continue;
        uint8_t head[4];
        const size_t h = ws::head(head, kind, n);
        memcpy(body - h, head, h);
        if (!sendAll(s, body - h, h + n)) return;
    }
}

void openocd(int s) {
    while (have < 12) if (!more(s)) return;
    if (in[4] | in[5] | in[6] | in[7]) return;                // единственная команда приветствия, 0
    uint8_t hello[12] = {};
    memcpy(hello, kLink, 4);
    hello[9] = 1;                                             // версия 1.0.0, более старые OpenOCD не принимает
    drop(12);
    patience(s, 0);
    if (!sendAll(s, hello, sizeof hello)) return;
    for (;;) {
        if (have && in[0] == dap::kEnvelope) {
            const dap::Letter l = dap::letter(in, have);
            if (l.bad) return;
            if (!l.total) { if (!more(s)) return; continue; }
            const size_t k = dap::answer(probe, l, out);
            drop(l.total);
            if (!sendAll(s, out, k)) return;
            continue;
        }
        const size_t n = dap::commandLength(in, have);
        if (n == dap::kIncomplete) { if (!more(s)) return; continue; }
        if (n == dap::kUnknown) {                             // длина неизвестна: считаем, что пришла она одна
            out[0] = 0xFF;
            have = 0;
            if (!sendAll(s, out, 1)) return;
            continue;
        }
        const size_t k = probe.execute(in, n, out);
        drop(n);
        if (k && !sendAll(s, out, k)) return;
    }
}

void serve(void* arg) {
    const int s = int(intptr_t(arg));
    have = 0;
    patience(s, 3);                                           // молчащий гость не должен держать прибор
    while (have < 4 && more(s)) {}
    if (have >= 4) {
        if (!memcmp(in, kLink, 4)) openocd(s);
        else if (!memcmp(in, "GET ", 4)) browser(s);
    }
    pins.reset(false);                                        // программа могла пропасть, удерживая сброс
    pins.connect(false);
    shutdown(s, SHUT_RDWR);
    close(s);
    taken = false;
    vTaskDelete(nullptr);
}

/** Прибор занят: сказать об этом странице. Буфер свой, общий сейчас у того, кто управляет. */
void turnAway(int s) {
    static char d[2048];
    size_t n = 0;
    patience(s, 1);
    while (n < sizeof d) {
        const int k = recv(s, d + n, sizeof d - n, 0);
        if (k <= 0) return;
        n += size_t(k);
        const std::string_view request(d, n);
        if (n >= 4 && request.substr(0, 4) != "GET ") return;
        if (request.find("\r\n\r\n") == std::string_view::npos) continue;
        const std::string_view key = admit(s, request);
        if (!key.empty()) dismiss(s, key, kBusy);
        return;
    }
}

void listenTask(void*) {
    pins.begin();
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(kPort);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    const int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) || listen(s, 2)) { log_e("port 3240 did not open"); vTaskDelete(nullptr); return; }
    for (;;) {
        const int c = accept(s, nullptr, nullptr);
        if (c < 0) { delay(100); continue; }
        // Прибор один, поэтому и программа одна. Пропавшую без прощания (телефон уснул) узнаём за 8 секунд.
        const int idle = 5, step = 1, tries = 3;
        const timeval slow{8, 0};
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        setsockopt(c, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
        setsockopt(c, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
        setsockopt(c, IPPROTO_TCP, TCP_KEEPINTVL, &step, sizeof step);
        setsockopt(c, IPPROTO_TCP, TCP_KEEPCNT, &tries, sizeof tries);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &slow, sizeof slow);
        for (int i = 0; taken && i < 20; ++i) delay(50);      // страницу перезагрузили: прошлое соединение вот-вот закроется
        if (taken) { turnAway(c); close(c); continue; }
        taken = true;
        if (xTaskCreate(serve, "dap", 8192, reinterpret_cast<void*>(intptr_t(c)), 5, nullptr) != pdPASS) { close(c); taken = false; }
    }
}
}  // namespace

void startDapServer() { xTaskCreate(listenTask, "dap-listen", 6144, nullptr, 5, nullptr); }
bool dapBusy() { return taken; }
