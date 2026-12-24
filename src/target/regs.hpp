// Минимум регистров GD32F103 (адреса и биты как у STM32F103). Имена по STM32 RM0008.
#pragma once
#include <cstdint>

using reg = volatile uint32_t;

struct Gpio { reg CRL, CRH, IDR, ODR, BSRR, BRR, LCKR; };
struct Tim {
    reg CR1, CR2, SMCR, DIER, SR, EGR, CCMR1, CCMR2, CCER, CNT, PSC, ARR, RCR, CCR1, CCR2, CCR3, CCR4, BDTR, DCR, DMAR;
};
struct DmaChannel { reg CCR, CNDTR, CPAR, CMAR; uint32_t reserved; };
struct Dma { reg ISR, IFCR; DmaChannel ch[7]; };
struct Rcc { reg CR, CFGR, CIR, APB2RSTR, APB1RSTR, AHBENR, APB2ENR, APB1ENR, BDCR, CSR; };
struct Spi { reg CR1, CR2, SR, DR; };
struct Afio { reg EVCR, MAPR; };
struct AdcRegs { reg SR, CR1, CR2, SMPR1, SMPR2, JOFR[4], HTR, LTR, SQR1, SQR2, SQR3, JSQR, JDR[4], DR; };
struct DacRegs { reg CR, SWTRIGR, DHR12R1; };

static_assert(sizeof(Gpio) == 0x1C && sizeof(DmaChannel) == 0x14 && sizeof(Tim) == 0x50);

inline Tim* const TIM2 = reinterpret_cast<Tim*>(0x40000000);
inline Tim* const TIM3 = reinterpret_cast<Tim*>(0x40000400);
inline Tim* const TIM4 = reinterpret_cast<Tim*>(0x40000800);
inline AdcRegs* const ADC2 = reinterpret_cast<AdcRegs*>(0x40012800);
inline DacRegs* const DAC = reinterpret_cast<DacRegs*>(0x40007400);
inline Afio* const AFIO = reinterpret_cast<Afio*>(0x40010000);
inline Gpio* const GPIOA = reinterpret_cast<Gpio*>(0x40010800);
inline Gpio* const GPIOB = reinterpret_cast<Gpio*>(0x40010C00);
inline Gpio* const GPIOC = reinterpret_cast<Gpio*>(0x40011000);
inline Gpio* const GPIOD = reinterpret_cast<Gpio*>(0x40011400);
inline Spi* const SPI1 = reinterpret_cast<Spi*>(0x40013000);
inline Dma* const DMA1 = reinterpret_cast<Dma*>(0x40020000);
inline Rcc* const RCC = reinterpret_cast<Rcc*>(0x40021000);
inline reg& FLASH_ACR = *reinterpret_cast<reg*>(0x40022000);
inline reg& DWT_CTRL = *reinterpret_cast<reg*>(0xE0001000);
inline reg& DWT_CYCCNT = *reinterpret_cast<reg*>(0xE0001004);
inline reg& SCB_DEMCR = *reinterpret_cast<reg*>(0xE000EDFC);
inline reg& SCB_CFSR = *reinterpret_cast<reg*>(0xE000ED28);
inline reg& SCB_HFSR = *reinterpret_cast<reg*>(0xE000ED2C);
inline reg& SCB_MMFAR = *reinterpret_cast<reg*>(0xE000ED34);
inline reg& SCB_BFAR = *reinterpret_cast<reg*>(0xE000ED38);
inline reg& NVIC_ISER0 = *reinterpret_cast<reg*>(0xE000E100);
inline reg& NVIC_ICPR0 = *reinterpret_cast<reg*>(0xE000E280);

inline void irqOff() { __asm volatile("cpsid i" ::: "memory"); }
inline void irqOn() { __asm volatile("cpsie i" ::: "memory"); }
inline void dsb() { __asm volatile("dsb" ::: "memory"); }
