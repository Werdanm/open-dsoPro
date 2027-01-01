// Wi-Fi генератора. Команды те же, что по USB, строками по TCP. Имя сети и пароль задают только по USB: tools/generator_wifi.py.
// Пока сеть не задана, радио выключено и генератор работает как раньше, по одному USB.
//
// Адрес платы узнавать не надо: на широковещательный запрос «dsogen?» по UDP она отвечает строкой id.
// Имя вроде dsogen.local было бы проще, но часть компьютеров спрашивает .local у обычного DNS и получает чужой адрес.
//
// Всё зовёт одна задача, commandTask, поэтому замков нет. Она и сам Wi-Fi живут на ядре 0, импульсы на ядре 1.
#pragma once
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>

#include "command.hpp"

namespace radio {

constexpr uint16_t kPort = 3377;                           // TCP и UDP. Он же в tools/bench.py
constexpr uint32_t kRetryMs = 12'000, kLookMs = 20;

inline Preferences prefs;
inline String name, password;
inline NetworkServer server{kPort};
inline NetworkUDP udp;
inline NetworkClient client;
inline uint32_t tried = 0, looked = 0;
inline volatile uint8_t reason = 0;                        // почему не подключились, код WIFI_REASON

inline void join() {
    tried = millis();
    WiFi.disconnect();
    WiFi.begin(name.c_str(), password.length() ? password.c_str() : nullptr);
}

inline void on() {
    WiFi.mode(WIFI_STA);
    // Полная мощность, 19,5 дБм, это скачки тока, а ЦАП питается от того же стабилизатора. Дома хватает и этой, как у отладчика.
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    WiFi.setSleep(false);                                  // иначе ответ ждал бы пробуждения радио, до 100 мс
    server.begin();
    server.setNoDelay(true);
    udp.begin(kPort);
}

inline void off() {
    client.stop();
    server.end();
    udp.stop();
    WiFi.mode(WIFI_OFF);
}

inline void start() {
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t e) {
        const uint8_t code = e.wifi_sta_disconnected.reason;
        if (code != WIFI_REASON_ASSOC_LEAVE && code != WIFI_REASON_STA_LEAVING) reason = code;   // это мы отключились сами
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    WiFi.persistent(false);                                // пароль храним сами, один раз
    WiFi.setAutoReconnect(false);                          // повторяем сами, в look
    WiFi.setHostname("dsogen");
    prefs.begin("wifi");
    name = prefs.getString("ssid");
    password = prefs.getString("password");
    if (name.length()) { on(); join(); }
}

/** «ok off», «ok connecting ПРИЧИНА» или «ok online АДРЕС СИГНАЛ». Имя сети последним: в нём бывают пробелы. */
inline String state() {
    if (!name.length()) return "ok off";
    if (WiFi.status() != WL_CONNECTED) return "ok connecting " + String(reason) + " " + name;
    return "ok online " + WiFi.localIP().toString() + " " + String(WiFi.RSSI()) + " " + name;
}

/** «ok» и имена найденных сетей через табуляцию. Занимает секунды три. */
inline String scan() {
    if (name.length()) WiFi.disconnect(); else on();       // во время подключения поиск не работает
    delay(100);
    const int n = WiFi.scanNetworks();
    String s = n < 0 ? "err scan" : "ok";
    for (int i = 0; i < n; ++i) if (WiFi.SSID(i).length() && WiFi.SSID(i).indexOf('\t') < 0) s += "\t" + WiFi.SSID(i);
    WiFi.scanDelete();
    if (name.length()) join(); else off();
    return s;
}

/** Строка после «wifi »: «off» или имя и пароль через табуляцию. */
inline String set(const char* s) {
    const bool had = name.length();
    if (!strcmp(s, "off")) {
        prefs.clear();
        name = password = "";
        if (had) off();
        return "ok";
    }
    gen::Network to;
    if (!gen::parseNetwork(s, to)) return "err network";
    name = to.name;
    password = to.password;
    if (!prefs.putString("ssid", name) || prefs.putString("password", password) != password.length()) return "err flash";
    reason = 0;
    if (!had) on();
    join();
    return "ok";
}

/** Звать почаще: держит связь с сетью, отвечает на поиск. true: подключился новый клиент, прежний отключён. */
inline bool look() {
    if (!name.length() || millis() - looked < kLookMs) return false;
    looked = millis();
    if (WiFi.status() != WL_CONNECTED) {
        if (millis() - tried > kRetryMs) join();
        return false;
    }
    if (udp.parsePacket() > 0) {
        char ask[16] = {};
        udp.read(ask, sizeof ask - 1);
        if (!strcmp(ask, "dsogen?")) {
            udp.beginPacket(udp.remoteIP(), udp.remotePort());
            udp.print(gen::kId);
            udp.endPacket();
        }
    }
    // Новый важнее: прежний мог пропасть вместе с ноутбуком, и об этом никто не сообщит.
    NetworkClient next = server.accept();
    if (!next) return false;
    client.stop();
    client = next;
    client.setNoDelay(true);
    return true;
}

}  // namespace radio
