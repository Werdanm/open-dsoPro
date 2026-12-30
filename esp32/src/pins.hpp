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
            const int pins[] = {kClk, kDio};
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
            gpio_set_pull_mode(gpio_num_t(kDio), GPIO_PULLUP_ONLY);
            dedic_gpio_cpu_ll_write_all(clk_ | dio_);
            dedic_gpio_cpu_ll_enable_output(clk_ | dio_);
        } else {
            if (bundle_) dedic_gpio_del_bundle(bundle_);
            bundle_ = nullptr;
            pinMode(kClk, INPUT);                              // прибор работает так, будто отладчика нет
            pinMode(kDio, INPUT);
        }
    }
    void clock(uint32_t hz) { half_ = (getCpuFrequencyMhz() * 1'000'000 / hz + 1) / 2; }
    void reset(bool on) { digitalWrite(kReset, on ? LOW : HIGH); }
    uint8_t state() { return uint8_t(digitalRead(kClk) | digitalRead(kDio) << 1 | digitalRead(kReset) << 7); }
    uint32_t micros() { return uint32_t(esp_timer_get_time()); }
    void sleep(uint32_t us) { if (us >= 2000) delay(us / 1000); else delayMicroseconds(us); }

    // Прибор читает SWDIO по нарастанию SWCLK и по нему же меняет свои данные, поэтому мы пишем и читаем при нуле.
    void put(bool bit) { edge(bit ? dio_ : 0); edge(bit ? dio_ | clk_ : clk_); }
    bool get() {
        edge(dio_);
        const bool bit = dedic_gpio_cpu_ll_read_in() & in_;
        edge(dio_ | clk_);
        return bit;
    }
    void drive(bool on) { dedic_gpio_cpu_ll_enable_output(on ? clk_ | dio_ : clk_); }

private:
    // Пауза отсчитывается от самого фронта: прерывание Wi-Fi может её растянуть, но не укоротить.
    void edge(uint32_t value) {
        dedic_gpio_cpu_ll_write_all(value);
        const uint32_t from = esp_cpu_get_cycle_count();
        while (esp_cpu_get_cycle_count() - from < half_) {}
    }
    dedic_gpio_bundle_handle_t bundle_ = nullptr;
    uint32_t clk_ = 0, dio_ = 0, in_ = 0, half_ = 80;
    bool on_ = true;
};
