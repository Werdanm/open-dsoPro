// Таблица векторов и запуск C++.
#include <cstdint>

#include "target/regs.hpp"

extern "C" {
extern uint32_t _estack, _sidata, _sdata, _edata, _sbss, _ebss;
extern void (*__init_array_start[])();
extern void (*__init_array_end[])();
int main();
void clockInit();
void dma1Channel1Irq();
void dma1Channel3Irq();

[[noreturn]] void resetHandler() {
    clockInit();                       // только регистры, переменных ещё нет
    for (uint32_t *s = &_sidata, *d = &_sdata; d < &_edata;) *d++ = *s++;
    for (uint32_t* d = &_sbss; d < &_ebss;) *d++ = 0;
    for (auto f = __init_array_start; f < __init_array_end; ++f) (*f)();
    main();
    for (;;) {}
}
// Прошивка не завершается, поэтому делать при выходе нечего. Без этой заглушки библиотека держит
// под список таких дел 400 байт RAM.
int atexit(void (*)()) { return 0; }
[[noreturn]] void faultHandler() { for (;;) {} }   // остановиться здесь отладчиком
}

using Handler = void (*)();
struct Vectors { const void* stack; Handler h[75]; };

constexpr Vectors makeVectors() {
    Vectors v{&_estack, {}};
    for (auto& h : v.h) h = faultHandler;
    v.h[0] = resetHandler;
    v.h[15 + 11] = dma1Channel1Irq;    // IRQ11
    v.h[15 + 13] = dma1Channel3Irq;    // IRQ13
    return v;
}
extern "C" __attribute__((section(".isr_vector"), used)) constinit const Vectors vectors = makeVectors();
