// Команды страницы о Wi-Fi платы: одинаковые по USB (кадр kNet) и по Wi-Fi (POST /api/net). Только разбор, проверяется на ПК.
//   state                  всё о сети, JSON
//   ping                   20 раз спросить роутер, итог в state: сколько ответов и как долго
//   power 34               мощность передатчика в четвертях дБм, на пробу: без keep через kTrialMs вернётся прежняя
//   keep 34                оставить её. Отказ, если проба уже кончилась и мощность другая
//   scan                   искать сети, итог в state. Только по USB: по Wi-Fi поиск рвёт связь
//   wifi\nимя\nпароль      подключиться к сети. Только по USB, по Wi-Fi для этого есть страница /wifi
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "ws.hpp"

namespace net {

constexpr uint32_t kTrialMs = 30'000;                        // проверка роутером занимает до 11 с
constexpr int kUsual = 34;                                   // 8,5 дБм
/** Мощность из тех, что знает библиотека, 0: такой нет. Больше 19,5 дБм ESP32-C3 не умеет. */
inline int power(std::string_view s) {
    int v = 0;
    if (s.empty() || s.size() > 2) return 0;
    for (const char c : s) { if (c < '0' || c > '9') return 0; v = v * 10 + (c - '0'); }
    for (const int good : {8, 20, 34, 44, 52, 60, 68, 78}) if (v == good) return v;
    return 0;
}

struct Network { std::string name, password; };
/** Имя и пароль через перевод строки. nullptr: годятся, иначе почему нет. Ответы переводят setup.html и web/src/wifi.ts. */
inline const char* parse(std::string_view all, Network& to) {
    const size_t line = all.find('\n');
    to.name = ws::trim(all.substr(0, line));
    if (line == std::string_view::npos || to.name.empty() || to.name.size() > 32) return "The network name is missing or too long";
    to.password = all.substr(line + 1);
    if (to.password.size() > 63 || (!to.password.empty() && to.password.size() < 8)) return "A Wi-Fi password has 8 to 63 characters";
    return nullptr;
}

}  // namespace net
