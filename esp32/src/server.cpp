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
constexpr uint8_t kEnvelope = 0x88, kCommand = 1, kEnter = 2;   // elaphureLink 1.0: обычная команда отладчика, начало работы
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

void browser(int s) {
    std::string_view request;
    for (;;) {
        request = {reinterpret_cast<char*>(in), have};
        const size_t end = request.find("\r\n\r\n");
        if (end != std::string_view::npos) { request = request.substr(0, end + 4); break; }
        if (have > 4000 || !more(s)) return;
    }
    const std::string_view key = ws::header(request, "Sec-WebSocket-Key");
    if (key.empty() || key.size() > 64 || !ws::allowed(ws::header(request, "Origin"), ws::header(request, "Host"), true)) {
        static const char no[] = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(s, reinterpret_cast<const uint8_t*>(no), sizeof no - 1);
        return;
    }
    const std::string text = std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    uint8_t hash[20], code[40];
    size_t size = 0;
    mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), reinterpret_cast<const uint8_t*>(text.data()), text.size(), hash);
    mbedtls_base64_encode(code, sizeof code, &size, hash, sizeof hash);
    const std::string hello = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
                              std::string(reinterpret_cast<char*>(code), size) + "\r\n\r\n";
    drop(request.size());
    if (!sendAll(s, reinterpret_cast<const uint8_t*>(hello.data()), hello.size())) return;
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
    if (!sendAll(s, hello, sizeof hello)) return;
    for (;;) {
        // С версии 1.0 команды идут в конверте: 0x88, вид, длина(2, старший байт первым), содержимое. В ответе вместо вида 0 или ошибка.
        if (have && in[0] == kEnvelope) {
            const size_t size = have < 4 ? 0 : size_t(in[2] << 8 | in[3]);
            if (size > dap::kPacket) return;
            if (have < 4 || have < 4 + size) { if (!more(s)) return; continue; }
            size_t k = 0;
            uint8_t status = 0;
            if (in[1] == kCommand) {
                const size_t whole = dap::commandLength(in + 4, size);
                if (whole == dap::kUnknown || whole == dap::kIncomplete) { out[4] = 0xFF; k = 1; }
                else k = probe.execute(in + 4, size, out + 4);
            } else if (in[1] != kEnter) status = 1;           // ускоренная запись flash и прочее: не умеем, OpenOCD обойдётся
            drop(4 + size);
            out[0] = kEnvelope; out[1] = status; out[2] = uint8_t(k >> 8); out[3] = uint8_t(k);
            if (!sendAll(s, out, 4 + k)) return;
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

void listenTask(void*) {
    pins.begin();
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(kPort);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    const int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) || listen(s, 2)) { log_e("порт 3240 не открылся"); vTaskDelete(nullptr); return; }
    for (;;) {
        const int c = accept(s, nullptr, nullptr);
        if (c < 0) { delay(100); continue; }
        // Прибор один, поэтому и программа одна. Пропавшую без прощания (телефон уснул) узнаём за 8 секунд.
        const int idle = 5, step = 1, tries = 3;
        const timeval patience{8, 0};
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        setsockopt(c, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
        setsockopt(c, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
        setsockopt(c, IPPROTO_TCP, TCP_KEEPINTVL, &step, sizeof step);
        setsockopt(c, IPPROTO_TCP, TCP_KEEPCNT, &tries, sizeof tries);
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &patience, sizeof patience);
        for (int i = 0; taken && i < 20; ++i) delay(50);      // страницу перезагрузили: прошлое соединение вот-вот закроется
        if (taken) { close(c); continue; }
        taken = true;
        if (xTaskCreate(serve, "dap", 8192, reinterpret_cast<void*>(intptr_t(c)), 5, nullptr) != pdPASS) { close(c); taken = false; }
    }
}
}  // namespace

void startDapServer() { xTaskCreate(listenTask, "dap-listen", 4096, nullptr, 5, nullptr); }
bool dapBusy() { return taken; }
