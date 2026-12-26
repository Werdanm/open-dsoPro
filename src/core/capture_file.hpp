// Запись целиком в файл .gz и обратно, без потерь. Формат описан в docs/raw-format.md.
#pragma once
#include <cstdint>

#include "core/files.hpp"
#include "core/record.hpp"

namespace dso {

struct CaptureInfo {                        // запись и всё, что нужно, чтобы показать её так же
    Record rec;
    int32_t uvPerCode = 0;                  // цена кода АЦП на щупе, с учётом калибровки
    int ground = 128, gain = 0;             // код нуля вольт и аппаратная ступень
    int tb = 0, range = 0;                  // номер для timebaseNs() и номер в kRanges
    bool x10 = false, ac = false;
    int groundPx = 0, trigX = 0;
    int32_t levelUv = 0;
    uint8_t type = 0, cond = 0;             // триггер, для справки
    uint32_t widthNs = 0;
};

void saveCapture(FileWriter& out, const CaptureInfo& c, uint32_t number);
// spoiled: память захвата уже перезаписана, прежней записи там нет.
bool loadCapture(FileReader& in, CaptureInfo& c, bool& spoiled);

}  // namespace dso
