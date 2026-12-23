// Экран в PNG и обратно. Кадровой памяти у прибора нет, поэтому интерфейс перерисовывается много раз,
// и каждый раз из потока пикселей забирается полоса в несколько строк.
#pragma once
#include <cstdint>

#include "core/files.hpp"

namespace dso {

// draw(ctx, y0, y1) рисует всё, что попадает в строки [y0, y1), фон уже залит цветом background.
// scratch: рабочая память, не меньше kScreenshotMemory; чем больше, тем быстрее.
constexpr uint32_t kScreenshotMemory = 512 + 2 * 321;
void saveScreen(FileWriter& out, uint8_t* scratch, uint32_t bytes, uint16_t background,
                void (*draw)(void* ctx, int y0, int y1), void* ctx);
bool showPicture(FileReader& in);           // свой PNG на весь экран

}  // namespace dso
