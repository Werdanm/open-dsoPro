// Симулятор в роли OpenOCD с подключённым прибором: понимает read_memory и write_memory
// по тому же протоколу. Нужен, чтобы проверять tools/scope.py без платы.
#pragma once
#include <cstdint>
#include <string>
namespace debugger {
bool listen(uint16_t port);            // ждёт подключения до 30 с
std::string generate(const char* line);   // включить сигнал командой генератора, ответ начинается с «0 ok»
bool serve(int waitMs);                // выполнить пришедшие команды; false = ПК отключился
}
