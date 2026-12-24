// Железо GD32F103RCT6.
//
// Цепочка выборки, вся аппаратная:
//   TIM2 CH1 (PA0)  такт АЦП, скважность 50%
//   TIM2 CH3        момент чтения внутри такта: данные АЦП верны через 18..30 нс после фронта
//     период < 24:  запрос DMA прямо от TIM2 CH3        (DMA1, канал 1)
//     иначе:        АЦП 10 МГц, TIM3 делит, запрос от TIM3 (DMA1, канал 3)
//   На 15 МГц момент чтения находит проверка при включении, fastReadInit.
//   На 20 МГц DMA не успевает: такт тот же, но порт читает процессор (fast_capture.S).
//   TIM4            считает те же запросы. После остановки сравниваем с числом переносов:
//                   расхождение = DMA не успел, запись помечается потерянной.
#include <algorithm>
#include <initializer_list>

#include "core/adc_code.hpp"
#include "core/hal.hpp"
#include "core/remote.hpp"
#include "core/acquisition.hpp"
#include "target/board.hpp"
#include "target/regs.hpp"

extern "C" uint32_t fastCapture(uint16_t* out, Gpio* port, uint32_t entry, reg* timCr1);
extern "C" const uint8_t fastPairs;

extern "C" volatile remote::Box remoteBox;

namespace {
constexpr uint32_t kSlowAdcPeriod = 12;        // 10 МГц
constexpr uint32_t kDirectBelow = 24;
constexpr uint32_t kReadPhase = 4;             // 33 нс после фронта такта. Проверяет самопроверка, scope.py phase

volatile uint32_t laps = 0;                    // сколько раз DMA прошёл буфер целиком
volatile bool active = false;
uint32_t ringSize = hal::kRingSize;
uint32_t testPhase = 0;                        // момент чтения на время проверки, 0 = обычный
uint32_t fastPhase = 0;                        // то же для 15 МГц, находит fastReadInit
Gpio* dmaPort = GPIOC;                         // при проверке DMA читает порт A: там такт АЦП
volatile bool burstMode = false;
bool direct = true;
uint32_t requested16 = 0;
bool byCpu = false;                            // последний захват сделал процессор
uint32_t cpuDone = 0, cpuCycles = 0, cpuPhase = 0, cpuX100 = 0;
uint32_t lastCycles = 0;
uint64_t cycles64 = 0;
uint32_t zeroOffset = 1310, zeroScale = 5000;  // перевод кода АЦП в код ЦАП

DmaChannel& channel() { return DMA1->ch[direct ? 0 : 2]; }
uint32_t tcFlag() { return direct ? 1u << 1 : 1u << 9; }

inline void stopRequests() { TIM2->CR1 = 0; }  // нет такта: молчат и TIM3, и TIM4

inline void onLap(uint32_t flagClear) {
    if (burstMode) { stopRequests(); active = false; }
    DMA1->IFCR = flagClear;
    dsb();                                     // иначе прерывание может войти второй раз
    laps = laps + 1;
}

enum Mode : uint32_t { Analog = 0x0, Out50 = 0x3, Float = 0x4, Pull = 0x8, Alt50 = 0xB };
void pinMode(Gpio* g, uint32_t pins, Mode m) {
    for (uint32_t i = 0; i < 16; ++i) {
        if (!(pins >> i & 1)) continue;
        reg& r = i < 8 ? g->CRL : g->CRH;
        const uint32_t s = i % 8 * 4;
        r = (r & ~(0xFu << s)) | (uint32_t(m) << s);
    }
}
constexpr uint32_t kDataPins = 0xE02F;         // PC0-3, 5, 13-15
constexpr uint32_t kKeysA = 0x9F00, kKeysB = 0x00FC;

// --- Экран: PB8-15 данные, PC10 CS, PC11 RESET, PC12 D/C, PD2 WR
constexpr uint32_t CS = 1u << 10, RST = 1u << 11, DC = 1u << 12, WR = 1u << 2;
inline uint32_t busWord(uint32_t byte) { return (byte << 8) | ((~byte & 0xFFu) << 24); }
inline void strobe(uint32_t bsrr) {
    // Одна запись BSRR меняет только PB8-15: подтяжки кнопок на PB2-7 не страдают.
    GPIOB->BSRR = bsrr;
    GPIOD->BRR = WR;
    GPIOD->BRR = WR;
    GPIOD->BSRR = WR;
    GPIOD->BSRR = WR;
}
void command(uint8_t c, std::initializer_list<uint8_t> args = {}) {
    GPIOC->BRR = CS;
    GPIOC->BRR = DC;
    strobe(busWord(c));
    GPIOC->BSRR = DC;
    for (uint8_t a : args) strobe(busWord(a));
    GPIOC->BSRR = CS;
}
void window(int x, int y, int w, int h) {
    const int x1 = x + w - 1, y1 = y + h - 1;
    command(0x2A, {uint8_t(x >> 8), uint8_t(x), uint8_t(x1 >> 8), uint8_t(x1)});
    command(0x2B, {uint8_t(y >> 8), uint8_t(y), uint8_t(y1 >> 8), uint8_t(y1)});
    command(0x2C);
}
void lcdInit() {
    GPIOC->BSRR = RST; board::delayUs(10'000);
    GPIOC->BRR = RST;  board::delayUs(80'000);
    GPIOC->BSRR = RST; board::delayUs(120'000);
    command(0x11); board::delayUs(120'000);
    // Последовательность прочитана из стоковой прошивки.
    command(0xB2, {0x0C, 0x0C, 0x00, 0x33, 0x33});
    command(0xB7, {0x35});
    command(0x3A, {0x05});
    command(0x36, {0x60});
    command(0xBB, {0x1C});
    command(0xC2, {0x05});
    command(0xC3, {0x99});
    command(0xC4, {0x20});
    command(0xC6, {0x0F});
    command(0xD0, {0xA4, 0xA2});
    command(0xE0, {0xD0, 0x00, 0x05, 0x0D, 0x0F, 0x2B, 0x3B, 0x44, 0x4A, 0x18, 0x0F, 0x0B, 0x1F, 0x22});
    command(0xE1, {0xD0, 0x00, 0x05, 0x0D, 0x10, 0x2B, 0x3D, 0x54, 0x50, 0x2F, 0x1F, 0x1F, 0x1F, 0x23});
    command(0x20);                             // без инверсии, как в стоке
    command(0x29);
}

// --- SPI-флеш. Пишем только секторы калибровки, настроек и файлов, остальные данные стока не изменяем.
uint8_t spi(uint8_t v) {
    while (!(SPI1->SR & 2)) {}
    SPI1->DR = v;
    while (!(SPI1->SR & 1)) {}
    return uint8_t(SPI1->DR);
}
inline void flashSelect() { GPIOC->BRR = 1u << 4; }
// Микросхеме нужна пауза между командами: у W25Q до 50 нс после стирания и записи.
// Без неё CS поднимался бы на два такта, 17 нс, и следующая команда могла потеряться.
void flashRelease() {
    while (SPI1->SR & (1u << 7)) {}            // последний такт SPI ещё не кончился
    GPIOC->BSRR = 1u << 4;
    dsb();
    for (int i = 0; i < 4; ++i) __asm volatile("nop\nnop\nnop\nnop");   // не меньше 16 тактов, 133 нс
}
void flashCommand(uint8_t c) {                 // команда из одного байта
    flashSelect();
    spi(c);
    flashRelease();
}
uint8_t flashStatus() {
    flashSelect();
    spi(0x05);
    const uint8_t s = spi(0xFF);
    flashRelease();
    return s;
}
bool flashReady(uint32_t ms) {                 // ждёт конца стирания или записи
    for (uint32_t i = 0; i < ms * 10; ++i) {
        const uint8_t s = flashStatus();
        if (!(s & 1)) return true;
        if (s == 0xFF) return false;           // микросхема не отвечает
        board::delayUs(100);
        hal::now();                            // счётчик тактов не должен обернуться незамеченным
    }
    return false;
}
void flashAddress(uint8_t cmd, uint32_t addr) {
    flashSelect();
    for (uint32_t b : {uint32_t(cmd), addr >> 16, addr >> 8, addr}) spi(uint8_t(b));
}
// Меньше 2 МБ (0x15) или нет ответа: адрес завернулся бы на чужие данные.
bool flashFits() {
    static uint32_t id = 0;
    if (!id) id = hal::flashId();
    return id != 0xFFFFFF && (id & 0xFF) >= 0x15 && (id & 0xFF) <= 0x18;
}
void flashErase(uint32_t addr) {               // 4 КБ; только запускает
    flashCommand(0x06);
    flashAddress(0x20, addr);
    flashRelease();
}
void flashProgram(uint32_t addr, const uint8_t* data, uint32_t n) {   // то же
    flashCommand(0x06);
    flashAddress(0x02, addr);
    while (n--) spi(*data++);
    flashRelease();
}

// Захват процессором. Возвращает false, если темп сбился заметно. Допуск 16 тактов покрывает команды
// до и после пар, поэтому сдвиг меньше трёх выборок не виден. Сузить, когда разброс измерен на плате.
bool cpuCapture(Gpio* port, uint32_t n, uint32_t phase) {
    TIM2->CR1 = 0;
    TIM2->DIER = 0;
    TIM2->PSC = 0;
    TIM2->ARR = hal::kCpuPeriod - 1;
    TIM2->CCR1 = hal::kCpuPeriod / 2;
    TIM2->CCMR1 = 6u << 4;                     // CH1: PWM1
    TIM2->CCER = 1;
    TIM2->EGR = 1;
    TIM2->CNT = phase;
    dsb();
    constexpr uint32_t kPairBytes = 6;
    const uint32_t entry = reinterpret_cast<uint32_t>(&fastPairs) + (hal::kCpuRing - n) * kPairBytes;
    irqOff();
    cpuCycles = fastCapture(hal::ring, port, entry | 1, &TIM2->CR1);
    irqOn();
    TIM2->CR1 = 0;
    const uint32_t want = n * hal::kCpuPeriod;
    return cpuCycles + 16 > want && cpuCycles < want + 16;
}
}  // namespace

extern "C" void clockInit() {
    RCC->CR |= 1u << 16;                       // кварц 20 МГц
    uint32_t n = 0;
    while (!(RCC->CR & (1u << 17)) && ++n < 200'000) {}
    FLASH_ACR = 0x12;                          // 2 такта ожидания, предвыборка (как в стоке)
    const bool hse = RCC->CR & (1u << 17);
    // APB1 = /2, APB2 = /1, ADC = /8, USB = /2.5 (для GD32: 120 / 2.5 = 48 МГц)
    uint32_t cfgr = (4u << 8) | (3u << 14) | (2u << 22);
    cfgr |= hse ? (1u << 16) | (4u << 18)      // 20 × 6 = 120
                : (14u << 18);                 // запасной вариант: 8 / 2 × 16 = 64
    RCC->CFGR = cfgr;
    RCC->CR |= 1u << 24;
    while (!(RCC->CR & (1u << 25))) {}
    RCC->CFGR = cfgr | 2;
    while ((RCC->CFGR & 0xC) != 8) {}
}

extern "C" void dma1Channel1Irq() { onLap(0xFu); }
extern "C" void dma1Channel3Irq() { onLap(0xFu << 8); }

namespace hal {
alignas(4) uint16_t ring[kArenaBytes / 2];

// Счётчик тактов 32-битный (оборот 35 с). Главный цикл зовёт now() намного чаще.
uint64_t now() {
    const uint32_t c = DWT_CYCCNT;
    cycles64 += uint32_t(c - lastCycles);
    lastCycles = c;
    return cycles64;
}

void samplerStart(uint32_t period, bool burst, uint32_t size) {
    samplerStop();
    ringSize = size;
    byCpu = burst && period == kCpuPeriod;
    if (byCpu) {
        cpuDone = cpuCapture(GPIOC, size, cpuPhase) ? size : 0;
        return;
    }
    direct = period < kDirectBelow;
    const uint32_t adc = direct ? period : kSlowAdcPeriod;

    laps = 0;
    burstMode = burst;
    requested16 = 0;

    TIM2->PSC = 0;
    TIM2->ARR = adc - 1;
    TIM2->CCR1 = adc / 2;
    const uint32_t phase = testPhase ? testPhase : period == kFastDmaPeriod && fastPhase ? fastPhase : kReadPhase;
    TIM2->CCR3 = std::min(phase, adc - 1);
    TIM2->CCMR1 = 6u << 4;                     // CH1: PWM1
    TIM2->CCMR2 = 7u << 4;                     // CH3: PWM2, фронт в момент CCR3
    TIM2->CCER = 1;
    TIM2->CR2 = 6u << 4;                       // TRGO = OC3REF
    TIM2->EGR = 1;
    TIM2->CNT = 0;

    if (!direct) {
        TIM3->CR1 = 1u << 2;                   // URS: программное обновление не шлёт запрос DMA
        TIM3->PSC = 0;
        TIM3->ARR = period / adc - 1;
        TIM3->CR2 = 2u << 4;                   // TRGO = переполнение
        TIM3->SMCR = 0;
        TIM3->EGR = 1;
        TIM3->SMCR = (1u << 4) | 7;            // счёт импульсов TIM2
    }
    TIM4->PSC = 0;
    TIM4->ARR = 0xFFFF;
    TIM4->SMCR = 0;
    TIM4->EGR = 1;
    TIM4->SMCR = ((direct ? 1u : 2u) << 4) | 7;

    // Включённый канал перенастраивать нельзя: CNDTR не запишется.
    DMA1->ch[0].CCR = 0;
    DMA1->ch[2].CCR = 0;
    DmaChannel& d = channel();
    DMA1->IFCR = 0x0FFFFFFF;
    d.CPAR = reinterpret_cast<uint32_t>(&dmaPort->IDR);
    d.CMAR = reinterpret_cast<uint32_t>(ring);
    d.CNDTR = size;
    // Высший приоритет, память 16 бит, периферия 16 бит, инкремент, кольцо, прерывание конца круга.
    d.CCR = (3u << 12) | (1u << 10) | (1u << 8) | (1u << 7) | (1u << 5) | (1u << 1) | 1;

    TIM2->SR = 0;
    TIM3->SR = 0;
    if (direct) {
        TIM2->DIER = 1u << 11;                 // запрос DMA от CH3
    } else {
        TIM3->DIER = 1u << 8;                  // запрос DMA от переполнения
        TIM3->CNT = 0;
        TIM3->CR1 = (1u << 2) | 1;
    }
    TIM4->CNT = 0;
    TIM4->CR1 = 1;
    active = true;
    dsb();
    TIM2->CR1 = 1;
}

void samplerStop() {
    stopRequests();
    dsb();
    board::delayUs(1);                         // последний перенос успевает завершиться
    if (active || TIM4->CR1) requested16 = TIM4->CNT;
    active = false;
    TIM4->CR1 = 0;
    TIM3->CR1 = 0;
    TIM2->DIER = 0;
    TIM3->DIER = 0;
}

bool samplerRunning() {
    // Небольшая пауза без обращений к шине: DMA не должен ждать процессор.
    for (int i = 0; i < 8; ++i) __asm volatile("nop\nnop\nnop\nnop");
    return active;
}

uint64_t samplerWritten() {
    if (byCpu) return ringSize;
    DmaChannel& d = channel();
    for (;;) {
        const uint32_t l = laps;
        const uint32_t left = d.CNDTR;
        const bool pending = DMA1->ISR & tcFlag();   // круг кончился, прерывание ещё не прошло
        dsb();
        if (!pending && l == laps) return uint64_t(l) * ringSize + (ringSize - left);
    }
}

uint32_t samplerLost() {
    samplerStop();
    if (byCpu) return ringSize - cpuDone;      // темп сбился: испорчена вся запись
    const uint32_t moved = uint32_t(samplerWritten());
    return uint16_t(requested16 - moved);
}

void setGain(int gain) {
    // Ровно одна из линий PC6, PC7, PA1, PC8, PA2 в единице, как в стоке.
    GPIOC->BRR = 0x1C0;
    GPIOA->BRR = 0x6;
    switch (gain) {
        case 0: GPIOC->BSRR = 1u << 6; break;
        case 1: GPIOC->BSRR = 1u << 7; break;
        case 2: GPIOA->BSRR = 1u << 1; break;
        case 3: GPIOC->BSRR = 1u << 8; break;
        default: GPIOA->BSRR = 1u << 2; break;
    }
    board::delayUs(5000);
}
void setZeroLine(uint16_t offset, uint32_t scale) { zeroOffset = offset; zeroScale = scale; }
void setZeroDac(int dac) {
    DAC->DHR12R1 = uint32_t(std::clamp(dac, 0, 4095));
    board::delayUs(5000);
}
void setGroundCode(int code) { setZeroDac(int(zeroOffset + zeroScale * uint32_t(code) / 1000)); }
void setAcCoupling(bool ac) {                  // в стоке при подписи DC на PA3 единица
    if (ac) GPIOA->BRR = 1u << 3; else GPIOA->BSRR = 1u << 3;
}

bool (*tap)(int, int, int, int, const uint16_t*, uint16_t) = nullptr;

void blit(int x, int y, int w, int h, const uint16_t* px) {
    if (tap && tap(x, y, w, h, px, 0)) return;
    window(x, y, w, h);
    GPIOC->BRR = CS;
    for (const uint16_t* end = px + w * h; px < end; ++px) {
        strobe(busWord(*px >> 8));
        strobe(busWord(*px & 0xFF));
    }
    GPIOC->BSRR = CS;
    if (remote::mirroring) remote::sendPixels(x, y, w, h, px - w * h);
}
void fill(int x, int y, int w, int h, uint16_t color) {
    if (tap && tap(x, y, w, h, nullptr, color)) return;
    window(x, y, w, h);
    const uint32_t hi = busWord(color >> 8), lo = busWord(color & 0xFF);
    GPIOC->BRR = CS;
    for (int n = w * h; n > 0; --n) { strobe(hi); strobe(lo); }
    GPIOC->BSRR = CS;
    if (remote::mirroring) remote::sendFill(x, y, w, h, color);
}

// Как в стоке: на время замера выход внешнего АЦП отключён. Вероятная причина: его пятивольтовые
// уровни приходят на ножки, которые 5 В не любят, и лишний ток сбивает внутренний АЦП.
// Сток при этом сам прижимает шину к земле, нам хватает подтяжки: если PC9 окажется не тем
// выводом, два выхода не столкнутся.
int batteryCode() {
    GPIOC->BSRR = 1u << 9;
    GPIOC->BRR = kDataPins;
    pinMode(GPIOC, kDataPins, Pull);
    board::delayUs(3000);                      // столько же ждёт сток
    constexpr int kSamples = 32;               // по 17 мкс
    uint32_t sum = 0;
    int n = 0;
    for (; n < kSamples; ++n) {
        ADC2->CR2 |= 1u << 22;                 // SWSTART
        const uint32_t from = DWT_CYCCNT;
        while (!(ADC2->SR & 2) && DWT_CYCCNT - from < 100 * kCyclesPerUs) {}
        if (!(ADC2->SR & 2)) break;            // молчит: не ждать вечно
        sum += ADC2->DR & 0xFFF;               // чтение снимает готовность
    }
    pinMode(GPIOC, kDataPins, Float);
    GPIOC->BRR = 1u << 9;
    board::delayUs(2);
    return n == kSamples ? int(sum / kSamples) : 0;
}
bool charging() { return !(GPIOB->IDR & 2); }  // PB1 с подтяжкой, при зарядке 0: сток рисует по нему молнию

uint16_t keys() {
    // Код кнопки -> порт и пин (PB7, 6, 5, 2, 4, 3, PA15, 8, 12, 11, 10, 9).
    static constexpr uint8_t pin[12] = {7, 6, 5, 2, 4, 3, 16 + 15, 16 + 8, 16 + 12, 16 + 11, 16 + 10, 16 + 9};
    const uint32_t both = (GPIOB->IDR & 0xFFFF) | (GPIOA->IDR << 16);
    uint16_t r = 0;
    for (int i = 0; i < 12; ++i) if (!(both >> pin[i] & 1)) r |= uint16_t(1u << i);
    return r | remote::keys();
}

uint32_t flashId() {
    flashReady(1000);
    flashSelect();
    spi(0x9F);
    uint32_t id = 0;
    for (int i = 0; i < 3; ++i) id = id << 8 | spi(0xFF);
    flashRelease();
    return id;
}
void flashRead(uint32_t addr, uint8_t* to, uint32_t n) {
    flashReady(1000);                          // занятая записью микросхема отдала бы мусор
    flashAddress(0x03, addr);
    while (n--) *to++ = spi(0xFF);
    flashRelease();
}
bool writeCalibration(const uint8_t* data, uint32_t n) {
    if (n > 256 || !flashFits() || !flashReady(1000)) return false;
    flashErase(kCalibrationAt);
    if (!flashReady(1000)) return false;
    flashProgram(kCalibrationAt, data, n);
    return flashReady(100);
}
bool flashBusy() {
    const uint8_t s = flashStatus();
    return (s & 1) && s != 0xFF;               // 0xFF: микросхемы нет, ждать нечего
}
void eraseSettings() { if (flashFits()) flashErase(kSettingsAt); }
void programSettings(uint32_t offset, const uint8_t* data, uint32_t n) {
    if (flashFits() && offset < kSettingsSize && offset % 256 + n <= 256) flashProgram(kSettingsAt + offset, data, n);
}
bool eraseFileSector(uint32_t sector) {
    if (sector >= kFileSectors || !flashFits() || !flashReady(1000)) return false;
    flashErase(kFilesAt + sector * kSector);
    return flashReady(1000);
}
bool programFile(uint32_t at, const uint8_t* data, uint32_t n) {
    if (at >= kFileSectors * kSector || at % 256 + n > 256 || !flashFits() || !flashReady(1000)) return false;
    flashProgram(kFilesAt + at, data, n);
    return flashReady(100);
}
}  // namespace hal

namespace board {
void delayUs(uint32_t us) {
    const uint32_t from = DWT_CYCCNT, n = us * hal::kCyclesPerUs;
    while (DWT_CYCCNT - from < n) {}
}
bool clockOk() { return RCC->CFGR & (1u << 16); }

void stage(Stage s) { remoteBox.stage = uint32_t(s); }

void init() {
    stage(Stage::Pins);
    SCB_DEMCR |= 1u << 24;
    DWT_CYCCNT = 0;
    DWT_CTRL |= 1;
    RCC->AHBENR |= 1;                                     // DMA1
    RCC->APB2ENR |= 1 | (0xFu << 2) | (1u << 10) | (1u << 12);   // AFIO, порты A-D, АЦП2, SPI1
    RCC->APB1ENR |= 7 | (1u << 29);                       // TIM2-4, DAC
    dsb();
    AFIO->MAPR = 2u << 24;                                // JTAG выключен, SWD остаётся живым

    GPIOC->BSRR = CS | RST | DC | (1u << 4);
    GPIOD->BSRR = WR;
    pinMode(GPIOB, 0xFF00, Out50);
    pinMode(GPIOC, CS | RST | DC | (1u << 4) | (7u << 6) | (1u << 9), Out50);
    pinMode(GPIOD, WR, Out50);
    GPIOC->BRR = 1u << 9;                                 // PC9 = OE АЦП, активен низким
    pinMode(GPIOC, kDataPins, Float);
    GPIOA->BSRR = kKeysA;                                 // подтяжка вверх
    GPIOB->BSRR = kKeysB | 2;
    pinMode(GPIOA, kKeysA, Pull);
    pinMode(GPIOB, kKeysB | 2, Pull);
    pinMode(GPIOA, 0x0E, Out50);
    pinMode(GPIOA, 1u << 4, Analog);
    pinMode(GPIOB, 1, Analog);
    pinMode(GPIOA, 1 | (1u << 5) | (1u << 7), Alt50);     // такт АЦП, SCK, MOSI
    pinMode(GPIOA, 1u << 6, Float);

    // Батарея: АЦП2, канал 8 (PB0), самая долгая выборка 239,5 такта, запуск программой.
    ADC2->SMPR2 = 7u << 24;
    ADC2->SQR3 = 8;
    ADC2->CR2 = 1 | (7u << 17) | (1u << 20);
    delayUs(10);
    for (const uint32_t bit : {1u << 3, 1u << 2}) {       // сброс калибровки, калибровка
        ADC2->CR2 |= bit;
        for (const uint32_t from = DWT_CYCCNT; ADC2->CR2 & bit && DWT_CYCCNT - from < 1000 * hal::kCyclesPerUs;) {}
    }

    DAC->CR = 1;
    SPI1->CR1 = (1u << 9) | (1u << 8) | (1u << 6) | (2u << 3) | (1u << 2);   // ведущий, 15 МГц
    NVIC_ISER0 = (1u << 11) | (1u << 13);
    stage(Stage::Lcd);
    lcdInit();
}

uint32_t dmaTest(uint32_t period, bool lcdLoad) {
    hal::samplerStart(period, false, hal::kRingSize);
    const uint32_t from = DWT_CYCCNT, limit = hal::kRingSize * period * 16;
    for (uint32_t line = 0; laps < 4; ++line) {
        if (DWT_CYCCNT - from > limit) { hal::samplerStop(); return kDmaDead; }
        if (lcdLoad) hal::fill(0, 232 + int(line % 8), 320, 1, uint16_t(line * 0x0841));
        else hal::samplerRunning();
    }
    return hal::samplerLost();
}

uint32_t readPhase() { return kReadPhase; }
bool phaseTest(uint32_t period, uint16_t bad[kPhases]) {
    constexpr uint32_t n = hal::kSmallRing, skip = dso::Acquisition::kWarmup;
    uint32_t sum[kPhases] = {};
    int low = 255, high = 0;
    hal::setGain(0);
    for (int code = 116; code < 140; ++code) {                  // шум сам перекидывает код между соседними
        hal::setGroundCode(code);
        for (uint32_t p = 1; p < period; ++p) {
            testPhase = p;
            hal::samplerStart(period, true, n);
            // Рисуем: худший случай, DMA ждёт процессор и читает позже.
            for (uint32_t line = 0; active && line < 1000; ++line) hal::fill(0, 232 + int(line % 8), 320, 1, 0);
            hal::samplerStop();
            uint32_t total = 0;
            for (uint32_t i = skip; i < n; ++i) total += dso::decode(hal::ring[i]);
            const int mean = int(total / (n - skip));
            for (uint32_t i = skip; i < n; ++i) {
                const int d = int(dso::decode(hal::ring[i])) - mean;
                sum[p] += d > 6 || d < -6;
            }
            low = std::min(low, mean);
            high = std::max(high, mean);
        }
    }
    testPhase = 0;
    for (uint32_t p = 0; p < kPhases; ++p) bad[p] = uint16_t(std::min<uint32_t>(sum[p], 9999));
    return low < 126 && high > 129;
}

// На 15 МГц период 67 нс, а данные АЦП верны через 18...30 нс после фронта такта и до следующей смены.
// Такт выведен на PA0, первые 33 нс он высокий. Поэтому DMA читает порт A вместо АЦП: если такт
// в этот миг всегда низкий, даже при рисовании, то и данные АЦП в нём верны. Сигнал на входе не мешает.
bool fastReadInit() {
    constexpr uint32_t n = hal::kSmallRing, P = hal::kFastDmaPeriod;
    uint32_t good = 0;                                          // бит p: чтение на p тактов позже фронта годится
    dmaPort = GPIOA;
    for (uint32_t p = 1; p < P; ++p) {
        testPhase = p;
        bool low = true;
        for (const bool draw : {false, true}) {
            hal::samplerStart(P, true, n);
            for (const uint32_t from = DWT_CYCCNT; active && DWT_CYCCNT - from < n * P * 16;)
                if (draw) hal::fill(0, 232, 320, 1, 0); else hal::samplerRunning();
            low = low && !active;                               // DMA вообще не работает
            if (hal::samplerLost()) low = false;
            for (uint32_t i = dso::Acquisition::kWarmup; i < n; ++i) if (hal::ring[i] & 1) low = false;
        }
        good |= uint32_t(low) << p;
    }
    dmaPort = GPIOC;
    testPhase = 0;
    fastPhase = 0;
    // Момент 0 таймер не умеет (нет фронта), судим о нём по соседям.
    if ((good >> 1 & 1) && (good >> (P - 1) & 1)) good |= 1;
    if (good == (1u << P) - 1) return false;                    // высоким такт не видели ни разу: его нет на ножке
    // Берём самый далёкий от негодных, из двух равных соседей поздний: ранний край опаснее.
    uint32_t best = 0;
    for (uint32_t p = 1; p < P; ++p) {
        uint32_t room = 0;
        while ((good >> ((p + room) % P) & 1) && (good >> ((p + P - room) % P) & 1)) ++room;
        if (room > best || (room && room == best && p == fastPhase + 1)) { best = room; fastPhase = p; }
    }
    return fastPhase != 0;
}
uint32_t fastReadPhase() { return fastPhase; }

// АЦП выдаёт новые данные через 18...30 нс после фронта такта, а период всего 50 нс, поэтому
// важно, в какой момент внутри него читать. Такт выведен на PA0: читаем тем же кодом порт A
// и при каждом сдвиге видим уровень такта в момент чтения. Сигнал на входе тут не нужен.
bool cpu20Init() {
    constexpr uint32_t n = 2048, P = hal::kCpuPeriod;
    hal::samplerStop();
    uint32_t high = 0;
    cpuX100 = 0;
    for (uint32_t phase = 0; phase < P; ++phase) {
        const bool steady = cpuCapture(GPIOA, n, phase);
        cpuX100 = cpuCycles * 100 / n;
        if (!steady) return false;
        const uint32_t level = hal::ring[dso::Acquisition::kWarmup] & 1;
        for (uint32_t i = dso::Acquisition::kWarmup; i < n; ++i)
            if ((hal::ring[i] & 1u) != level) return false;     // чтение уплывает относительно такта
        high |= level << phase;
    }
    int rise = -1, rises = 0;
    for (uint32_t phase = 0; phase < P; ++phase)
        if ((high >> phase & 1) && !(high >> ((phase + P - 1) % P) & 1)) { rise = int(phase); ++rises; }
    if (rises != 1) return false;
    cpuPhase = (uint32_t(rise) + 4) % P;                        // 33...42 нс после фронта
    return true;
}
uint32_t cpu20CyclesX100() { return cpuX100; }

uint32_t searchCostX10(uint32_t period) {
    dso::Acquisition acq;
    return acq.benchmarkSearch(period);
}

uint32_t scanCostX10(uint32_t period) {
    // Обычный путь потока: поиск триггера и упаковка, пока DMA занимает шину.
    dso::Acquisition acq;
    uint32_t worst = 0;
    for (dso::Store store : {dso::Store::Packed, dso::Store::Peak, dso::Store::Hd}) {
        const uint32_t t = acq.benchmark(store, period);
        if (t > worst) worst = t;
    }
    return worst;
}
}  // namespace board
