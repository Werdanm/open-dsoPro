// WebSocket и заголовки HTTP: только разбор байтов, без сети. Проверяется на ПК.
#pragma once
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace ws {

struct Frame { size_t total = 0; uint8_t code = 0; uint8_t* data = nullptr; size_t size = 0; bool bad = false; };

/** Кадр от браузера, данные расшифровываются на месте. total = 0: пришёл не весь. */
inline Frame frame(uint8_t* d, size_t n, size_t most) {
    Frame f;
    if (n < 2) return f;
    size_t size = d[1] & 127, at = 2;
    // Браузер обязан маскировать данные. Составных и огромных сообщений страница не шлёт.
    if (!(d[0] & 0x80) || d[0] & 0x70 || !(d[1] & 0x80) || size == 127) { f.bad = true; return f; }
    if (size == 126) {
        if (n < 4) return f;
        size = size_t(d[2]) << 8 | d[3];
        at = 4;
    }
    if (size > most) { f.bad = true; return f; }
    if (n < at + 4 + size) return f;
    const uint8_t* mask = d + at;
    f.data = d + at + 4;
    for (size_t i = 0; i < size; ++i) f.data[i] ^= mask[i & 3];
    f.code = d[0] & 15;
    f.size = size;
    f.total = at + 4 + size;
    return f;
}

/** Заголовок кадра с данными. Возвращает длину, до 4 байт. */
inline size_t head(uint8_t* out, uint8_t code, size_t size) {
    out[0] = 0x80 | code;
    if (size < 126) { out[1] = uint8_t(size); return 2; }
    out[1] = 126; out[2] = uint8_t(size >> 8); out[3] = uint8_t(size);
    return 4;
}

inline bool same(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (std::tolower(uint8_t(a[i])) != std::tolower(uint8_t(b[i]))) return false;
    return true;
}

/** Значение заголовка HTTP или пустая строка. */
inline std::string_view header(std::string_view request, std::string_view name) {
    for (size_t at = request.find("\r\n"); at != std::string_view::npos;) {
        at += 2;
        const size_t end = request.find("\r\n", at);
        const std::string_view line = request.substr(at, end == std::string_view::npos ? end : end - at);
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos && same(line.substr(0, colon), name)) {
            std::string_view v = line.substr(colon + 1);
            while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
            while (!v.empty() && v.back() == ' ') v.remove_suffix(1);
            return v;
        }
        at = end;
    }
    return {};
}

inline std::string_view hostOnly(std::string_view h) { return h.substr(0, h.find(':')); }

/** Наше ли это имя: IP-адрес, что-то.local или dsopro, так плату называют роутеры. Чужой сайт может направить на наш адрес своё имя, но не такое. */
inline bool ourHost(std::string_view host) {
    host = hostOnly(host);
    if (host.empty()) return false;
    if (same(host, "dsopro")) return true;
    if (host.size() > 6 && same(host.substr(host.size() - 6), ".local")) return true;
    for (const char c : host) if (!std::isdigit(uint8_t(c)) && c != '.') return false;
    return true;
}

/**
 * Можно ли этой странице управлять прибором. Браузер сам пишет в Origin, откуда страница. Любой открытый сайт иначе мог бы стереть прибор.
 * file: пускать и страницу, открытую файлом с диска. У неё Origin null, но такой же себе может сделать любой сайт, поэтому по умолчанию нельзя.
 * Без Origin приходят программы, а не браузер.
 */
inline bool allowed(std::string_view origin, std::string_view host, bool file) {
    if (!ourHost(host)) return false;
    if (origin.empty()) return true;
    if (same(origin, "null") || same(origin, "file://")) return file;
    return origin.substr(0, 7) == "http://" && same(hostOnly(origin.substr(7)), hostOnly(host));
}

/** Заголовок, прочитанный библиотекой сервера. bad: он есть, но прочитать не удалось, например слишком длинный. Это не то же, что его нет. */
struct Field { std::string value; bool bad = false; };
inline bool allowed(const Field& origin, const Field& host, bool file = false) { return !origin.bad && !host.bad && allowed(origin.value, host.value, file); }

inline std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(uint8_t(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(uint8_t(s.back()))) s.remove_suffix(1);
    return s;
}

/** Строка в кавычках для JSON. Имя сети может быть любым набором байт. */
inline std::string quoted(std::string_view s) {
    std::string out = "\"";
    for (const char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (uint8_t(c) < 32) { constexpr char kHex[] = "0123456789abcdef"; out += "\\u00"; out += kHex[c >> 4]; out += kHex[c & 15]; }
        else out += c;
    }
    return out + '"';
}

}  // namespace ws
