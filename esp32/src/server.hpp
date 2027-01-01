#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
void startDapServer();
bool keyPressed();                                            // в мониторе порта нажали клавишу. Сам порт читает только server.cpp
bool dapBusy();                                              // прибором сейчас кто-то управляет
bool holdScope();                                            // занять прибор на время обновления платы, чтобы его не прошивали в это время
void freeScope();
void reached();                                              // с платой связались, страница или scope.py: новая прошивка работает, ota.hpp
bool fileAllowed();                                          // можно ли странице, открытой файлом с диска. Настройка, main.cpp
std::string netCommand(std::string_view command, bool cable, bool& ok);   // net.hpp, выполняет main.cpp. cable: пришла по USB
// Прошивка осциллографа, которую хранит плата: main.cpp.
struct ScopePiece { bool packed; size_t total, size; };      // packed: сжата gzip. size 0: читать нечего или не вышло
ScopePiece scopePiece(size_t at, uint8_t* out, size_t room);
/** Принять кусок. ticket помнит загрузку между кусками. nullptr: принят, иначе почему нет. */
const char* putScopePiece(uint32_t& ticket, size_t total, size_t at, const uint8_t* d, size_t n);
/** То же про прошивку самой платы. */
const char* putBoardPiece(uint32_t& ticket, size_t total, size_t at, const uint8_t* d, size_t n);
