// Плата при осциллографе: отладчик по Wi-Fi (server.cpp), страница прибора и настройка сети.
// Если сеть не задана или пропала, плата поднимает свою, open-dsoPro, и в ней открывает страницу настройки.
#include <Arduino.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_http_server.h>

#include "server.hpp"
#include "ws.hpp"

extern const uint8_t pageStart[] asm("_binary__pio_scope_html_gz_start"), pageEnd[] asm("_binary__pio_scope_html_gz_end");
extern const uint8_t setupStart[] asm("_binary_src_setup_html_start"), setupEnd[] asm("_binary_src_setup_html_end");

namespace {
constexpr char kName[] = "dsopro", kOwnNet[] = "open-dsoPro", kOwnPassword[] = "dsopro123";   // пароль описан в документации
constexpr uint32_t kGiveUpMs = 20'000, kOwnOffMs = 60'000;
Preferences store;
DNSServer dns;
bool own = false;
uint32_t since = 0;                                          // с какого времени связь есть или её нет
bool wasOnline = false;
SemaphoreHandle_t lock;                                      // сеть меняют и главный цикл, и обработчики страниц
struct Lock { Lock() { xSemaphoreTake(lock, portMAX_DELAY); } ~Lock() { xSemaphoreGive(lock); } };

// Пробел в конце дописывает клавиатура телефона, а сетей с настоящим пробелом по краям почти не бывает.
String ssid() { String s = store.getString("ssid"); s.trim(); return s; }

volatile uint8_t reason = 0;                                 // почему не удалось подключиться, код WIFI_REASON
const char* why() {
    switch (reason) {
        case 0: return "";
        case WIFI_REASON_NO_AP_FOUND: return "сеть не найдена";
        case WIFI_REASON_AUTH_EXPIRE: case WIFI_REASON_AUTH_FAIL: case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: case WIFI_REASON_HANDSHAKE_TIMEOUT:
            return "скорее всего, не подошёл пароль";
        default: return "роутер не принял подключение";
    }
}

void ownNet(bool on) {
    if (on == own) return;
    own = on;
    if (on) {
        WiFi.mode(WIFI_AP_STA);
        WiFi.softAP(kOwnNet, kOwnPassword);
        dns.start(53, "*", WiFi.softAPIP());                  // любое имя ведёт к нам: телефон сам предложит открыть страницу
    } else {
        dns.stop();
        WiFi.softAPdisconnect(true);
    }
    Serial.printf("своя сеть: %s\n", on ? "включена" : "выключена");
}

void join() {
    const String name = ssid(), password = store.getString("password");
    WiFi.disconnect();
    reason = 0;
    if (name.length()) WiFi.begin(name.c_str(), password.length() ? password.c_str() : nullptr);
    since = millis();
    wasOnline = false;
}

std::string field(httpd_req_t* r, const char* name) {
    char v[96];
    return httpd_req_get_hdr_value_str(r, name, v, sizeof v) == ESP_OK ? v : "";
}
esp_err_t refuse(httpd_req_t* r) { return httpd_resp_send_err(r, HTTPD_403_FORBIDDEN, "Запрос не с этой страницы"); }
bool ours(httpd_req_t* r) { return ws::allowed(field(r, "Origin"), field(r, "Host"), false); }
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
                   ",\"ip\":" + ws::quoted(online ? WiFi.localIP().toString().c_str() : "") + ",\"why\":" + ws::quoted(online ? "" : why()) + "}");
}
esp_err_t getScan(httpd_req_t* r) {
    if (!ours(r)) return refuse(r);
    if (dapBusy()) return json(r, "[]");                      // поиск сетей на секунды прервал бы связь с прибором
    Lock l;
    std::string s = "[";
    const int n = WiFi.scanNetworks();
    for (int i = 0; i < n; ++i) if (WiFi.SSID(i).length()) s += (s.size() > 1 ? "," : "") + ws::quoted(WiFi.SSID(i).c_str());
    WiFi.scanDelete();
    return json(r, s + "]");
}
esp_err_t postWifi(httpd_req_t* r) {
    if (!ours(r)) return refuse(r);
    char d[128];
    size_t n = 0;
    if (r->content_len >= sizeof d) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "Слишком длинное имя или пароль");
    while (n < r->content_len) {
        const int k = httpd_req_recv(r, d + n, r->content_len - n);
        if (k <= 0) return ESP_FAIL;
        n += size_t(k);
    }
    const std::string_view all(d, n);
    const size_t line = all.find('\n');
    if (line == std::string_view::npos || !line || line > 32) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "Не задано имя сети");
    const std::string name(all.substr(0, line)), password(all.substr(line + 1));
    if (password.size() > 63 || (!password.empty() && password.size() < 8)) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "В пароле Wi-Fi от 8 до 63 знаков");
    httpd_resp_sendstr(r, "ok");
    delay(300);                                               // ответу надо уйти до смены сети
    Lock l;
    store.putString("ssid", name.c_str());
    store.putString("password", password.c_str());
    join();
    return ESP_OK;
}
esp_err_t lost(httpd_req_t* r, httpd_err_code_t) {            // сюда попадает и проверка интернета, которую делает телефон
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", own ? "http://192.168.4.1/wifi" : "/");
    return httpd_resp_send(r, nullptr, 0);
}
}  // namespace

void setup() {
    Serial.begin(115200);
    Serial.setTxTimeoutMs(0);                                 // без компьютера на USB вывод просто теряется, ждать его нельзя
    lock = xSemaphoreCreateMutex();
    store.begin("wifi");
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t e) {
        const uint8_t code = e.wifi_sta_disconnected.reason;
        if (code != WIFI_REASON_ASSOC_LEAVE) reason = code;   // это мы отключились сами
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.persistent(false);                                   // пароль храним сами, один раз
    WiFi.setHostname(kName);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);                                     // иначе каждый обмен ждал бы пробуждения радио, до 100 мс
    if (ssid().length()) join(); else ownNet(true);
    if (MDNS.begin(kName)) MDNS.addService("http", "tcp", 80);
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
    on("/api/scan", HTTP_GET, getScan);
    httpd_register_err_handler(h, HTTPD_404_NOT_FOUND, lost);
    startDapServer();
}

void loop() {
    {
        Lock l;
        if (own) dns.processNextRequest();
        const bool online = WiFi.status() == WL_CONNECTED;
        if (online != wasOnline) { wasOnline = online; since = millis(); Serial.printf("сеть: %s\n", online ? WiFi.localIP().toString().c_str() : "нет связи"); }
        const uint32_t ms = millis() - since;
        const bool guests = own && WiFi.softAPgetStationNum();
        if (online) { if (own && ms > kOwnOffMs && !guests) ownNet(false); }
        else if (ssid().length() && ms > kGiveUpMs) {
            ownNet(true);
            if (!guests) join(); else since = millis();       // поиск своей сети сбивает канал, гостю он порвал бы связь
        }
    }
    if (Serial.available()) {                                 // любая клавиша в мониторе порта: рассказать, что происходит
        while (Serial.available()) Serial.read();
        Lock l;
        Serial.printf("сеть «%s»: %s %s (%d), своя сеть %s, гостей %d, прибором %s, памяти свободно %lu, работает %lu с\n", ssid().c_str(),
                      WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "нет связи", why(), reason, own ? "включена" : "выключена",
                      own ? WiFi.softAPgetStationNum() : 0, dapBusy() ? "управляют" : "никто не управляет",
                      (unsigned long)ESP.getFreeHeap(), (unsigned long)(millis() / 1000));
    }
    delay(own ? 5 : 100);
}
