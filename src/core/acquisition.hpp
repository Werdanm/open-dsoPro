// Захват: предзапись, поиск триггера, добор хвоста, проверка целостности.
//
// Raw     быстрые развёртки: DMA один раз заполняет кольцо, затем оно просматривается.
// Raw+live  DMA пишет в то же кольцо без остановки, процессор ищет следом. Упаковки нет:
//         запись и так лежит в кольце, после триггера его надо только вовремя остановить.
// другие  DMA без остановки пишет в маленькое кольцо, процессор идёт следом: ищет триггер
//         и складывает точки в плотное хранилище. Ни один отсчёт не пропускается.
//
// Предзапись (pretrigger) держит точку триггера на одном и том же месте памяти: столько-то процентов записи до неё,
// остальное после. Окно pre + post должно быть в записи всегда, остальная глубина делится, насколько позволяет окно.
// Если событие пришло раньше, чем накопилась предзапись:
//   Single  держит его и дописывает запись до полной глубины. Если за это время встретится событие ближе к месту
//           предзаписи, точка триггера встаёт на него, но первое остаётся в записи: терять его нельзя;
//   Normal  держит его в запасе и ждёт следующего, пока запасное не начнёт затираться. Тогда берёт его, если оно редкое,
//           и бросает, если триггер срабатывал только что: сигнал повторяется, следующее событие встанет на место;
//   Auto    ждёт следующего до обычного срока показа без триггера. Если удержание не даст ему успеть, берёт раннее.
// Кусками с остановкой (20 млн/с) редкое событие почти никогда не попадает на место само: кусок длится 0,4 мс, и три четверти
// его заняты записью вокруг события. Поэтому промежутки между срабатываниями запоминаются, и следующий кусок начинается так,
// чтобы ожидаемое событие пришло на место. Не пришло: значит, сигнал не периодический, ищем как обычно.
// Удержание отсчитывается от прошлого события, а пока рисовался экран, события никто не видел. Поэтому поиск без пауз
// первое событие после запуска только запоминает, если тишины перед ним было меньше удержания: оно могло прийти
// посреди пачки. Удержание от него и приводит к началу следующей. Single берёт первое событие всегда.
// Normal держит это событие в запасе: если оно одно, его и покажет.
// Auto обязан показывать сигнал всегда: если поиск отстал от DMA, эту запись он снимает куском с остановкой,
// а с упаковкой, где куском не снять, дописывает её без поиска и показывает без триггера.
#pragma once
#include <algorithm>
#include <cstdint>

#include "core/record.hpp"
#include "core/trigger.hpp"

namespace dso {

enum class TrigMode : uint8_t { Auto, Normal, Single };

struct CaptureConfig {
    uint32_t period = 120;        // тактов CPU на выборку АЦП
    Store store = Store::Raw;
    uint32_t decim = 1;           // выборок на точку: Peak и HD сворачивают их, Packed берёт одну
    uint32_t ring = hal::kRingSize;   // размер кольца для Raw
    bool live = false;            // Raw без пауз на поиск
    uint32_t pre = 1000;          // точек до триггера
    uint32_t post = 1000;         // и после
    int pretrigger = -1;          // процентов записи до триггера; -1: где нашёлся, там и остался
    TrigMode mode = TrigMode::Auto;
    uint32_t holdoffCycles = 0;   // минимум от прошлого триггера до следующего
    bool roll = false;            // без триггера, бесконечная лента
    TriggerConfig trigger;        // длительность в выборках АЦП
    uint8_t relaxed = 0;          // Normal: гистерезис, к которому вернуться, если событий долго нет. 0 = не менять
};

class Acquisition {
public:
    enum class State : uint8_t { Idle, Search, Tail, Done, Roll };
    struct Stats {
        uint32_t records = 0;
        uint32_t scanGaps = 0;    // процессор не успел за потоком, часть выборок не просмотрена
        uint32_t lateStops = 0;   // то же после триггера: захват повторён
        uint32_t lostRecords = 0; // записи с потерями DMA
    };

    // Сколько тактов на выборку стоят поиск и упаковка. Измеряется при старте.
    void setScanCost(uint32_t cycles) { scanCost_ = cycles; }

    void start(const CaptureConfig& c);
    // Цена поиска и упаковки одной выборки, такты × 10, при работающем DMA.
    uint32_t benchmark(Store store, uint32_t period);
    uint32_t benchmarkSearch(uint32_t period);   // то же, но один поиск
    void stop();
    State poll();
    bool finishNow();             // событие уже есть, но запись не дописана: закончить сейчас. false: события нет
    State state() const { return state_; }
    // Захват без пауз в большом кольце: можно ли отвлечься на столько тактов и не опоздать с остановкой DMA.
    bool canSpare(uint32_t cycles) const;
    // То же при спокойном поиске, по одним настройкам. false: хвост после триггера так короток, что отвлечься не выйдет никогда.
    bool everSpares(uint32_t cycles) const { return cfg_.live && 2 * (cycles / cfg_.period + 1) + 640 <= deepPost_; }
    const Record& record() const { return rec_; }
    // Точек в полной записи. Известно до запуска: экран показывает их, не прерывая уже начатый поиск.
    static uint32_t depth(const CaptureConfig& c);
    const Stats& stats() const { return stats_; }
    uint64_t lastPulse() const { return scanner_.lastPulse(); }   // выборок АЦП

    // Какую долю времени прибор действительно ищет событие. Остальное уходит на просмотр
    // уже снятого куска и на экран, и событие в этот момент будет пропущено.
    // -1: пока не известно. 100: поток с последнего запуска не прерывался ни разу.
    void resetWatch() { watchFresh_ = true; }
    int watchPercent() const;
    Record rollView() const { return stored(cfg_.pre + cfg_.post); }   // последние точки ленты
    Record rollStop();            // остановить ленту и отдать всё, что накоплено

    static constexpr uint32_t kWarmup = 8;      // конвейер АЦП: первые отсчёты старые
    // Raw без пауз: DMA пишет, пока процессор дойдёт до остановки, и затирает начало кольца. На 15 млн/с это 68 мкс.
    static constexpr uint32_t kStopSlack = 1024;
    static uint32_t searchDepth(const CaptureConfig& c);

private:
    void restartHardware();
    void learnInterval(uint64_t interval);
    uint64_t aim() const;
    void resync(uint64_t at);
    void pollBurst();
    void pollStream();
    bool scanRange(uint64_t from, uint64_t to);
    bool stream() const { return cfg_.store != Store::Raw || cfg_.live; }
    Record ringRecord(uint64_t written) const;
    void finishStream(bool triggered);
    void append(const uint16_t* p, uint32_t n);
    void hit();
    Record stored(uint32_t most) const;
    void finish(bool triggered, Record r, uint64_t origin);
    bool waited(uint32_t us) const;
    bool timedOut() const { return cfg_.mode == TrigMode::Auto && waited(40'000); }
    void splitDepth();
    bool look(uint64_t from, uint64_t to);
    uint64_t spareEnd() const;
    bool spareIntact() const { return spare_ && pos_ >= trigAt_ + uint64_t(cfg_.post) * cfg_.decim && pos_ <= spareEnd(); }
    bool repeating() const;
    bool takeEarly() const;
    bool settleSingle();
    uint64_t tailEnd() const { return stretchTo_ ? stretchTo_ : trigAt_ + uint64_t(deepPost_) * cfg_.decim; }
    bool leaveLive();
    void relax();
    // Поиск отстал не раз из-за частых фронтов, и обычный срок показа уже вышел.
    bool gaveUp() const { return cfg_.mode == TrigMode::Auto && breaks_ >= 3 && waited(40'000); }
    bool chained() const { return cfg_.holdoffCycles && stream() && !cfg_.roll && cfg_.mode != TrigMode::Single; }
    bool skipForHoldoff();
    uint64_t holdoffSamples() const { return std::max<uint64_t>(1, cfg_.holdoffCycles / cfg_.period); }
    uint64_t autoDeadline() const { return waitFrom_ + uint64_t(deepPre_ + deepPost_) * cfg_.period * cfg_.decim + 40'000ull * hal::kCyclesPerUs; }

    CaptureConfig cfg_;
    Scanner scanner_;
    State state_ = State::Idle;
    uint32_t ringSize_ = hal::kRingSize;
    uint32_t scanCost_ = 18;
    uint64_t armedAt_ = 0, waitFrom_ = 0, hwStart_ = 0, lastTrigTime_ = 0;
    bool haveLastTrig_ = false;
    uint64_t every_ = 0;          // через сколько тактов события повторяются; 0: неизвестно или незачем знать
    uint64_t resumeAt_ = 0;       // кусок начнётся тогда, чтобы событие попало на место; 0: уже идёт
    bool aimed_ = false;          // этот кусок начат ради ожидаемого события
    uint64_t pos_ = 0;            // следующая необработанная выборка
    bool blind_ = false;          // поиск отстал: данные принимаем, но не просматриваем
    uint32_t pace_ = 0;           // сколько выборок приходит, пока разбирается целый кусок; 0: ещё не известно
    uint32_t breaks_ = 0;         // разрывов потока из-за частых фронтов с начала ожидания
    uint32_t edgesFrom_ = 0;      // разобрано фронтов, пока поиск ещё успевал
    uint32_t retries_ = 0;        // повторных кусков подряд
    uint64_t base_ = 0;           // выборка, с которой начата нулевая точка хранилища
    uint64_t minTrig_ = 0, trigAt_ = 0;
    uint32_t deepPre_ = 0, deepPost_ = 0;   // точек записи до триггера и после, вместе с окном
    uint64_t fullAt_ = 0;         // с этой выборки предзапись накоплена целиком
    uint64_t seenFrom_ = 0, preAt_ = 0;   // откуда поток просмотрен и с какой выборки хватает предзаписи на экран
    bool settled_ = true;         // удержание уже отсчитано от события, а не от случайного места
    bool skipped_ = false;        // с начала ожидания пропущено событие ради удержания
    bool missed_ = false;         // Auto не дождался замены и показал кадр без триггера: следующее раннее берём сразу
    bool spare_ = false;          // trigAt_ пришёл слишком рано: годится, если не будет лучшего
    int32_t trigFracQ16_ = 0;     // поправка к trigAt_, от -1 до 0
    uint64_t firstAt_ = 0;        // Single: первое событие, пришедшее раньше полной предзаписи,
    int32_t firstFracQ16_ = 0;    // его поправка
    uint64_t stretchTo_ = 0;      // и докуда тогда писать; 0: обычный хвост после триггера
    uint64_t points_ = 0;         // точек записано с base_
    uint32_t head_ = 0;           // место следующей точки
    uint32_t cellN_ = 0, cellSum_ = 0;
    uint8_t cellLo_ = 255, cellHi_ = 0;
    Record rec_;
    Stats stats_;
    bool watchFresh_ = true;
    uint32_t watchBreaks_ = 0;    // перерывов в потоке
    uint64_t watchFrom_ = 0, watched_ = 0;
};

}  // namespace dso
