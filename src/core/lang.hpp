// Два языка. Перевод стоит рядом с английским текстом: tr("Long", "Долгое"_ru).
//
// Буква на экране занимает один байт, а в исходнике (UTF-8) русская занимает два. "..."_ru
// переводит строку в номера букв шрифта при сборке: на приборе это обычный const char* во флеш.
// Буквы, которой нет в шрифте, сборка не пропустит.
#pragma once
#include <cstddef>
#include <cstdint>

namespace dso {

inline bool gRussian = false;               // держит App по своим настройкам
inline const char* tr(const char* en, const char* ru) { return gRussian ? ru : en; }

namespace lang {
void noSuchLetter();                        // не constexpr: вызов при сборке и есть ошибка

template <size_t N> struct Text {
    char s[N]{};
    size_t length = 0;
    consteval Text(const char (&u)[N]) {
        for (size_t i = 0; i + 1 < N; ++i) {
            const auto b = uint8_t(u[i]);
            if (b < 128) { s[length++] = u[i]; continue; }
            const uint32_t c = uint32_t(b & 0x1F) << 6 | (uint8_t(u[++i]) & 0x3F);
            if (c >= 0x410 && c <= 0x44F) s[length++] = char(128 + c - 0x410);
            else if (c == 0x401) s[length++] = char(192);
            else if (c == 0x451) s[length++] = char(193);
            else noSuchLetter();
        }
    }
};
template <size_t N> struct Bytes { char s[N]{}; };
template <Text T> consteval auto trim() {   // хвост после сжатия во флеш не нужен
    Bytes<T.length + 1> b;
    for (size_t i = 0; i < T.length; ++i) b.s[i] = T.s[i];
    return b;
}
template <Text T> inline constexpr auto kBytes = trim<T>();
}  // namespace lang

template <lang::Text T> constexpr const char* operator""_ru() { return lang::kBytes<T>.s; }

}  // namespace dso
