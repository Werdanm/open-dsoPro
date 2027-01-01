// Плата при осциллографе: отладчик по Wi-Fi (server.cpp), страница прибора и настройка сети.
// Если сеть не задана или пропала, плата поднимает свою, open-dsoPro, и в ней открывает страницу настройки.
#include <Arduino.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <atomic>
#include <esp_app_desc.h>
#include <esp_http_server.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <ping/ping_sock.h>

#include "../../src/core/version.hpp"
#include "net.hpp"
#include "ota.hpp"
#include "server.hpp"
#include "store.hpp"
#include "usb.hpp"
#include "ws.hpp"

extern const uint8_t pageStart[] asm("_binary__pio_scope_html_gz_start"), pageEnd[] asm("_binary__pio_scope_html_gz_end");
extern const uint8_t scopeStart[] asm("_binary__pio_firmware_bin_gz_start"), scopeEnd[] asm("_binary__pio_firmware_bin_gz_end");
extern const uint8_t setupStart[] asm("_binary_src_setup_html_start"), setupEnd[] asm("_binary_src_setup_html_end");

// Паспорт прошивки на известном месте файла: по нему страница и плата отличают свою. Версию из него читает netState,
// и поэтому компоновщик его не выбрасывает.
extern const ota::Passport passport;
__attribute__((section(".rodata_custom_desc"), used)) const ota::Passport passport = [] {
    ota::Passport p{};
    for (int i = 0; i < 8; ++i) { p.magic[i] = ota::kMagic[i]; p.version[i] = dso::kVersion[i]; }
    return p;
}();
extern "C" bool verifyRollbackLater() { return true; }        // иначе библиотека признала бы новую прошивку годной сразу при запуске

namespace {
constexpr char kName[] = "dsopro", kOwnNet[] = "open-dsoPro", kOwnPassword[] = "dsopro123";   // пароль описан в документации
constexpr uint32_t kGiveUpMs = 20'000, kOwnOffMs = 60'000;
constexpr uint32_t kRetryMs = 12'000, kGuestMs = 300'000, kGuestRetryMs = 60'000;   // как часто искать свою сеть; гостю первые 5 минут не мешать
Preferences prefs;
DNSServer dns;
bool own = false, ownOk = false;                             // своя сеть нужна; библиотека подтвердила, что включила её
uint32_t since = 0;                                          // с какого времени связь есть или её нет
bool wasOnline = false;
uint32_t tried = 0, alone = 0;                               // когда подключались в последний раз; когда в нашей сети последний раз не было гостей
uint8_t tries = 0;                                           // сколько ещё раз попробовать только что заданную сеть, даже при госте
std::atomic<bool> fromDisk = false;
SemaphoreHandle_t lock;                                      // сеть меняют и главный цикл, и обработчики страниц
struct Lock { Lock() { xSemaphoreTake(lock, portMAX_DELAY); } ~Lock() { xSemaphoreGive(lock); } };

// Пробел в конце дописывает клавиатура телефона, а сетей с настоящим пробелом по краям почти не бывает.
String ssid() { String s = prefs.getString("ssid"); s.trim(); return s; }

volatile uint8_t reason = 0;                                 // почему не удалось подключиться, код WIFI_REASON
const char* why() {                                          // эти строки и ответы fail() переводит setup.html: менять вместе
    switch (reason) {
        case 0: return "";
        case WIFI_REASON_NO_AP_FOUND: return "network not found";
        case WIFI_REASON_AUTH_EXPIRE: case WIFI_REASON_AUTH_FAIL: case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: case WIFI_REASON_HANDSHAKE_TIMEOUT:
            return "probably a wrong password";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY: case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            return "unsuitable network security, check whether it needs a password";
        default: return "the router refused the connection";
    }
}

// У части дешёвых плат антенна плохо согласована: на полной мощности (19,5 дБм) их сети не видно даже рядом.
// Библиотека принимает мощность только при включённом радио, поэтому вызывать после WiFi.mode и softAP.
// Другую мощность можно выбрать на странице, но с неё плату может стать не слышно. Поэтому сначала она на пробу, см. net.hpp.
int power = net::kUsual, kept = net::kUsual;                 // какая сейчас и какая записана, в четвертях дБм
uint32_t trial = 0;                                          // с какого времени идёт проба
bool quieter() { return WiFi.setTxPower(wifi_power_t(power)); }

void ownNet(bool on) {
    if (on == own) return;
    own = on;
    if (on) {
        WiFi.mode(WIFI_AP_STA);
        ownOk = WiFi.softAP(kOwnNet, kOwnPassword);
        quieter();
        dns.start(53, "*", WiFi.softAPIP());                  // любое имя ведёт к нам: телефон сам предложит открыть страницу
    } else {
        dns.stop();
        WiFi.softAPdisconnect(true);
        ownOk = false;
    }
    Serial.printf("own network: %s\n", !on ? "off" : ownOk ? "on" : "failed to start");
}

void join() {
    const String name = ssid(), password = prefs.getString("password");
    WiFi.disconnect();
    tried = millis();
    if (name.length()) WiFi.begin(name.c_str(), password.length() ? password.c_str() : nullptr);
}

ws::Field field(httpd_req_t* r, const char* name) {
    char v[96];
    const esp_err_t e = httpd_req_get_hdr_value_str(r, name, v, sizeof v);
    return e == ESP_OK ? ws::Field{v} : ws::Field{"", e != ESP_ERR_NOT_FOUND};
}
esp_err_t fail(httpd_req_t* r, const char* status, const char* why) {
    httpd_resp_set_status(r, status);
    httpd_resp_set_type(r, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(r, why);
}
esp_err_t refuse(httpd_req_t* r) { return fail(r, "403 Forbidden", "The request is not from this page"); }
bool ours(httpd_req_t* r) { return ws::allowed(field(r, "Origin"), field(r, "Host")); }
/** Тело запроса целиком. false: ответ об ошибке уже отправлен или связь пропала. */
bool body(httpd_req_t* r, char* d, size_t most, size_t& n) {
    n = 0;
    if (r->content_len > most) { fail(r, "400 Bad Request", "The name or password is too long"); return false; }
    while (n < r->content_len) {
        const int k = httpd_req_recv(r, d + n, r->content_len - n);
        if (k <= 0) return false;
        n += size_t(k);
    }
    return true;
}
esp_err_t json(httpd_req_t* r, const std::string& s) {
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, s.data(), ssize_t(s.size()));
}

esp_err_t getSetup(httpd_req_t* r) {
    reached();
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    return httpd_resp_send(r, reinterpret_cast<const char*>(setupStart), setupEnd - setupStart);
}
esp_err_t getPage(httpd_req_t* r) {
    reached();
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    return httpd_resp_send(r, reinterpret_cast<const char*>(pageStart), pageEnd - pageStart);
}
// Проверка связи с роутером. Считает задача ping, начинают её под Lock.
struct Check { std::atomic<bool> running = false; std::atomic<uint32_t> sent = 0, got = 0, sum = 0, worst = 0; } check;
bool startCheck() {
    if (check.running) return true;
    esp_ping_config_t c = ESP_PING_DEFAULT_CONFIG();
    c.count = 20;
    c.interval_ms = 100;
    c.timeout_ms = 500;
    WiFi.gatewayIP().to_ip_addr_t(&c.target_addr);
    esp_ping_callbacks_t on{};
    on.on_ping_success = [](esp_ping_handle_t h, void*) {
        uint32_t ms = 0;
        esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &ms, sizeof ms);
        ++check.sent;
        ++check.got;
        check.sum += ms;
        if (ms > check.worst) check.worst = ms;
    };
    on.on_ping_timeout = [](esp_ping_handle_t, void*) { ++check.sent; };
    on.on_ping_end = [](esp_ping_handle_t h, void*) { check.running = false; esp_ping_delete_session(h); };
    esp_ping_handle_t h = nullptr;
    if (esp_ping_new_session(&c, &on, &h) != ESP_OK) return false;
    check.sent = check.got = check.sum = check.worst = 0;
    check.running = true;
    if (esp_ping_start(h) == ESP_OK) return true;
    check.running = false;
    esp_ping_delete_session(h);
    return false;
}

bool scanning = false, scanFailed = false;                   // поиск по просьбе с USB: идёт сам, обмен с прибором не ждёт
std::string nets = "[]";
std::string found(int n) {
    std::string s = "[";
    for (int i = 0; i < n && s.size() < 4000; ++i) if (WiFi.SSID(i).length()) s += (s.size() > 1 ? "," : "") + ws::quoted(WiFi.SSID(i).c_str());
    WiFi.scanDelete();
    return s + "]";
}
/** Начать поиск. Он идёт сам, итог забирает takeScan. Вызывать под Lock, как и её. */
void startScan() {
    if (scanning) return;
    if (WiFi.status() != WL_CONNECTED) { WiFi.disconnect(); delay(100); tried = millis(); }   // во время подключения поиск не работает
    nets = "[]";
    scanFailed = WiFi.scanNetworks(true) == WIFI_SCAN_FAILED;
    scanning = !scanFailed;
}
void takeScan() {
    if (!scanning) return;
    const int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_RUNNING) return;
    scanning = false;
    scanFailed = n < 0;
    nets = found(n);
}

std::string build() {                                        // номер сборки: начало её SHA-256, оно же лежит в файле
    char s[9];
    const uint8_t* h = esp_app_get_description()->app_elf_sha256;
    snprintf(s, sizeof s, "%02x%02x%02x%02x", h[0], h[1], h[2], h[3]);
    return s;
}
std::atomic<bool> onTrial = false;                           // новая прошивка, с которой ещё никто не связался
std::atomic<uint32_t> restartAt = 0;

/** Всё о плате и сети. Вызывать под Lock. */
std::string netState() {
    takeScan();
    const bool online = WiFi.status() == WL_CONNECTED;
    const auto number = [](const char* name, long v) { return ",\"" + std::string(name) + "\":" + std::to_string(v); };
    const uint32_t got = check.got;
    return "{\"ssid\":" + ws::quoted(ssid().c_str()) + ",\"connected\":" + (online ? "true" : "false") +
           ",\"ip\":" + ws::quoted(online ? WiFi.localIP().toString().c_str() : "") + ",\"why\":" + ws::quoted(online ? "" : why()) +
           ",\"file\":" + (fromDisk ? "true" : "false") + ",\"version\":" + ws::quoted(passport.version) + ",\"build\":\"" + build() + "\"" + number("up", millis() / 1000) + number("rssi", online ? WiFi.RSSI() : 0) + number("power", power) + number("kept", kept) +
           ",\"scan\":\"" + (scanning ? "running" : scanFailed ? "failed" : "done") + "\",\"nets\":" + nets +
           ",\"ping\":{\"running\":" + (check.running ? "true" : "false") + number("sent", check.sent) + number("got", got) +
           number("ms", got ? check.sum / got : 0) + number("worst", check.worst) + "}}";
}
/** Перейти в другую сеть. Вызывать под Lock. */
void change(const net::Network& to) {
    if (scanning) { WiFi.scanDelete(); scanning = false; }
    prefs.putString("ssid", to.name.c_str());
    prefs.putString("password", to.password.c_str());
    reason = 0;
    tries = 2;
    since = millis();
    wasOnline = false;
    join();
}
esp_err_t getWifi(httpd_req_t* r) {
    if (!ours(r)) return refuse(r);
    Lock l;
    return json(r, netState());
}
esp_err_t postScan(httpd_req_t* r) {                         // POST: с ним браузер всегда сообщает, с какого сайта запрос
    if (!ours(r)) return refuse(r);
    if (dapBusy()) return fail(r, "409 Conflict", "The scope is being controlled, a network scan would break the link");
    { Lock l; startScan(); }
    for (;;) {                                                // ждать без замка: под ним отвечает и USB
        delay(100);
        Lock l;
        takeScan();
        if (scanning) continue;
        return scanFailed ? fail(r, "503 Service Unavailable", "The network scan failed") : json(r, nets);
    }
}
esp_err_t postWifi(httpd_req_t* r) {
    if (!ours(r)) return refuse(r);
    char d[128];
    size_t n = 0;
    if (!body(r, d, sizeof d, n)) return ESP_FAIL;
    net::Network to;
    if (const char* const why = net::parse({d, n}, to)) return fail(r, "400 Bad Request", why);
    httpd_resp_sendstr(r, "ok");
    delay(300);                                               // ответу надо уйти до смены сети
    Lock l;
    change(to);
    return ESP_OK;
}
esp_err_t postNet(httpd_req_t* r) {
    if (!ours(r)) return refuse(r);
    char d[32];
    size_t n = 0;
    if (!body(r, d, sizeof d, n)) return ESP_FAIL;
    bool ok = true;
    const std::string s = netCommand({d, n}, false, ok);
    return ok ? json(r, s) : fail(r, "400 Bad Request", s.c_str());
}
esp_err_t postFile(httpd_req_t* r) {
    if (!ours(r)) return refuse(r);
    char d[4];
    size_t n = 0;
    if (!body(r, d, sizeof d, n)) return ESP_FAIL;
    fromDisk = n == 1 && d[0] == '1';
    Lock l;
    prefs.putBool("file", fromDisk);
    return httpd_resp_sendstr(r, "ok");
}
// ---- прошивка осциллографа: страница забирает её отсюда и кладёт сюда другую, по Wi-Fi или по USB
struct ScopeFlash {
    const esp_partition_t* part = nullptr;
    bool erase(size_t at, size_t n) { return esp_partition_erase_range(part, at, n) == ESP_OK; }
    bool write(size_t at, const void* d, size_t n) { return esp_partition_write(part, at, d, n) == ESP_OK; }
    bool read(size_t at, void* d, size_t n) const { return part && esp_partition_read(part, at, d, n) == ESP_OK; }
} scopeFlash;
store::Shelf shelf(scopeFlash);
SemaphoreHandle_t shelfLock;                                 // обработчики страниц сервер вызывает по одному, но есть ещё USB
struct ShelfLock { ShelfLock() { xSemaphoreTake(shelfLock, portMAX_DELAY); } ~ShelfLock() { xSemaphoreGive(shelfLock); } };
uint8_t piece[store::kSector];
constexpr char kWrongSize[] = "Not a scope firmware: wrong size", kNoRoom[] = "No room for the firmware",
               kNotTaken[] = "The ESP32 flash did not accept the firmware, or another upload has started";

void findShelf() {
    shelfLock = xSemaphoreCreateMutex();
    scopeFlash.part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "scope");
    shelf.start(store::crc32(scopeStart, scopeEnd - scopeStart));
}
/** Страница, открытая файлом с диска, для браузера чужая: без этого заголовка он не покажет ей даже отказ. */
bool admit(httpd_req_t* r) {
    const ws::Field origin = field(r, "Origin");
    if (origin.value == "null" || origin.value == "file://") httpd_resp_set_hdr(r, "Access-Control-Allow-Origin", "*");
    return ws::allowed(origin, field(r, "Host"), fromDisk);
}
esp_err_t getScope(httpd_req_t* r) {
    if (!admit(r)) return refuse(r);
    reached();
    httpd_resp_set_type(r, "application/octet-stream");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    size_t size;
    { ShelfLock l; size = shelf.size(); }
    if (!size) {
        httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
        return httpd_resp_send(r, reinterpret_cast<const char*>(scopeStart), scopeEnd - scopeStart);
    }
    for (size_t at = 0; at < size; at += sizeof piece) {
        const size_t n = std::min(sizeof piece, size - at);
        bool ok;
        { ShelfLock l; ok = shelf.size() == size && shelf.read(at, piece, n); }   // тем временем её могли заменить по USB
        if (!ok || httpd_resp_send_chunk(r, reinterpret_cast<const char*>(piece), ssize_t(n)) != ESP_OK) return ESP_FAIL;   // связь закроется, страница увидит обрыв
    }
    return httpd_resp_send_chunk(r, nullptr, 0);
}
esp_err_t postScope(httpd_req_t* r) {
    if (!admit(r)) return refuse(r);
    reached();
    if (!scopeFlash.part) return fail(r, "500 Internal Server Error", kNoRoom);
    const size_t size = r->content_len;
    uint32_t ticket;
    { ShelfLock l; ticket = shelf.begin(size); }
    if (!ticket) return fail(r, "400 Bad Request", kWrongSize);
    for (size_t at = 0; at < size;) {
        const size_t n = std::min(sizeof piece, size - at);
        for (size_t have = 0; have < n;) {
            const int k = httpd_req_recv(r, reinterpret_cast<char*>(piece) + have, n - have);
            if (k <= 0) return ESP_FAIL;
            have += size_t(k);
        }
        bool ok;
        { ShelfLock l; ok = shelf.put(ticket, at, piece, n); }
        if (!ok) return fail(r, "500 Internal Server Error", kNotTaken);
        at += n;
    }
    return httpd_resp_sendstr(r, "ok");
}
// ---- прошивка самой платы: ota.hpp
struct OtaFlash {
    esp_ota_handle_t h = 0;
    const esp_partition_t* to = nullptr;
    bool open() {
        if (h) esp_ota_abort(h);
        h = 0;
        to = esp_ota_get_next_update_partition(nullptr);
        return to && esp_ota_begin(to, OTA_WITH_SEQUENTIAL_WRITES, &h) == ESP_OK;
    }
    bool write(const uint8_t* d, size_t n) { return esp_ota_write(h, d, n) == ESP_OK; }
    bool close() {                                            // esp_ota_end сверяет SHA-256 всего файла
        const bool whole = esp_ota_end(h) == ESP_OK;
        h = 0;
        return whole && esp_ota_set_boot_partition(to) == ESP_OK;
    }
} otaFlash;
ota::Receiver receiver(otaFlash);

esp_err_t postBoard(httpd_req_t* r) {                         // странице с диска нельзя никогда: чужой сайт оставил бы плату себе
    if (!ours(r)) return refuse(r);
    reached();                                                // иначе библиотека не даст писать поверх прошивки, которая нужна для возврата
    if (!holdScope()) return fail(r, "409 Conflict", "The scope is being controlled by another program");
    struct Hold { bool on = true; ~Hold() { if (on) freeScope(); } } hold;
    const size_t size = r->content_len;
    uint32_t ticket = 0;
    size_t at = 0;
    do {
        const size_t n = std::min(sizeof piece, size - at);
        for (size_t have = 0; have < n;) {
            const int k = httpd_req_recv(r, reinterpret_cast<char*>(piece) + have, n - have);
            if (k <= 0) return ESP_FAIL;
            have += size_t(k);
        }
        if (const char* const why = putBoardPiece(ticket, size, at, piece, n)) return fail(r, "400 Bad Request", why);
        at += n;
    } while (at < size);
    hold.on = false;                                          // до перезапуска прибор никому
    return httpd_resp_sendstr(r, "ok");
}
esp_err_t lost(httpd_req_t* r, httpd_err_code_t) {            // сюда попадает и проверка интернета, которую делает телефон
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", own ? "http://192.168.4.1/wifi" : "/");
    return httpd_resp_send(r, nullptr, 0);
}
}  // namespace

bool fileAllowed() { return fromDisk; }
void reached() { if (onTrial.exchange(false)) esp_ota_mark_app_valid_cancel_rollback(); }
const char* putBoardPiece(uint32_t& ticket, size_t total, size_t at, const uint8_t* d, size_t n) {
    ShelfLock l;
    switch (receiver.put(ticket, total, at, d, n)) {
        case receiver.Taken: return nullptr;
        case receiver.Foreign: return "Not a firmware of this board";
        case receiver.Failed: return "The firmware did not arrive whole, the old one stays";
        case receiver.Ready: break;
    }
    restartAt = millis() + 500;                               // ответу надо уйти
    return nullptr;
}
std::string netCommand(std::string_view c, bool cable, bool& ok) {
    reached();
    const auto no = [&](const char* why) { ok = false; return std::string(why); };
    Lock l;
    if (c == "state") return netState();
    if (c == "ping") {
        if (WiFi.status() != WL_CONNECTED) return no("The board is not connected to a network");
        return startCheck() ? netState() : no("The network check did not start");
    }
    if (c.starts_with("power ")) {
        const int next = net::power(c.substr(6)), was = power;
        if (!next) return no("No such transmit power");
        power = next;
        if (!quieter()) { power = was; return no("The transmit power did not change"); }
        trial = millis();
        return netState();
    }
    if (c.starts_with("keep ")) {
        if (net::power(c.substr(5)) != power) return no("The trial of the transmit power is over");
        if (power != kept) prefs.putChar("power", int8_t(kept = power));
        return netState();
    }
    if (!cable) return no("Unknown command");
    if (c == "scan") {
        startScan();
        return netState();
    }
    if (c.starts_with("wifi\n")) {
        net::Network to;
        if (const char* const why = net::parse(c.substr(5), to)) return no(why);
        change(to);
        return netState();
    }
    return no("Unknown command");
}
ScopePiece scopePiece(size_t at, uint8_t* out, size_t room) {
    ShelfLock l;
    const bool packed = !shelf.size();
    ScopePiece p{packed, packed ? size_t(scopeEnd - scopeStart) : shelf.size(), 0};
    if (at >= p.total) return p;
    const size_t n = std::min(room, p.total - at);
    if (packed) memcpy(out, scopeStart + at, n);
    else if (!shelf.read(at, out, n)) return p;
    p.size = n;
    return p;
}
const char* putScopePiece(uint32_t& ticket, size_t total, size_t at, const uint8_t* d, size_t n) {
    if (!scopeFlash.part) return kNoRoom;
    ShelfLock l;
    if (!at && !(ticket = shelf.begin(total))) return kWrongSize;
    return shelf.put(ticket, at, d, n) ? nullptr : kNotTaken;
}

void setup() {
    Serial.setRxBufferSize(usb::kMost + usb::kAround);        // лишнее порт молча теряет, а страница шлёт и не дожидаясь ответа
    Serial.setTxBufferSize(usb::kMost + usb::kAround);        // самый длинный ответ целиком: мигнёт isPlugged(), и библиотека молча обрежет то, что не влезло
    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);                                 // без компьютера на USB вывод просто теряется, ждать его нельзя
    lock = xSemaphoreCreateMutex();
    esp_ota_img_states_t state;
    onTrial = esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY;
    prefs.begin("wifi");
    fromDisk = prefs.getBool("file", false);
    if (const int p = prefs.getChar("power", net::kUsual); net::power(std::to_string(p))) power = kept = p;
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t e) {
        const uint8_t code = e.wifi_sta_disconnected.reason;
        if (code != WIFI_REASON_ASSOC_LEAVE && code != WIFI_REASON_STA_LEAVING) reason = code;   // это мы отключились сами
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.setAutoReconnect(false);                             // повторяем сами: библиотека искала бы сеть без остановки и мешала гостю
    WiFi.persistent(false);                                   // пароль храним сами, один раз
    WiFi.setHostname(kName);
    WiFi.mode(WIFI_STA);
    quieter();
    WiFi.setSleep(false);                                     // иначе каждый обмен ждал бы пробуждения радио, до 100 мс
    if (ssid().length()) join(); else ownNet(true);
    if (MDNS.begin(kName)) MDNS.addService("http", "tcp", 80);
    findShelf();
    httpd_handle_t h = nullptr;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.stack_size = 8192;
    c.lru_purge_enable = true;
    c.max_uri_handlers = 12;
    ESP_ERROR_CHECK(httpd_start(&h, &c));
    const auto on = [&](const char* uri, httpd_method_t m, esp_err_t (*f)(httpd_req_t*)) {
        const httpd_uri_t u{.uri = uri, .method = m, .handler = f, .user_ctx = nullptr};
        httpd_register_uri_handler(h, &u);
    };
    on("/", HTTP_GET, getPage);
    on("/wifi", HTTP_GET, getSetup);
    on("/api/wifi", HTTP_GET, getWifi);
    on("/api/wifi", HTTP_POST, postWifi);
    on("/api/scan", HTTP_POST, postScan);
    on("/api/file", HTTP_POST, postFile);
    on("/api/net", HTTP_POST, postNet);
    on("/api/board", HTTP_POST, postBoard);
    on("/firmware.bin", HTTP_GET, getScope);
    on("/firmware.bin", HTTP_POST, postScope);
    httpd_register_err_handler(h, HTTPD_404_NOT_FOUND, lost);
    startDapServer();
}

void loop() {
    if (restartAt && int32_t(millis() - restartAt) >= 0) ESP.restart();
    // До новой прошивки никто не достучался. Пока прибором управляют, не перезапускать: его могут прошивать.
    if (onTrial && millis() > ota::kTrialMs && !dapBusy() && onTrial.exchange(false)) esp_ota_mark_app_invalid_rollback_and_reboot();
    {
        Lock l;
        if (own) dns.processNextRequest();
        const bool online = WiFi.status() == WL_CONNECTED;
        const uint32_t now = millis();
        if (online != wasOnline) {
            wasOnline = online;
            since = now;
            tried = now - kRetryMs;                           // пропала: искать сразу
            Serial.printf("network: %s\n", online ? WiFi.localIP().toString().c_str() : "not connected");
        }
        if (power != kept && now - trial > net::kTrialMs) { power = kept; quieter(); }   // страница не подтвердила: возможно, она нас больше не слышит
        const bool guests = own && WiFi.softAPgetStationNum();
        if (!guests) alone = now;
        if (online && now - since > 5000) tries = 0;          // не сразу: прежняя сеть отключается с задержкой
        if (online) { if (own && now - since > kOwnOffMs && !guests) ownNet(false); }
        else if (!ssid().length()) ownNet(true);
        else {
            if (now - since > kGiveUpMs) ownNet(true);
            // Поиск своей сети сбивает канал и рвёт гостю связь. Но совсем не искать нельзя: телефон, запомнивший open-dsoPro, не пустил бы нас домой.
            const bool wait = guests && !tries && now - alone < kGuestMs;
            if (!wait && WiFi.scanComplete() != WIFI_SCAN_RUNNING && now - tried >= (guests && !tries ? kGuestRetryMs : kRetryMs)) { if (tries) --tries; join(); }
        }
    }
    if (keyPressed()) {                                       // любая клавиша в мониторе порта: рассказать, что происходит
        Lock l;
        Serial.printf("network \"%s\": %s %s (%d), own network %s, guests %d, TX power %.1f dBm, scope %s, free memory %lu, uptime %lu s\n", ssid().c_str(),
                      WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "not connected", why(), reason, !own ? "off" : ownOk ? "on" : "failed to start",
                      own ? WiFi.softAPgetStationNum() : 0, int(WiFi.getTxPower()) / 4.0, dapBusy() ? "in use" : "idle",
                      (unsigned long)ESP.getFreeHeap(), (unsigned long)(millis() / 1000));
    }
    delay(own ? 5 : 100);
}
