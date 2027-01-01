// Ножки SWD на ESP32-C3. Обычная запись в ножку идёт через медленную шину, а у этих выделен свой регистр в процессоре.
#pragma once
#include <Arduino.h>
#include <driver/dedic_gpio.h>
#include <esp_cpu.h>
#include <esp_timer.h>
#include <hal/dedic_gpio_cpu_ll.h>

class SwdPins {
public:
    static constexpr int kClk = 6, kDio = 7, kReset = 5;       // как у wireless-esp8266-dap, провода те же
    void begin() {
        pinMode(kReset, OUTPUT_OPEN_DRAIN);                    // только прижимаем к земле, единицу держит сам прибор
        digitalWrite(kReset, HIGH);
        connect(false);
    }
    void connect(bool on) {
        if (on == on_) return;
        on_ = on;
        if (on) {
            const int pins[] = {clkPin(), dioPin()};
            dedic_gpio_bundle_config_t c{};
            c.gpio_array = pins;
            c.array_size = 2;
            c.flags.in_en = c.flags.out_en = 1;
            ESP_ERROR_CHECK(dedic_gpio_new_bundle(&c, &bundle_));
            uint32_t mask = 0;
            dedic_gpio_get_out_mask(bundle_, &mask);
            clk_ = mask & -mask;
            dio_ = mask & ~clk_;
            dedic_gpio_get_in_mask(bundle_, &mask);
            in_ = mask & ~(mask & -mask);
            gpio_set_pull_mode(gpio_num_t(dioPin()), GPIO_PULLUP_ONLY);
            // Самый слабый выход. С обычным фронт такой крутой, что на проводе звенит, прибор насчитывает лишние такты
            // и ответ приходит без части битов: на 100 кГц так же, как на 8 МГц.
            for (const int pin : pins) gpio_set_drive_capability(gpio_num_t(pin), GPIO_DRIVE_CAP_0);
            dedic_gpio_cpu_ll_write_all(clk_ | dio_);
            dedic_gpio_cpu_ll_enable_output(clk_ | dio_);
        } else {
            if (bundle_) dedic_gpio_del_bundle(bundle_);
            bundle_ = nullptr;
            pinMode(kClk, INPUT);                              // прибор работает так, будто отладчика нет
            pinMode(kDio, INPUT);
        }
    }
    /** Поменять SWCLK и SWDIO местами: при пайке их путают чаще всего. */
    void swap() {
        connect(false);
        crossed_ = !crossed_;
        connect(true);
    }
    void clock(uint32_t hz) { half_ = (getCpuFrequencyMhz() * 1'000'000 / hz + 1) / 2; }
    void reset(bool on) { digitalWrite(kReset, on ? LOW : HIGH); }
    uint8_t state() { return uint8_t(digitalRead(clkPin()) | digitalRead(dioPin()) << 1 | digitalRead(kReset) << 7); }
    uint32_t micros() { return uint32_t(esp_timer_get_time()); }
    void sleep(uint32_t us) { if (us >= 2000) delay(us / 1000); else delayMicroseconds(us); }

    // Прибор читает SWDIO по нарастанию SWCLK и по нему же меняет свои данные, поэтому мы пишем и читаем при нуле.
    // Биты идут младшими вперёд. Код лежит в RAM: из flash он то и дело ждал бы, пока Wi-Fi освободит кэш.
    IRAM_ATTR __attribute__((noinline)) void out(uint32_t v, unsigned n) {
        const uint32_t clk = clk_, dio = dio_, half = half_;
        if (half > kFree) for (; n--; v >>= 1) { const uint32_t bit = v & 1 ? dio : 0; edge(bit, half); edge(bit | clk, half); }
        else for (; n--; v >>= 1) {
            const uint32_t bit = v & 1 ? dio : 0;
            dedic_gpio_cpu_ll_write_all(bit);
            asm volatile("nop; nop; nop");                    // данным надо установиться до нарастания
            dedic_gpio_cpu_ll_write_all(bit | clk);
        }
    }
    IRAM_ATTR __attribute__((noinline)) uint32_t in(unsigned n) {
        const uint32_t clk = clk_, high = in_, half = half_;
        uint32_t v = 0;
        const unsigned rest = 32 - n;
        if (half > kFree) for (; n--;) {
            edge(0, half);
            v = v >> 1 | (dedic_gpio_cpu_ll_read_in() & high ? 1u << 31 : 0);
            edge(clk, half);
        } else for (; n--;) {
            dedic_gpio_cpu_ll_write_all(0);
            asm volatile("nop; nop; nop; nop");               // ножка доходит до процессора за несколько его тактов
            const uint32_t now = dedic_gpio_cpu_ll_read_in();
            dedic_gpio_cpu_ll_write_all(clk);
            v = v >> 1 | (now & high ? 1u << 31 : 0);
        }
        return v >> rest;
    }
    void drive(bool on) { dedic_gpio_cpu_ll_enable_output(on ? clk_ | dio_ : clk_); }

private:
    static constexpr uint32_t kFree = 8;                       // от 10 МГц паузы не нужны: сами команды занимают больше
    // Пауза отсчитывается от самого фронта: прерывание Wi-Fi может её растянуть, но не укоротить.
    static inline __attribute__((always_inline)) void edge(uint32_t value, uint32_t half) {
        dedic_gpio_cpu_ll_write_all(value);
        const uint32_t from = esp_cpu_get_cycle_count();
        while (esp_cpu_get_cycle_count() - from < half) {}
    }
    dedic_gpio_bundle_handle_t bundle_ = nullptr;
    uint32_t clk_ = 0, dio_ = 0, in_ = 0, half_ = 80;
    bool on_ = true, crossed_ = false;                         // crossed_: провода припаяны наоборот
    int clkPin() const { return crossed_ ? kDio : kClk; }
    int dioPin() const { return crossed_ ? kClk : kDio; }
};
