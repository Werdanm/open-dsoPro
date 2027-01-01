// Управление с ПК через отладчик (SWD). Отладчик читает и пишет память на ходу, поэтому хватает
// «почтового ящика»: ПК кладёт команду, прибор выкладывает ответ кусками и ждёт, пока его заберут.
// Без отладчика ящик ничего не меняет. Вторая половина: tools/scope.py.
#pragma once
#include <cstdint>

namespace dso { class App; class Acquisition; struct TextItem; }

namespace remote {

enum class Cmd : uint32_t { None, Info, Shot, Record, Flash, Files, Get, Put, Curve, Delete, Reset, Calibrate };
// Info: arg 0 = прибор, 1 = плата. Get: arg = ключ файла. Put: arg = размер записи, которую пришлёт ПК.
// Files: строки «номер.png=размер» и «номер.png.crc=сумма», новые первыми, в конце free=килобайт. Delete: arg = ключ файла, в начале data его сумма
// из списка: под тем же номером мог появиться другой файл. В ответе deleted=1 или error=.
// Reset: то же, что Menu, System, Defaults. В ответе reset=1 или error=foreign: в секторе настроек чужое, стереть его можно только с прибора.
// Прошивка без этой команды отвечает пустым End.
// Calibrate: поправки вольт. arg 0 = только прочитать, 1 = закончить замер, 2 = записать шесть слов из data: ступени 0...4 и щуп, 0,1%,
// 3 = подстроить ноль, 8 + ступень = мерить на ней постоянное напряжение; без вопросов 5 с прибор возвращается к работе. В ответе
// всегда поправки v0...v4 и probe, цена кода без поправок u0...u4, деление щупа x10, zero= чем кончилась подстройка нуля, gain=
// на какой ступени меряем, -1 = нет; во время замера ещё seen= номер замера, mean_q8= среднее от нуля, коды × 256, min= и max=.
// Отказ добавляет error=: range, foreign (в секторе чужое, см. Zero adjust), flash.
enum class Kind : uint32_t { Text = 1, Samples = 4, Bytes, End, Need, Picture, Columns };   // 2 и 3 были у несжатых снимков
// Need: прибор просит байты [x, x + w). ПК кладёт их в data и обнуляет full.
// Picture: снимок. Каждый обмен с ПК по Wi-Fi ждёт сеть, поэтому куски отдаются только полными, а картинка
// сжата: куски подряд составляют один поток байт, границы кусков в нём ничего не значат. В потоке прямоугольники:
// x (2 байта, младший первым), y, w (2 байта), h, затем точки по строкам: сколько одинаковых подряд
// (1...255, 0 = все до конца прямоугольника) и цвет RGB565 (2 байта).
// Curve: то, из чего состоит экран, вместо его точек. Рисует ПК, поэтому захват не останавливается и ответ в десятки раз короче.
// Сначала Text от App::reportScreen и надписи, затем Columns: столбцы [x, x + w), y = 0 луч, 1 опорная кривая, в каждом
// наименьший и наибольший код АЦП × 16 (по 2 байта; первый больше второго = пусто). Меню и открытые картинки так не отдаются:
// тогда в ответе одна строка drawn=0, и нужен снимок.

// Порядок полей повторён в tools/scope.py и web/src/scope.ts. full лежит раньше данных: отладчик читает по возрастанию
// адресов, и если увидел full, остальное уже на месте.
struct Box {
    uint32_t magic[2];
    uint32_t ticks;                         // время прибора, такты / 4096
    uint32_t cmd, arg;                      // пишет ПК, cmd последним; прибор обнуляет cmd
    // Нажать кнопки на столько мс; keyMs последним, прибор обнуляет его, когда принял нажатие. Отсчёт идёт с того опроса, который нажатие
    // увидел, а следующее принимается, только когда увидено и отпускание: пока рисуется кадр, нажатие не теряется и два не сливаются.
    // Удержание дольше 200 мс новая команда сменяет сразу.
    uint32_t keyMask, keyMs;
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
    void add(const dso::TextItem& t);       // text=x,y,шрифт,цвет,надпись
    void clear() { n_ = 0; }
    uint32_t room() const { return sizeof buf_ - n_; }
    const char* data() const { return buf_; }
    uint32_t size() const { return n_; }
private:
    void raw(const char* s);
    void number(int64_t value, const char* end);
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
