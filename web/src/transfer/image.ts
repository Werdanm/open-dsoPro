// Копия внутренней flash процессора (256 КБ), когда прямое чтение через отладчик недоступно: на этом GD32 flash
// закрыта для отладчика, пока к ней не обратился внутренний мастер шины (ядро или DMA). Ядро не останавливаем —
// уводим его в вечный цикл в SRAM через NMI, а саму flash копирует в SRAM встроенный DMA, откуда отладчик её уже
// читает. Flash только читается: ни стирания, ни записи. Порт stock-backup/dump.py под класс Dap, без OpenOCD.
// Приём описан в Obermaier, Tatschner, «Shedding too much Light on a Microcontroller's Firmware Protection», WOOT 2017.
// Прибор должен быть ВКЛЮЧЁН и работать (виден стоковый экран), подключаться надо БЕЗ сброса.
import { type Dap, retry } from '../dap.ts';
import { crc32 } from '../flash.ts';

const kFlash = 0x0800_0000, kFlashSize = 256 * 1024;
const kRam = 0x2000_0000, kRamSize = 48 * 1024;
const kCpuid = 0xE000_ED00, kChip = 0xE004_2000;             // ядро (Cortex-M3, 0xC23) и тип чипа (GD32, 0x414)

// DMA1 (в GD32 — DMA0), регистры как у STM32F1. Канал 1: CTL=+0, CNT=+4, PADDR=+8 (откуда), MADDR=+12 (куда).
const kDma = 0x4002_0000, kRcuAhb = 0x4002_1014, kCh = kDma + 8;
const kM2M = 0x0000_7AC1;                                    // память→память, по 32 бита, инкремент обоих адресов, высший приоритет, пуск
const kAhbOn = 1 | 1 << 2;                                   // такт на DMA1 и на SRAM
const kChunk = 1024;                                         // слов за один проход DMA, 4 КБ

// Парковка ядра: вечный цикл в SRAM и поддельная таблица векторов, запуск через NMI.
const kLoop = 0x2000_0100, kVtable = 0x2000_0000, kBuf = 0x2000_4000;   // буфер DMA подальше от цикла и стека
const kVtor = 0xE000_ED08, kIcsr = 0xE000_ED04;              // смещение таблицы векторов; управление прерываниями ядра
const kThumbLoop = 0x0000_E7FE;                              // b .  — вечный цикл (Thumb)
const kInitSp = 0x2000_BFF0, kNmiPend = 0x8000_0000;         // начальный SP поддельной таблицы; бит NMIPENDSET
const kVectActive = 0x1FF, kNmi = 2;                         // поле VECTACTIVE в ICSR: номер исполняемого сейчас исключения; у NMI это 2

export type Copy = { data: Uint8Array<ArrayBuffer>; crc: number };

/** Увести работающее ядро в вечный цикл в SRAM через NMI, не останавливая его отладчиком, и убедиться, что оно туда вошло. */
async function park(dap: Dap) {
  await retry(() => dap.run(
    { write: kLoop, values: [kThumbLoop] },
    { write: kVtable, values: [kInitSp, kLoop | 1, kLoop | 1, kLoop | 1] },   // SP, векторы Reset, NMI и HardFault → цикл
    { write: kVtor, values: [kVtable] },                           // таблицу векторов — на нашу, в SRAM
    { write: kIcsr, values: [kNmiPend] },                          // запустить NMI
  ));
  // Задержка не доказывает парковку: ждём, пока ядро реально окажется в обработчике NMI. Иначе сток продолжал бы
  // исполняться и портить SRAM, а два одинаково неверных прохода сверка не поймала бы. При неудаче отменяем до DMA.
  for (const from = Date.now(); ((await dap.read(kIcsr, 1))[0] & kVectActive) !== kNmi;)
    if (Date.now() - from > 1000)
      throw new Error('Ядро не вошло в служебный цикл, копирование отменено. Включите прибор, дождитесь стокового экрана и повторите, не сбрасывая его');
}

/** Один кусок: count слов из src (flash) в kBuf (SRAM) через DMA, затем вернуть прочитанное из SRAM. */
async function block(dap: Dap, src: number, count: number): Promise<Uint32Array> {
  const [left] = await retry(() => dap.run(
    { write: kCh, values: [0] },             // выключить канал: иначе адрес и счётчик не примутся
    { write: kCh + 8, values: [src] },       // откуда: flash
    { write: kCh + 12, values: [kBuf] },     // куда: SRAM
    { write: kCh + 4, values: [count] },     // сколько слов
    { read: kCh + 4, count: 1 },
  ));
  if (left !== count) throw new Error('DMA не настраивается: проверьте провода к ESP32 и питание прибора');
  await dap.run({ write: kCh, values: [kM2M] });                   // пуск: в режиме память→память копирование идёт само
  for (const from = Date.now(); (await dap.read(kCh + 4, 1))[0] !== 0;)   // ждём, пока счётчик слов дойдёт до нуля
    if (Date.now() - from > 2000) throw new Error(`DMA завис на 0x${src.toString(16).padStart(8, '0')}`);
  await dap.run({ write: kCh, values: [0] }, { write: kDma + 4, values: [0xF] });   // выключить канал, сбросить флаги канала 1
  return retry(() => dap.read(kBuf, count));
}

/** Один проход всей flash: припарковать ядро, подать такт на DMA, скопировать flash кусками. */
async function onePass(dap: Dap, progress: (share: number) => void): Promise<Uint8Array<ArrayBuffer>> {
  await park(dap);
  const [ahb] = await dap.read(kRcuAhb, 1);
  await retry(() => dap.run({ write: kRcuAhb, values: [ahb | kAhbOn] }));
  const data = new Uint8Array(kFlashSize);
  for (let off = 0; off < kFlashSize; off += kChunk * 4) {
    progress(off / kFlashSize);
    const part = await block(dap, kFlash + off, Math.min(kChunk, (kFlashSize - off) / 4));
    data.set(new Uint8Array(part.buffer, part.byteOffset, part.length * 4), off);
  }
  return data;
}

/**
 * Снять копию внутренней flash приёмом из dump.py. Прибор работает, ядро не остановлено — его паркуем сами.
 * Читаем дважды и сверяем. После возврата ядро остаётся в парковочном цикле: прибор надо выключить и включить.
 */
export async function readVariant2(dap: Dap, progress: (share: number) => void): Promise<Copy> {
  const [cpu] = await dap.read(kCpuid, 1), [kind] = await dap.read(kChip, 1);   // до парковки: оба регистра читаются безвредно
  if ((cpu >>> 4 & 0xFFF) !== 0xC23 || (kind & 0xFFF) !== 0x414) throw new Error('Это не процессор FNIRSI DSO Pro');
  const data = await onePass(dap, s => progress(s / 2));
  const again = await onePass(dap, s => progress(0.5 + s / 2));
  if (data.some((v, i) => v !== again[i])) throw new Error('Два чтения не совпали, копия не сохранена. Попробуйте медленнее');
  progress(1);
  // В начале flash должна быть таблица векторов: начальный SP в RAM и выровнен по слову, reset-вектор во flash и с Thumb-битом
  // (на Cortex-M адрес перехода всегда нечётный). Иначе прочитаны нули или мусор — например, ядро не работало.
  const view = new DataView(data.buffer), stack = view.getUint32(0, true), entry = view.getUint32(4, true);
  if (stack < kRam || stack > kRam + kRamSize || (stack & 3) || entry < kFlash || entry >= kFlash + kFlashSize || !(entry & 1))
    throw new Error('В копии нет правильной таблицы векторов, похоже на мусор. Включите прибор, дождитесь стокового экрана и повторите, не сбрасывая его');
  return { data, crc: crc32(data) };
}
