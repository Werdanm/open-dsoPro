// Таблица векторов и запуск C++.
#include <cstdint>

#include "core/hal.hpp"
#include "core/remote.hpp"
#include "core/version.hpp"
#include "target/board.hpp"
#include "target/regs.hpp"

namespace { constexpr uint32_t kPaint = 0xA5C3A5C3; }

extern "C" {
extern volatile remote::Box remoteBox;
extern uint32_t _estack, _sidata, _sdata, _edata, _sbss, _ebss, _image_end;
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
    uint32_t* sp;                      // свободный стек закрашиваем: потом видно, докуда он доходил
    asm volatile("mrs %0, msp" : "=r"(sp));
    for (uint32_t* d = &_ebss; d < sp - 16;) *d++ = kPaint;
    asm volatile("" ::: "memory");
    for (auto f = __init_array_start; f < __init_array_end; ++f) (*f)();
    main();
    for (;;) {}
}
// Прошивка не завершается, поэтому делать при выходе нечего. Без этой заглушки библиотека держит
// под список таких дел 400 байт RAM.
int atexit(void (*)()) { return 0; }

// Любой сбой и любое неожиданное прерывание. Стек мог кончиться, поэтому отчёт работает на чужой памяти:
// DMA останавливаем и берём конец буфера захвата. Старый стек остаётся целым, его можно прочитать по SWD.
[[gnu::naked, noreturn]] void faultHandler() {
    asm volatile(
        "movw r1, #0x0008\n movt r1, #0x4002\n movs r2, #0\n str r2, [r1]\n str r2, [r1, #40]\n dsb\n"   // DMA1 CCR1 и CCR3
        "mrs r0, msp\n ldr r1, =%c0\n bic r1, r1, #7\n msr msp, r1\n b faultReport\n .ltorg"
        :: "i"(hal::ring + hal::kArenaBytes / 2));
}
[[noreturn, gnu::used]] void faultReport(const uint32_t* frame) {
    using remote::Crash;
    auto* c = reinterpret_cast<Crash*>(const_cast<uint8_t*>(remoteBox.data));
    const uint32_t at = reinterpret_cast<uint32_t>(frame), top = reinterpret_cast<uint32_t>(&_estack);
    *c = {};
    asm volatile("mrs %0, ipsr" : "=r"(c->number));
    c->cfsr = SCB_CFSR; c->hfsr = SCB_HFSR; c->mmfar = SCB_MMFAR; c->bfar = SCB_BFAR;
    c->sp = at;
    if (at >= 0x20000000 && at + 32 <= top && at % 4 == 0) {     // иначе процессору некуда было сохранить кадр
        uint32_t* to = &c->r0;
        for (int i = 0; i < 8; ++i) to[i] = frame[i];
        int n = 0;
        for (const uint32_t* p = frame + 8; p < &_estack && n < 16; ++p) {
            const uint32_t v = *p;
            if (!(v & 1) || v < 0x08000130 || v >= reinterpret_cast<uint32_t>(&_sidata)) continue;
            const auto* code = reinterpret_cast<const uint16_t*>(v - 1);
            const bool bl = (code[-2] & 0xF800) == 0xF000 && (code[-1] & 0xD000) == 0xD000, blx = (code[-1] & 0xFF87) == 0x4780;
            if (bl || blx) c->calls[n++] = v;                     // перед адресом возврата стоит вызов
        }
    }
    remoteBox.full = 0;
    c->magic = Crash::kMagic;
    dsb();
    board::showCrash(*c);
    for (;;) {}
}
}

namespace board {
uint32_t stackFree() {
    const uint32_t* p = &_ebss;
    while (p < &_estack && *p == kPaint) ++p;
    return uint32_t(p - &_ebss) * 4;
}
// Стек растёт вниз, к переменным. Дошёл: останавливаемся, пока он не испортил их незаметно.
[[gnu::noinline]] void stackOverflow() { asm volatile("udf #1"); }
void checkStack() { if (_ebss != kPaint) stackOverflow(); }
}  // namespace board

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

// Паспорт прошивки сразу после векторов. По нему страница в браузере узнаёт версию и целый ли файл: web/src/flash.ts.
struct ImageInfo { char magic[8]; const void* end; char version[8]; uint32_t crc; };   // crc вписывает tools/image_crc.py
static_assert(sizeof(ImageInfo) == 24 && sizeof dso::kVersion == 8);
extern "C" __attribute__((section(".image_info"), used)) constinit const ImageInfo imageInfo = {
    {'d', 'o', 'p', 'o', 'i', 'm', 'g', '1'}, &_image_end,
    {dso::kVersion[0], dso::kVersion[1], dso::kVersion[2], dso::kVersion[3], dso::kVersion[4], dso::kVersion[5], dso::kVersion[6], dso::kVersion[7]}, 0xFFFFFFFF};
