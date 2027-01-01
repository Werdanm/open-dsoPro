// Команды отладчика. Порт 3240: по первым байтам видно, кто пришёл, браузер (WebSocket) или OpenOCD (elaphureLink).
// То же по USB: usb.hpp. Прибор один, поэтому и управляет кто-то один.
#include "server.hpp"

#include <Arduino.h>
#include <atomic>
#include <esp_rom_crc.h>
#include <lwip/sockets.h>
#include <mbedtls/base64.h>
#include <mbedtls/md.h>

#include "dap.hpp"
#include "pins.hpp"
#include "usb.hpp"
#include "ws.hpp"

namespace {
constexpr uint16_t kPort = 3240;
constexpr uint8_t kLink[4] = {0x8A, 0x65, 0x6C, 0x70};       // приветствие elaphureLink
constexpr uint16_t kBusy = 4001, kFromDisk = 4003;           // почему отказали, страница переводит их в слова: dap.ts
SwdPins pins;
dap::Dap<SwdPins> probe(pins);
uint8_t in[dap::kPacket + 2048], out[dap::kPacket + 16];
size_t have = 0;
enum class Owner : uint8_t { None, Net, Usb };
std::atomic<Owner> owner = Owner::None;                      // кто сейчас управляет прибором: только он трогает pins и probe
bool take(Owner who) { Owner none = Owner::None; return owner.compare_exchange_strong(none, who); }
void release() {
    pins.reset(false);                                        // программа могла пропасть, удерживая сброс
    pins.connect(false);
    owner = Owner::None;
}
/** Команда от страницы: одна и целая. Возвращает длину ответа, 0 = отвечать не надо. */
size_t obey(const uint8_t* d, size_t n, uint8_t* reply) {
    const size_t whole = dap::commandLength(d, n);
    if (whole == dap::kUnknown || whole == dap::kIncomplete) { reply[0] = 0xFF; return 1; }
    return probe.execute(d, n, reply);
}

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
    reached();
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
        else if (f.code == 2) n = obey(f.data, f.size, body);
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
    reached();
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
    shutdown(s, SHUT_RDWR);
    close(s);
    release();
    vTaskDelete(nullptr);
}

std::atomic<bool> usbYield = false;                          // прибор нужен по сети: если страница на USB молчит, отпустить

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
        bool mine = take(Owner::Net);
        for (int i = 0; !mine && i < 20; ++i) {               // страницу перезагрузили: прошлое соединение вот-вот закроется
            usbYield = true;                                  // и по USB могла остаться брошенная страница
            delay(50);
            mine = take(Owner::Net);
        }
        if (!mine) { turnAway(c); close(c); continue; }
        if (xTaskCreate(serve, "dap", 8192, reinterpret_cast<void*>(intptr_t(c)), 5, nullptr) != pdPASS) { close(c); owner = Owner::None; }
    }
}

// ---- USB
constexpr uint32_t kTailMs = 100;                            // кадр приходит за миллисекунды: не пришёл хвост, значит его и не будет
// Страница напоминает о себе каждые 2 с. Но давно скрытую вкладку браузер будит раз в минуту, а открытый вопрос confirm() останавливает её
// совсем: тогда прибор могут забрать по Wi-Fi. Запись в него при этом не идёт, во время неё команды следуют одна за другой.
constexpr uint32_t kSilentMs = 10'000;
constexpr uint32_t kUnplugMs = 500;                          // isPlugged() на миг пропадает и на исправном кабеле
TaskHandle_t usbTask = nullptr;
uint8_t usbIn[usb::kMost + usb::kAround], usbOut[usb::kMost + usb::kAround];
std::atomic<bool> asked = false;

uint32_t romCrc(const uint8_t* d, size_t n) { return esp_rom_crc32_le(0, d, n); }

void usbLeave() {
    if (owner != Owner::Usb) return;
    release();
    Serial.setTxTimeoutMs(0);                                 // дальше только диагностика, её никто не обязан читать
}
/** Отправить тело, лежащее в usbOut + 4. Не берут: страницы уже нет. */
void usbSend(size_t size) {
    const size_t n = usb::wrap(usbOut, size, romCrc);
    if (Serial.write(usbOut, n) != n) usbLeave();
}
void usbTell(uint8_t kind, uint8_t value) { usbOut[4] = kind; usbOut[5] = value; usbSend(2); }

void usbHear(const uint8_t* d, size_t n) {
    switch (d[0]) {
        case usb::kHello: {
            usbLeave();                                       // страницу перезагрузили: начать с чистого листа
            bool mine = take(Owner::Usb);
            reached();
            for (int i = 0; !mine && i < 20; ++i) { delay(50); mine = take(Owner::Usb); }   // прошлая могла уходить с Wi-Fi
            Serial.setTxTimeoutMs(100);
            usbTell(usb::kHello, !mine);
            if (!mine) Serial.setTxTimeoutMs(0);
            break;
        }
        case usb::kCommand: {
            if (owner != Owner::Usb) { usbTell(usb::kGone, 0); break; }
            usbOut[4] = usb::kCommand;
            if (const size_t k = obey(d + 1, n - 1, usbOut + 5)) usbSend(k + 1);
            break;
        }
        case usb::kGet: {
            if (owner != Owner::Usb) { usbTell(usb::kGone, 0); break; }
            if (n != 5) break;
            const uint32_t at = dap::u32(d + 1);
            const ScopePiece p = scopePiece(at, usbOut + 4 + 10, usb::kPiece);
            usbOut[4] = usb::kGet;
            usbOut[5] = p.packed;
            dap::put32(usbOut + 6, uint32_t(p.total));
            dap::put32(usbOut + 10, at);
            usbSend(10 + p.size);
            break;
        }
        case usb::kPut: case usb::kBoard: {
            if (owner != Owner::Usb) { usbTell(usb::kGone, 0); break; }
            if (n < 9) break;
            static uint32_t tickets[2] = {};
            const bool board = d[0] == usb::kBoard;
            const char* const why = (board ? putBoardPiece : putScopePiece)(tickets[board], dap::u32(d + 1), dap::u32(d + 5), d + 9, n - 9);
            const size_t k = why ? strlen(why) : 0;
            usbOut[4] = d[0];
            usbOut[5] = why != nullptr;
            if (k) memcpy(usbOut + 6, why, k);
            usbSend(2 + k);
            break;
        }
        case usb::kNet: {
            if (owner != Owner::Usb) { usbTell(usb::kGone, 0); break; }
            bool ok = true;
            const std::string s = netCommand({reinterpret_cast<const char*>(d + 1), n - 1}, true, ok);
            const size_t k = std::min(s.size(), usb::kMost - 2);
            usbOut[4] = usb::kNet;
            usbOut[5] = !ok;
            memcpy(usbOut + 6, s.data(), k);
            usbSend(2 + k);
            break;
        }
        case usb::kBye: usbLeave(); break;
    }
}

void usbLoop(void*) {
    size_t got = 0;
    uint32_t fresh = 0, heard = 0, plugged = 0;
    for (;;) {
        const size_t k = Serial.available() > 0 ? Serial.read(usbIn + got, sizeof usbIn - got) : 0;
        const uint32_t now = millis();
        if (Serial.isPlugged()) plugged = now;
        if (owner == Owner::Usb && (now - plugged > kUnplugMs || (usbYield && now - heard > kSilentMs))) usbLeave();
        usbYield = false;
        if (k) { fresh = now; got += k; }
        else if (got && now - fresh > kTailMs) { --got; memmove(usbIn, usbIn + 1, got); }   // искать следующий кадр внутри оборванного
        else { ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5)); continue; }
        for (;;) {
            const usb::Letter l = usb::letter(usbIn, got, romCrc);
            if (l.skip && owner != Owner::Usb) asked = true;  // клавиша в мониторе порта
            if (l.total) { usbHear(l.body, l.size); heard = millis(); }
            const size_t used = l.skip + l.total;
            got -= used;
            memmove(usbIn, usbIn + used, got);
            if (!l.total) break;
        }
    }
}
}  // namespace

void startDapServer() {
    pins.begin();
    xTaskCreate(listenTask, "dap-listen", 6144, nullptr, 5, nullptr);
    xTaskCreate(usbLoop, "dap-usb", 8192, nullptr, 5, &usbTask);
    Serial.onEvent(ARDUINO_HW_CDC_RX_EVENT, [](void*, esp_event_base_t, int32_t, void*) { xTaskNotifyGive(usbTask); });
}
bool holdScope() {
    bool mine = take(Owner::Net);
    for (int i = 0; !mine && i < 30; ++i) { usbYield = true; delay(50); mine = take(Owner::Net); }   // страница только что отключилась
    return mine;
}
void freeScope() { release(); }
bool dapBusy() { return owner != Owner::None; }
bool keyPressed() { return asked.exchange(false); }
