// Подготовка к установке поверх стока. Пока только то, что ничего не стирает: подключиться под сбросом и снять копию SPI-флеш,
// внешней памяти прибора. В ней калибровка и ключ активации стока, без них на сток не вернуться.
import { type Dap, retry, TransferError } from './dap.ts';
import { isProtected, resetHalt, resetRun } from './flash.ts';

const kDhcsr = 0xE000_EDF0, kDcrsr = 0xE000_EDF4, kDcrdr = 0xE000_EDF8, kDemcr = 0xE000_EDFC;   // отладка ядра; номер регистра и его значение
const kHalted = 0x2_0000, kWasReset = 0x200_0000, kRegisterReady = 0x1_0000;   // биты DHCSR; второй снимается чтением
const kCpuid = 0xE000_ED00, kChip = 0xE004_2000, kUnique = 0x1FFF_F7E8;                         // ядро, вид чипа, номер чипа
const kRcc = 0x4002_1018, kPortA = 0x4001_0800, kPortC = 0x4001_1000, kSpi = 0x4001_3000;
const kSet = 0x10, kClear = 0x14;                             // регистры порта: ножку в 1, ножку в 0
const kSelect = 1 << 4;                                       // PC4, выбор микросхемы SPI-флеш, активен ноль
const kCode = 0x2000_0000, kBuffer = 0x2000_1000, kBlock = 0x8000;
const kLeastPower = 21;                                       // степень двойки: в приборе стоит 2 МБ, замена может быть больше
const kKeyAt = 0x19_0000, kKeyEnd = 0x19_1000;
// Программа для RAM, та же, что в tools/scope.py: r2 байт из SPI (r0) в память (r1), затем остановка.
//   loop: movs r3,#255; str r3,[r0,#12]; wait: ldr r3,[r0,#8]; lsls r3,#31; bpl wait
//         ldr r3,[r0,#12]; strb r3,[r1]; adds r1,#1; subs r2,#1; bne loop; bkpt
const kReader = [0x60C3_23FF, 0x07DB_6883, 0x68C3_D5FC, 0x3101_700B, 0xD1F5_3A01, 0xBF00_BE00];

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));

export type SpiCopy = { data: Uint8Array<ArrayBuffer>; chip: string | null };   // chip: номер чипа, null = не прочитался

/** Связь пропала, а линию сброса отпустить не удалось: выключать прибор бесполезно, его держит ESP32. */
export class StillHeld extends Error {}

/**
 * Сток отключает SWD, поэтому подключаемся, пока процессор держат в сбросе, и просим его остановиться до первой команды.
 * После этого работает только отладчик: прошивка прибора не выполняется.
 */
export async function haltUnderReset(dap: Dap) {
  // Прибор отвечает и без сброса: забыть его прошлые сбросы, чтобы увидеть новый. Молчит: ответ под сбросом сам докажет, что провод есть.
  const alive = await dap.connect().then(() => dap.read(kDhcsr, 1)).then(() => true, e => { if (!dap.isOpen) throw e; return false; });
  let error: Error | null = null;
  try {
    await dap.connectHeld();
    await retry(() => dap.run({ write: kDhcsr, values: [0xA05F_0001] }, { write: kDemcr, values: [0x0100_0001] }));
  } catch (e) { error = e as Error; }
  try { await dap.hold(false); } catch (e) {
    error ??= e as Error;
    if (!await dap.holdOffAgain()) throw new StillHeld(`${error.message}. ESP32 могла оставить прибор в сбросе: перезагрузите её и подключитесь снова`);
  }
  if (error instanceof TransferError) throw new Error(`${error.message}. Если в приборе сток, проверьте ещё NRST, на ESP32-C3 это GPIO5`);
  if (error) throw error;
  await sleep(50);
  const [state] = await dap.read(kDhcsr, 1);
  if (!(state & kHalted) || alive && !(state & kWasReset)) {   // стоять процессор мог и без сброса, после прошлой оборванной копии
    await retry(() => dap.run({ write: kDemcr, values: [0x0100_0000] }, { write: kDhcsr, values: [0xA05F_0000] }));
    throw new Error('Сброс не доходит до прибора: проверьте провод NRST, на ESP32-C3 это GPIO5');
  }
  await dap.connect();                                        // теперь можно быстрее
}

async function halted(dap: Dap, what: string) {
  for (const from = Date.now(); !((await dap.read(kDhcsr, 1))[0] & kHalted);) if (Date.now() - from > 5000) throw new Error(what);
}

async function setRegisters(dap: Dap, values: [number, number][]) {
  const ready = await dap.run(...values.flatMap(([n, v]) =>
    [{ write: kDcrdr, values: [v] }, { write: kDcrsr, values: [0x1_0000 | n] }, { read: kDhcsr, count: 1 }]));
  if (ready.some(v => !(v & kRegisterReady))) throw new Error('Процессор прибора не принял регистры');
}

/** Команда микросхеме SPI-флеш и size байт ответа. Можно повторять. */
async function ask(dap: Dap, command: number[], size: number): Promise<Uint8Array> {
  // Сбой мог прийтись на ответ о пуске: программа прошлой попытки тогда ещё читает.
  await dap.run({ write: kDhcsr, values: [0xA05F_0003] });
  await halted(dap, 'Процессор прибора не остановился');
  await dap.run({ write: kPortC + kSet, values: [kSelect] }, { write: kPortC + kClear, values: [kSelect] },
    ...command.flatMap(b => [{ write: kSpi + 12, values: [b] }, { read: kSpi + 12, count: 1 }]));   // байт уходит за 2 мкс, обращение дольше
  if (size) {
    await setRegisters(dap, [[0, kSpi], [1, kBuffer], [2, size], [15, kCode], [16, 0x0100_0000], [20, 1]]);   // 15 адрес запуска, 20 запрет прерываний
    await dap.run({ write: kDhcsr, values: [0xA05F_0001] });
    await halted(dap, 'SPI-флеш прибора не дочиталась');
  }
  await dap.run({ write: kPortC + kSet, values: [kSelect] });
  return new Uint8Array((await dap.read(kBuffer, Math.ceil(size / 4))).buffer).subarray(0, size);
}

/** Остановить для копии SPI-флеш. Если прибор отвечает и не защищён, это не сток: хватает программного сброса, NRST не нужен. */
export async function haltForCopy(dap: Dap) {
  const open = await dap.connect().then(() => isProtected(dap)).then(v => !v, e => { if (!dap.isOpen) throw e; return false; });
  if (open) await resetHalt(dap); else await haltUnderReset(dap);
}

/** Настроить SPI и разбудить микросхему. Возвращает функцию «команда и ответ» и степень двойки размера. */
async function openSpi(dap: Dap) {
  const [cpu] = await dap.read(kCpuid, 1), [kind] = await dap.read(kChip, 1);
  if ((cpu >>> 4 & 0xFFF) !== 0xC23 || (kind & 0xFFF) !== 0x414) throw new Error('Это не процессор FNIRSI DSO Pro');
  await retry(() => dap.run(
    { write: kRcc, values: [1 | 1 << 2 | 1 << 4 | 1 << 12] },  // питание AFIO, портов A и C, SPI1
    { write: kPortC + kSet, values: [kSelect] }, { write: kPortC, values: [0x4443_4444] },
    { write: kPortA, values: [0xB4B4_4444] },                 // PA5 SCK, PA6 MISO, PA7 MOSI
    { write: kSpi, values: [0x344] },                         // ведущий, 4 МГц
    { write: kCode, values: kReader }));
  const get = (command: number[], size: number) => retry(() => ask(dap, command, size));
  await get([0xAB], 0);                                       // разбудить, если спит
  const name = await get([0x9F], 3), [maker, , power] = name;
  if (maker === 0 || maker === 0xFF || name.every(v => v === maker)) throw new Error('SPI-флеш прибора не отвечает');
  // Размер берётся отсюда. Ошибка в нём дала бы короткую копию без ключа, похожую на настоящую.
  if (String(await get([0x9F], 3)) !== String(name) || power < kLeastPower || power > 24) throw new Error('SPI-флеш прибора назвала неверный размер');
  if ((await get([0x05], 1))[0] & 1) throw new Error('SPI-флеш прибора занята записью. Повторите');
  return { get, power };
}

/** Тот ли это прибор, с которого снята копия: ключ активации у каждого свой. Прибор уже остановлен haltUnderReset. */
export async function sameDevice(dap: Dap, copy: Uint8Array): Promise<boolean> {
  const { get } = await openSpi(dap);
  const key = await get([3, kKeyAt >> 16, kKeyAt >> 8 & 255, kKeyAt & 255], kKeyEnd - kKeyAt);
  return key.every((v, i) => v === copy[kKeyAt + i]);
}

/** Копия SPI-флеш. Прибор уже остановлен haltForCopy. Во flash ничего не пишет, но содержимое RAM прибора теряется. */
export async function copySpi(dap: Dap, progress: (share: number) => void): Promise<SpiCopy> {
  const { get, power } = await openSpi(dap);
  const data = new Uint8Array(1 << power);
  for (const pass of [0, 1]) for (let at = 0; at < data.length; at += kBlock) {
    progress((pass + at / data.length) / 2);
    const part = await get([3, at >> 16, at >> 8 & 255, at & 255], Math.min(kBlock, data.length - at));
    if (!pass) data.set(part, at);
    else if (part.some((v, i) => v !== data[at + i])) throw new Error('Два чтения не совпали, копия не сохранена. Проверьте провода и повторите');
  }
  progress(1);
  const chip = await dap.read(kUnique, 3).then(w => [...new Uint8Array(w.buffer)].map(v => v.toString(16).padStart(2, '0')).join(''), e => {
    if (!dap.isOpen) throw e;
    return null;
  });
  return { data, chip };
}

/** Нет ключа активации: с такой копией на сток не вернуться. Верен ли ключ, отсюда не узнать. */
export const keyEmpty = (d: Uint8Array) => d.subarray(kKeyAt, kKeyEnd).every(v => v === 0xFF);

/**
 * Запустить прошивку прибора снова. false: она защищена и после отладчика сама не пойдёт, прибор надо выключить и включить.
 * Ошибка ещё не значит, что не пошла: незащищённый сток запускается и сразу отключает SWD.
 */
export async function letRun(dap: Dap): Promise<boolean> {
  if (await isProtected(dap)) return false;
  await resetRun(dap);
  return true;
}

// Куда пишет наша прошивка (src/core/hal.hpp): файлы, настройки, калибровка. Только это и может отличаться от копии по нашей вине.
// Ключ активации (0x190000...0x192FFF) сюда не входит и не пишется никогда.
const kSector = 4096, kKeyLast = 0x19_3000;
const kOurs: [number, number][] = [[0, 0x12_C000], [0x13_6000, 0x13_7000], [0x13_B000, 0x13_C000]];

type Ask = (command: number[], size: number) => Promise<Uint8Array>;
const at3 = (a: number) => [a >> 16, a >> 8 & 255, a & 255];

/** Команда микросхеме SPI-флеш без ответа: байты порциями, выбор микросхемы держится между обменами. Не повторять по частям. */
async function send(dap: Dap, bytes: ArrayLike<number>) {
  await dap.run({ write: kPortC + kClear, values: [kSelect] });
  for (let i = 0; i < bytes.length; i += 60)
    await dap.run(...Array.from(bytes).slice(i, i + 60).flatMap(b => [{ write: kSpi + 12, values: [b] }, { read: kSpi + 12, count: 1 }]));
  await dap.run({ write: kPortC + kSet, values: [kSelect] });
}

async function idleSpi(get: Ask) {
  for (const from = Date.now(); (await get([0x05], 1))[0] & 1;) if (Date.now() - from > 3000) throw new Error('SPI-флеш прибора не закончила запись');
}

/**
 * Команда, меняющая флеш: разрешить запись, отдать и дождаться конца. Повтор после сбоя безвреден: стирание и запись тех же данных
 * дают то же самое. Оборванная команда кончается, когда отпускают выбор микросхемы.
 */
async function change(dap: Dap, get: Ask, bytes: number[]) {
  await retry(async () => {
    await dap.run({ write: kPortC + kSet, values: [kSelect] });
    await idleSpi(get);
    await send(dap, [0x06]);
    await send(dap, bytes);
    await idleSpi(get);
  });
}

/** Стереть сектор, записать и сверить. Не сошлось: ещё раз с начала. */
async function writeSector(dap: Dap, get: Ask, at: number, data: Uint8Array) {
  if (!kOurs.some(([from, to]) => at >= from && at + kSector <= to)) throw new Error('Сюда писать нельзя');
  for (let left = 2; left >= 0; left--) {
    await change(dap, get, [0x20, ...at3(at)]);
    for (let p = 0; p < kSector; p += 256) {
      const page = data.subarray(p, p + 256);
      if (page.some(v => v !== 0xFF)) await change(dap, get, [0x02, ...at3(at + p), ...page]);
    }
    if ((await retry(() => get([3, ...at3(at)], kSector))).every((v, i) => v === data[i])) return;
  }
  throw new Error(`SPI-флеш: записалось не то по адресу 0x${at.toString(16)}`);
}

/**
 * Вернуть SPI-флеш к копии там, где пишет наша прошивка: переписываются только отличающиеся секторы. Прибор уже остановлен haltForCopy.
 * Копия должна быть с этого прибора: сверяется ключ. Возвращает, сколько секторов переписано.
 */
export async function restoreSpi(dap: Dap, copy: Uint8Array, progress: (share: number) => void): Promise<number> {
  const { get, power } = await openSpi(dap);
  if (copy.length !== 1 << power) throw new Error(`Нужна полная копия SPI-флеш, ${(1 << power) / 1024 / 1024} МБ`);
  if (keyEmpty(copy)) throw new Error('В этой копии нет ключа активации: это не копия SPI-флеш стока');
  const key = await get([3, ...at3(kKeyAt)], kKeyLast - kKeyAt);
  if (key.some((v, i) => v !== copy[kKeyAt + i])) throw new Error('Ключ в приборе не тот, что в копии: копия с другого прибора. Ничего не записано');

  const differ: number[] = [], total = kOurs.reduce((n, [from, to]) => n + to - from, 0);
  let done = 0;
  for (const [from, to] of kOurs) for (let at = from; at < to; at += kBlock) {
    const part = await get([3, ...at3(at)], Math.min(kBlock, to - at));
    for (let s = 0; s < part.length; s += kSector) if (part.subarray(s, s + kSector).some((v, i) => v !== copy[at + s + i])) differ.push(at + s);
    done += part.length;
    progress(done / total / 2);
  }
  for (const [n, at] of differ.entries()) {
    await writeSector(dap, get, at, copy.subarray(at, at + kSector));
    progress(0.5 + (n + 1) / differ.length / 2);
  }
  progress(1);
  return differ.length;
}
