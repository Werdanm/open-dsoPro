// Генератор на ESP32: слушает команды по USB (115200) и по Wi-Fi (radio.hpp) и выдаёт сигнал на GPIO25.
// Ответ всегда одна строка: «ok ...» или «err ...». Кроме команд из command.hpp есть
//   id     кто это и какой набор команд: «ok dsogen 10»
//   freq   частота и заполнение меандра, какими они вышли на самом деле: «ok 7004104 500», у других сигналов «ok 0 0»
//   sent   сколько импульсов выдано и идёт ли выдача: «ok 60 0»
//   wifi   что с сетью: «ok off», «ok connecting КОД ИМЯ» или «ok online АДРЕС ДБМ ИМЯ»
// и только по USB:
//   scan                какие сети видно: «ok», дальше имена через табуляцию
//   wifi ИМЯ<tab>ПАРОЛЬ подключиться и запомнить, wifi off забыть и выключить радио
//
// Один вывод на всё: щуп не переставлять. GPIO25 выбран потому, что на нём есть ЦАП.
#include <Arduino.h>
#include <driver/dac_continuous.h>
#include <driver/rtc_io.h>

#include <atomic>
#include <utility>

#include "command.hpp"
#include "radio.hpp"

namespace {
constexpr uint8_t kPin = 25;
constexpr uint32_t kTickNs = 100;           // шаг ширины импульса

uint8_t table[gen::kSamples];
gen::Upload upload;
rmt_data_t train[gen::kTrainPulses];
dac_continuous_handle_t dac = nullptr;
gen::Command now;
TaskHandle_t worker = nullptr;
std::atomic<bool> busy{false}, quit{false};
std::atomic<uint32_t> sent{0};

// Ширину отмеряет RMT (передатчик импульсов), поэтому прерывания её не портят. Промежуток между импульсами
// выдерживает процессор: точность там не нужна, важно только, чтобы счёт был верным.
void pulseTask(void*) {
    int64_t at = esp_timer_get_time();
    gen::Gaps gaps{now.seed};
    for (uint32_t n = 1; !quit && (!now.count || n <= now.count); ++n) {
        at += now.kind == gen::Kind::Random ? gaps.next(now.periodUs, now.untilUs) : now.periodUs;
        for (int64_t left; (left = at - esp_timer_get_time()) > 0 && !quit;) {
            if (left > 3000) vTaskDelay(1); else delayMicroseconds(uint32_t(left));
        }
        if (quit) break;
        rmt_data_t d{};
        d.level0 = 1;
        d.duration0 = (now.width(n) + kTickNs / 2) / kTickNs;
        d.level1 = 0;
        d.duration1 = 1;
        if (!rmtWrite(kPin, &d, 1, 100)) break;            // не выдан: счётчик это покажет
        sent = n;
    }
    busy = false;
    vTaskDelete(nullptr);
}

// Новое заполнение ШИМ берёт с начала следующего периода, поэтому обрезанных импульсов нет.
void sweepTask(void*) {
    const int64_t began = esp_timer_get_time();
    const float steps = float(1u << gen::squareBits(now.hz, now.duty == 500 ? 501 : now.duty));
    while (!quit) {
        const float ms = float((esp_timer_get_time() - began) / 1000 % now.sweepMs);
        ledcWrite(kPin, uint32_t(gen::sweepDuty(now, ms) * steps / 1000));
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    busy = false;
    vTaskDelete(nullptr);
}

void stopAll() {
    quit = true;
    while (busy) delay(1);
    if (dac) {
        dac_continuous_disable(dac);
        dac_continuous_del_channels(dac);
        dac = nullptr;
        rtc_gpio_deinit(gpio_num_t(kPin));                 // после ЦАП вывод остаётся аналоговым
    }
    if (now.kind == gen::Kind::Square || now.kind == gen::Kind::Pwm) ledcDetach(kPin);
    if (now.kind == gen::Kind::Pulses || now.kind == gen::Kind::Random || now.kind == gen::Kind::Train) rmtDeinit(kPin);
    pinMode(kPin, OUTPUT);
    digitalWrite(kPin, LOW);
    now = {};
    sent = 0;
}

// table крутится по кругу, rate отсчётов в секунду.
bool startDac(uint32_t rate) {
    // Этот ЦАП берёт отсчёты парами и выдаёт второй раньше первого: видно на записи с прибора. Меняем местами заранее.
    for (int i = 0; i < gen::kSamples; i += 2) std::swap(table[i], table[i + 1]);
    dac_continuous_config_t cfg{};
    cfg.chan_mask = DAC_CHANNEL_MASK_CH0;                  // GPIO25
    cfg.desc_num = 8;
    cfg.buf_size = 2048;
    cfg.freq_hz = rate;
    cfg.clk_src = DAC_DIGI_CLK_SRC_DEFAULT;
    cfg.chan_mode = DAC_CHANNEL_MODE_SIMUL;
    if (dac_continuous_new_channels(&cfg, &dac) != ESP_OK) { dac = nullptr; return false; }
    size_t loaded = 0;
    return dac_continuous_enable(dac) == ESP_OK &&
           dac_continuous_write_cyclically(dac, table, sizeof table, &loaded) == ESP_OK && loaded == sizeof table;
}

// 10, 8 и 5 МГц делятся из 80 МГц ровно, а на 3 и 7 МГц делитель дробный: период в среднем верный, но отдельные фронты сдвинуты
// на один такт, 12,5 нс. В усреднении это видно: захваты 7 МГц расходятся сильнее, чем 5.
bool startSquare(const gen::Command& c) {
    const int bits = gen::squareBits(c.hz, c.duty);
    return ledcAttach(kPin, c.hz, uint8_t(bits)) && ledcWrite(kPin, gen::squareLevel(c.hz, c.duty));
}

bool startSweep(const gen::Command& c) {
    if (!ledcAttach(kPin, c.hz, uint8_t(gen::squareBits(c.hz, c.duty == 500 ? 501 : c.duty)))) return false;
    quit = false;
    busy = true;
    if (xTaskCreatePinnedToCore(sweepTask, "sweep", 4096, nullptr, 2, &worker, 1) == pdPASS) return true;
    busy = false;
    return false;
}

bool startPulses() {
    if (!rmtInit(kPin, RMT_TX_MODE, RMT_MEM_NUM_BLOCKS_1, 1'000'000'000 / kTickNs)) return false;
    quit = false;
    busy = true;
    // Ожидание короче 3 мс задача крутит сама, поэтому живёт на отдельном ядре.
    if (xTaskCreatePinnedToCore(pulseTask, "pulses", 4096, nullptr, 2, &worker, 1) == pdPASS) return true;
    busy = false;
    return false;
}

// Всю последовательность передатчик повторяет сам, без процессора: ширины и промежутки точные.
bool startTrain(const gen::Command& c) {
    size_t n = 0;
    for (int g = 0; g < c.groupCount; ++g) {
        rmt_data_t d{};
        d.level0 = 1;
        d.duration0 = c.groups[g].highNs / kTickNs;
        d.level1 = 0;
        d.duration1 = c.groups[g].lowNs / kTickNs;
        for (uint32_t i = 0; i < c.groups[g].repeat; ++i) train[n++] = d;
    }
    return rmtInit(kPin, RMT_TX_MODE, RMT_MEM_NUM_BLOCKS_8, 1'000'000'000 / kTickNs) && rmtWriteLooping(kPin, train, n);
}

/** Выполнить команду и вернуть ответ. cable: пришла по USB, только оттуда можно менять сеть. */
String run(const char* line, bool cable) {
    if (!strcmp(line, "id")) return gen::kId;
    if (!strcmp(line, "sent")) return "ok " + String(sent.load()) + " " + String(int(busy.load()));
    if (!strcmp(line, "freq")) {
        const bool square = now.kind == gen::Kind::Square;
        const uint32_t steps = 1u << gen::squareBits(now.hz, now.duty);
        return "ok " + String(square ? ledcReadFreq(kPin) : 0) + " " +
               String(square ? (gen::squareLevel(now.hz, now.duty) * 1000 + steps / 2) / steps : 0);
    }
    if (!strcmp(line, "wifi")) return radio::state();
    if (!strcmp(line, "scan") || !strncmp(line, "wifi ", 5)) {
        if (!cable) return "err usb only";
        return line[0] == 's' ? radio::scan() : radio::set(line + 5);
    }
    if (!strncmp(line, "data ", 5)) return upload.load(line + 5) ? "ok" : "err data";
    gen::Command c;
    if (!gen::parse(line, c)) return "err command";
    stopAll();
    now = c;
    bool ok = true;
    switch (c.kind) {
        case gen::Kind::Off: break;
        case gen::Kind::Square: ok = startSquare(c); break;
        case gen::Kind::Pwm: ok = startSweep(c); break;
        case gen::Kind::Sine: gen::sineTable(c, table); ok = startDac(c.hz * gen::kPerPeriod); break;
        case gen::Kind::Pulses: case gen::Kind::Random: ok = startPulses(); break;
        case gen::Kind::Wave: gen::waveTable(c, table); ok = startDac(gen::waveRate(c)); break;
        case gen::Kind::Table: upload.fill(c, table); ok = startDac(c.rate); break;
        case gen::Kind::Train: ok = startTrain(c); break;
        case gen::Kind::Dc: gen::levelTable(c, table); ok = startDac(gen::kLevelRate); break;
    }
    if (!ok) stopAll();
    return ok ? "ok" : "err hardware";
}

// Строка, которая ещё не пришла целиком. У USB и Wi-Fi своя.
struct Line {
    char text[600];                                        // самая длинная: data с 384 байтами, это 512 знаков
    size_t n = 0;
    void take(Stream& from, bool cable) {
        while (from.available()) {
            const char ch = char(from.read());
            if (ch != '\n' && ch != '\r') { if (n < sizeof text - 1) text[n++] = ch; continue; }
            text[n] = 0;
            if (n) from.print(run(text, cable) + "\r\n");   // одним куском, чтобы по сети ушёл один пакет
            n = 0;
        }
    }
};

void commandTask(void*) {
    static Line usb, net;
    radio::start();
    for (;; delay(1)) {
        usb.take(Serial, true);
        if (radio::look()) net.n = 0;
        if (radio::client) net.take(radio::client, false);
    }
}
}  // namespace

void setup() {
    Serial.begin(115200);
    // Сам драйвер берёт для частот до 500 кГц такт 1 МГц, и дробный делитель двигает фронты на целую микросекунду.
    // На это же полагается gen::squareBits: делим всегда 80 МГц.
    ledcSetClockSource(LEDC_USE_APB_CLK);
    pinMode(kPin, OUTPUT);
    digitalWrite(kPin, LOW);
    // Команды разбирает ядро 0: ядро 1 при частых импульсах целиком занято ими.
    xTaskCreatePinnedToCore(commandTask, "commands", 8192, nullptr, 1, nullptr, 0);
}

void loop() { vTaskDelete(nullptr); }
