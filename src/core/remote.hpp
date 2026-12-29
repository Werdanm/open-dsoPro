// Управление с ПК через отладчик (SWD). Отладчик читает и пишет память на ходу, поэтому хватает
// «почтового ящика»: ПК кладёт команду, прибор выкладывает ответ кусками и ждёт, пока его заберут.
// Без отладчика ящик ничего не меняет. Вторая половина: tools/scope.py.
#pragma once
#include <cstdint>

namespace dso { class App; class Acquisition; }

namespace remote {

enum class Cmd : uint32_t { None, Info, Shot, Record, Flash, Files, Get, Put };
// Info: arg 0 = прибор, 1 = плата. Get: arg = ключ файла. Put: arg = размер записи, которую пришлёт ПК.
enum class Kind : uint32_t { Text = 1, Samples = 4, Bytes, End, Need, Picture };   // 2 и 3 были у несжатых снимков
// Need: прибор просит байты [x, x + w). ПК кладёт их в data и обнуляет full.
// Picture: снимок. Каждый обмен с ПК по Wi-Fi ждёт сеть, поэтому куски отдаются только полными, а картинка
// сжата: куски подряд составляют один поток байт, границы кусков в нём ничего не значат. В потоке прямоугольники:
// x (2 байта, младший первым), y, w (2 байта), h, затем точки по строкам: сколько одинаковых подряд
// (1...255, 0 = все до конца прямоугольника) и цвет RGB565 (2 байта).

// Порядок полей повторён в tools/scope.py и web/src/scope.ts. full лежит раньше данных: отладчик читает по возрастанию
// адресов, и если увидел full, остальное уже на месте.
struct Box {
    uint32_t magic[2];
    uint32_t ticks;                         // время прибора, такты / 4096
    uint32_t cmd, arg;                      // пишет ПК, cmd последним; прибор обнуляет cmd
    uint32_t keyMask, keyMs;                // нажать кнопки на столько мс; keyMs последним
    uint32_t stage;                         // до какого шага дошёл запуск, board::Stage
    uint32_t full;                          // 1 = кусок готов, 2 = готов и последний; ПК обнуляет
    uint32_t kind, x, y, w, h, bytes;
    uint8_t data[640];
};

// Сбой процессора: прошивка кладёт это в начало data и останавливается. Читает scope.py crash.
struct Crash {
    static constexpr uint32_t kMagic = 0x48535243;                  // «CRSH»
    uint32_t magic, number, cfsr, hfsr, mmfar, bfar, sp;            // number: номер исключения
    uint32_t r0, r1, r2, r3, r12, lr, pc, xpsr;                     // кадр, который сохранил процессор
    uint32_t calls[16];                                             // похожее на адреса возврата, от ближнего
};
static_assert(sizeof(Crash) <= sizeof(Box::data));

// Строки вида «имя=число». Не помещается: молча обрезается.
class Text {
public:
    void add(const char* name, int64_t value);
    void add(const char* name, const char* value);
    const char* data() const { return buf_; }
    uint32_t size() const { return n_; }
private:
    void raw(const char* s);
    char buf_[sizeof(Box::data)];
    uint32_t n_ = 0;
};

// Вызывать из главного цикла. board дописывает сведения о плате.
void service(dso::App& app, void (*board)(Text&));
void pollKeys();                            // только кнопки: для циклов, где прибор целиком недоступен
uint16_t keys();                            // нажатые с ПК, складываются с настоящими

extern dso::Acquisition* feed;              // этот захват идёт и во время передачи, его надо обслуживать
extern bool mirroring;                      // идёт снимок: всё нарисованное отдаётся и на ПК
void sendPixels(int x, int y, int w, int h, const uint16_t* px);
void sendFill(int x, int y, int w, int h, uint16_t color);
void finish();                              // последний кусок ответа

}  // namespace remote
