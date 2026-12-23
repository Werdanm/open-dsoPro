// Чтение АЦП процессором, 20 млн выборок в секунду. Тот же приём, что в стоке: пары команд
// «прочитать порт, записать в память» подряд, без цикла. На пару уходит 6 тактов, один период АЦП.
//
// uint32_t fastCapture(uint16_t* out, Gpio* port, uint32_t entry, reg* timCr1)
//   entry   адрес первой пары: чем он дальше, тем короче захват
//   возвращает, сколько тактов заняли все пары
    .syntax unified
    .cpu cortex-m3
    .thumb
    .section .text.fastCapture, "ax", %progbits
    .balign 8
    .global fastCapture
    .type fastCapture, %function
    .thumb_func
fastCapture:
    push {r4-r7, lr}
    movw r5, #0x1004            // DWT_CYCCNT
    movt r5, #0xE000
    movs r4, #1
    str r4, [r3]                // пуск таймера
    dsb                         // ждём шину: иначе сдвиг между таймером и чтением гуляет на такт
    ldr r6, [r5]
    bx r2

    .balign 8
    .global fastPairs
fastPairs:
    .rept 8192                  // hal::kCpuRing
    ldr r7, [r1, #8]            // GPIOx->IDR
    strh r7, [r0], #2
    .endr
    ldr r7, [r5]
    subs r0, r7, r6
    pop {r4-r7, pc}
    .size fastCapture, . - fastCapture
