// Плата при осциллографе: отладчик по Wi-Fi (server.cpp), страница прибора и настройка сети.
// Если сеть не задана или пропала, плата поднимает свою, open-dsoPro, и в ней открывает страницу настройки.
#include <Arduino.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <atomic>
#include <esp_http_server.h>
#include <esp_partition.h>

#include "server.hpp"
#include "store.hpp"
#include "ws.hpp"

extern const uint8_t pageStart[] asm("_binary__pio_scope_html_gz_start"), pageEnd[] asm("_binary__pio_scope_html_gz_end");
extern const uint8_t scopeStart[] asm("_binary__pio_firmware_bin_gz_start"), scopeEnd[] asm("_binary__pio_firmware_bin_gz_end");
extern const uint8_t setupStart[] asm("_binary_src_setup_html_start"), setupEnd[] asm("_binary_src_setup_html_end");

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
void quieter() { WiFi.setTxPower(WIFI_POWER_8_5dBm); }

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
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    return httpd_resp_send(r, reinterpret_cast<const char*>(setupStart), setupEnd - setupStart);
}
esp_err_t getPage(httpd_req_t* r) {
    httpd_resp_set_type(r, "text/html; charset=utf-8");
    httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    return httpd_resp_send(r, reinterpret_cast<const char*>(pageStart), pageEnd - pageStart);
}
esp_err_t getWifi(httpd_req_t* r) {
    if (!ours(r)) return refuse(r);
    Lock l;
    const bool online = WiFi.status() == WL_CONNECTED;
    return json(r, "{\"ssid\":" + ws::quoted(ssid().c_str()) + ",\"connected\":" + (online ? "true" : "false") +
                   ",\"ip\":" + ws::quoted(online ? WiFi.localIP().toString().c_str() : "") + ",\"why\":" + ws::quoted(online ? "" : why()) +
                   ",\"file\":" + (fromDisk ? "true" : "false") + "}");
}
esp_err_t postScan(httpd_req_t* r) {                         // POST: с ним браузер всегда сообщает, с какого сайта запрос
    if (!ours(r)) return refuse(r);
    if (dapBusy()) return fail(r, "409 Conflict", "The scope is being controlled, a network scan would break the link");
    Lock l;
    if (WiFi.status() != WL_CONNECTED) { WiFi.disconnect(); delay(100); tried = millis(); }   // во время подключения поиск не работает
    const int n = WiFi.scanNetworks();
    if (n < 0) return fail(r, "503 Service Unavailable", "The network scan failed");
    std::string s = "[";
    for (int i = 0; i < n; ++i) if (WiFi.SSID(i).length()) s += (s.size() > 1 ? "," : "") + ws::quoted(WiFi.SSID(i).c_str());
    WiFi.scanDelete();
    return json(r, s + "]");
}
esp_err_t postWifi(httpd_req_t* r) {
    if (!ours(r)) return refuse(r);
    char d[128];
    size_t n = 0;
    if (!body(r, d, sizeof d, n)) return ESP_FAIL;
    const std::string_view all(d, n);
    const size_t line = all.find('\n');
    const std::string name(ws::trim(all.substr(0, line)));
    if (line == std::string_view::npos || name.empty() || name.size() > 32) return fail(r, "400 Bad Request", "The network name is missing or too long");
    const std::string password(all.substr(line + 1));
    if (password.size() > 63 || (!password.empty() && password.size() < 8)) return fail(r, "400 Bad Request", "A Wi-Fi password has 8 to 63 characters");
    httpd_resp_sendstr(r, "ok");
    delay(300);                                               // ответу надо уйти до смены сети
    Lock l;
    prefs.putString("ssid", name.c_str());
    prefs.putString("password", password.c_str());
    reason = 0;
    tries = 2;
    since = millis();
    wasOnline = false;
    join();
    return ESP_OK;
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
// ---- прошивка осциллографа: страница забирает её отсюда и кладёт сюда другую. Обработчики сервер вызывает по одному.
const esp_partition_t* shelf = nullptr;
size_t shelved = 0;                                          // сколько байт загружено со страницы, 0: отдаём вшитую
uint32_t builtIn = 0;
uint8_t piece[store::kSector];

void findShelf() {
    builtIn = store::crc32(scopeStart, scopeEnd - scopeStart);
    shelf = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "scope");
    store::Mark m;
    if (shelf && esp_partition_read(shelf, 0, &m, sizeof m) == ESP_OK) shelved = store::usable(m, builtIn);
}
/** Страница, открытая файлом с диска, для браузера чужая: без этого заголовка он не покажет ей даже отказ. */
bool admit(httpd_req_t* r) {
    const ws::Field origin = field(r, "Origin");
    if (origin.value == "null" || origin.value == "file://") httpd_resp_set_hdr(r, "Access-Control-Allow-Origin", "*");
    return ws::allowed(origin, field(r, "Host"), fromDisk);
}
esp_err_t getScope(httpd_req_t* r) {
    if (!admit(r)) return refuse(r);
    httpd_resp_set_type(r, "application/octet-stream");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    if (!shelved) {
        httpd_resp_set_hdr(r, "Content-Encoding", "gzip");
        return httpd_resp_send(r, reinterpret_cast<const char*>(scopeStart), scopeEnd - scopeStart);
    }
    for (size_t at = 0; at < shelved; at += sizeof piece) {
        const size_t n = std::min(sizeof piece, shelved - at);
        if (esp_partition_read(shelf, store::kSector + at, piece, n) != ESP_OK ||
            httpd_resp_send_chunk(r, reinterpret_cast<const char*>(piece), ssize_t(n)) != ESP_OK) return ESP_FAIL;   // связь закроется, страница увидит обрыв
    }
    return httpd_resp_send_chunk(r, nullptr, 0);
}
esp_err_t postScope(httpd_req_t* r) {
    if (!admit(r)) return refuse(r);
    const size_t size = r->content_len;
    if (size < store::kLeast || size > store::kMost) return fail(r, "400 Bad Request", "Not a scope firmware: wrong size");
    if (!shelf) return fail(r, "500 Internal Server Error", "No room for the firmware");
    shelved = 0;
    bool ok = esp_partition_erase_range(shelf, 0, store::kSector) == ESP_OK;   // отметка пропадает первой, а новая пишется последней
    for (size_t at = 0; ok && at < size;) {
        const size_t n = std::min(sizeof piece, size - at);
        for (size_t have = 0; have < n;) {
            const int k = httpd_req_recv(r, reinterpret_cast<char*>(piece) + have, n - have);
            if (k <= 0) return ESP_FAIL;
            have += size_t(k);
        }
        ok = esp_partition_erase_range(shelf, store::kSector + at, store::kSector) == ESP_OK &&
             esp_partition_write(shelf, store::kSector + at, piece, n) == ESP_OK;
        at += n;
    }
    const store::Mark m = store::mark(size, builtIn);
    ok = ok && esp_partition_write(shelf, 0, &m, sizeof m) == ESP_OK;
    if (!ok) return fail(r, "500 Internal Server Error", "The ESP32 flash did not accept the firmware");
    shelved = size;
    return httpd_resp_sendstr(r, "ok");
}
esp_err_t lost(httpd_req_t* r, httpd_err_code_t) {            // сюда попадает и проверка интернета, которую делает телефон
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", own ? "http://192.168.4.1/wifi" : "/");
    return httpd_resp_send(r, nullptr, 0);
}
}  // namespace

bool fileAllowed() { return fromDisk; }

void setup() {
    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);                                 // без компьютера на USB вывод просто теряется, ждать его нельзя
    lock = xSemaphoreCreateMutex();
    prefs.begin("wifi");
    fromDisk = prefs.getBool("file", false);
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
    on("/firmware.bin", HTTP_GET, getScope);
    on("/firmware.bin", HTTP_POST, postScope);
    httpd_register_err_handler(h, HTTPD_404_NOT_FOUND, lost);
    startDapServer();
}

void loop() {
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
        const bool guests = own && WiFi.softAPgetStationNum();
        if (!guests) alone = now;
        if (online && now - since > 5000) tries = 0;          // не сразу: прежняя сеть отключается с задержкой
        if (online) { if (own && now - since > kOwnOffMs && !guests) ownNet(false); }
        else if (!ssid().length()) ownNet(true);
        else {
            if (now - since > kGiveUpMs) ownNet(true);
            // Поиск своей сети сбивает канал и рвёт гостю связь. Но совсем не искать нельзя: телефон, запомнивший open-dsoPro, не пустил бы нас домой.
            const bool wait = guests && !tries && now - alone < kGuestMs;
            if (!wait && now - tried >= (guests && !tries ? kGuestRetryMs : kRetryMs)) { if (tries) --tries; join(); }
        }
    }
    if (Serial.available()) {                                 // любая клавиша в мониторе порта: рассказать, что происходит
        while (Serial.available()) Serial.read();
        Lock l;
        Serial.printf("network \"%s\": %s %s (%d), own network %s, guests %d, TX power %.1f dBm, scope %s, free memory %lu, uptime %lu s\n", ssid().c_str(),
                      WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "not connected", why(), reason, !own ? "off" : ownOk ? "on" : "failed to start",
                      own ? WiFi.softAPgetStationNum() : 0, int(WiFi.getTxPower()) / 4.0, dapBusy() ? "in use" : "idle",
                      (unsigned long)ESP.getFreeHeap(), (unsigned long)(millis() / 1000));
    }
    delay(own ? 5 : 100);
}
