// Обновление open-dsoPro со страницы: внутренняя flash процессора пишется прямо через отладчик, без помощи прошивки.
// Поэтому прерванное обновление можно просто повторить, даже если прибор уже не запускается.
// Здесь же установка поверх стока: снятие защиты от чтения стирает сток. Копию SPI-флеш снимает stock.ts, до или после.
import { type Dap, TransferError, retry } from './dap.ts';

const kFlash = 0x0800_0000, kFlashSize = 256 * 1024, kPage = 2048;
const kRam = 0x2000_0000, kRamSize = 48 * 1024;                                      // столько у GD32F103RC из прибора
const kKeyr = 0x4002_2004, kSr = 0x4002_200C, kCr = 0x4002_2010, kObr = 0x4002_201C, kWrpr = 0x4002_2020;   // контроллер flash, FMC
const kProgram = 1, kErase = 2, kMassErase = 4, kStart = 0x40, kLock = 0x80;                           // биты CR
const kBusy = 1, kFailed = 0x14, kClear = 0x34;                                       // биты SR: занят; запись не удалась, страница защищена
const kDhcsr = 0xE000_EDF0, kDemcr = 0xE000_EDFC, kAircr = 0xE000_ED0C, kCpuid = 0xE000_ED00;
const kHalted = 0x2_0000, kWasReset = 0x200_0000;                                     // биты DHCSR; второй снимается чтением
const kSizes = 0x1FFF_F7E0;                                                           // сколько у чипа flash и RAM, КБ
const kBlank = 0xFFFF_FFFF;
// Option bytes, служебные байты настроек чипа: в первом из них защита от чтения.
const kObKeyr = 0x4002_2008, kOptions = 0x1FFF_F800, kChip = 0xE004_2000;
const kOptionProgram = 0x10, kOptionErase = 0x20, kOptionOpen = 0x200;                 // биты CR
const kNoProtection = 0xFFFF_5AA5;                                                    // 0xA5 снимает защиту

const tag = (s: string) => [0, 4].map(at => [...s.slice(at, at + 4)].reduceRight((v, c) => v << 8 | c.charCodeAt(0), 0) >>> 0);
const kInfo = tag('dopoimg1');                                                        // ImageInfo в src/target/startup.cpp
const kMark = tag('dopoupd1'), kMarkAt = 0x130;                                       // «здесь шло наше обновление», пока нет прошивки
const kBox = [0x4F73_6444, 0x3178_6F42];                                              // ящик есть и в прошивках без ImageInfo

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));

export type Build = { version: string; id: string };         // id: контрольная сумма, у двух сборок одной версии она разная
export type Image = Build & { data: Uint8Array };
/** Что в приборе сейчас. Чужое сюда не попадает: inspect на нём бросает ошибку. */
export type State = 'ours' | 'interrupted' | 'empty';

export function crc32(d: Uint8Array): number {
  let c = ~0;
  for (const b of d) { c ^= b; for (let i = 0; i < 8; i++) c = c >>> 1 ^ (c & 1 ? 0xEDB8_8320 : 0); }
  return ~c >>> 0;
}
const words = (d: Uint8Array) => { const v = new DataView(d.buffer, d.byteOffset, d.length); return Uint32Array.from({ length: d.length >> 2 }, (_, i) => v.getUint32(i * 4, true)); };
const find = (w: Uint32Array, pair: number[]) => w.findIndex((v, i) => v === pair[0] && w[i + 1] === pair[1]);
const noVectors = (w: Uint32Array) => w[0] === kBlank && w[1] === kBlank;

/** Паспорт в начале прошивки: где она кончается, версия и контрольная сумма. */
function passport(start: Uint32Array): { size: number; version: string; crc: number; crcAt: number } | null {
  const at = find(start.subarray(0, 256), kInfo);
  if (at < 0) return null;
  const text = new Uint8Array(start.slice(at + 3, at + 5).buffer);
  return { size: start[at + 2] - kFlash, version: String.fromCharCode(...text).split('\0')[0], crc: start[at + 5], crcAt: (at + 5) * 4 };
}

/** Сумма всей прошивки, как её считает tools/image_crc.py: на месте самой суммы стоят FF. */
export function imageCrc(d: Uint8Array, crcAt: number): number {
  const copy = Uint8Array.from(d);                           // не slice: у Buffer из Node он не копирует
  copy.fill(0xFF, crcAt, crcAt + 4);
  return crc32(copy);
}
const id = (crc: number) => crc.toString(16).padStart(8, '0');

/** Проверить файл firmware.bin до того, как трогать прибор. */
export function parseImage(d: Uint8Array): Image {
  if (d.length < kPage || d.length > kFlashSize || d.length % 4) throw new Error('Это не прошивка open-dsoPro: нужен файл firmware.bin');
  const w = words(d), info = passport(w), [stack, start] = w;
  if (!info || stack <= kRam || stack > kRam + kRamSize || !(start & 1) || start < kFlash || start >= kFlash + d.length)
    throw new Error('Это не прошивка open-dsoPro или она старше 0.3: нужен файл firmware.bin');
  if (info.size !== d.length) throw new Error(`Файл прошивки не целый: ${d.length} байт вместо ${info.size}`);
  const crc = imageCrc(d, info.crcAt);
  if (crc !== info.crc) throw new Error('Файл прошивки испорчен: контрольная сумма не сошлась');
  return { data: d, version: info.version, id: id(crc) };
}

/** Прошлое обновление прервали: запускать в приборе нечего. */
export async function interrupted(dap: Dap) { return noVectors(await dap.read(kFlash, 2)); }

/** Что прошито сейчас. Прибор при этом работает. null: версию узнать нельзя, прошивка старше 0.3. go: продолжать ли чтение. */
export async function installed(dap: Dap, go = () => true): Promise<Build & { whole: boolean } | null> {
  const info = passport(await dap.read(kFlash, 256));
  if (!info || info.size < kPage || info.size > kFlashSize) return null;
  const all = new Uint32Array(info.size / 4);
  for (let at = 0; at < all.length; at += 1000) {
    if (!go()) throw new Error('Чтение версии прервано');
    all.set(await dap.read(kFlash + at * 4, Math.min(1000, all.length - at)), at);
  }
  const crc = imageCrc(new Uint8Array(all.buffer), info.crcAt);
  return { version: info.version, id: id(crc), whole: info.crc === crc || info.crc === kBlank };   // без суммы шьёт scope.py из firmware.elf
}

/** Внутренняя flash защищена от чтения. Так приходит сток. */
export async function isProtected(dap: Dap) { return ((await dap.read(kObr, 1))[0] & 2) !== 0; }

/** Можно ли сюда писать. Смотрим только во flash: в RAM мог остаться ящик от прошивки, которой там уже нет. Ничего не меняет. */
export async function inspect(dap: Dap): Promise<State> {
  const [cpu] = await dap.read(kCpuid, 1), foreign = 'Это не процессор FNIRSI DSO Pro, прошивать нельзя';
  if ((cpu >>> 4 & 0xFFF) !== 0xC23) throw new Error(foreign);
  // До чтения kSizes: на защищённом чипе оно кончается ошибкой, и вместо причины был бы сбой связи.
  if (await isProtected(dap)) throw new Error('Flash защищена от чтения: в приборе сток. Первую прошивку ставят ниже, «Поставить поверх стока»');
  const [sizes] = await dap.read(kSizes, 1);
  if ((sizes & 0xFFFF) !== kFlashSize / 1024) throw new Error(foreign);
  if ((await dap.read(kWrpr, 1))[0] !== kBlank) throw new Error('Часть flash защищена от записи: обновление остановилось бы посередине. Прибор не тронут');
  const head = await dap.read(kFlash, 256), empty = noVectors(head);
  if (passport(head)) return empty ? 'interrupted' : 'ours';
  if (empty && head[kMarkAt / 4] === kMark[0] && head[kMarkAt / 4 + 1] === kMark[1]) return 'interrupted';
  const all = await dap.read(kFlash, kFlashSize / 4);
  if (find(all, kBox) >= 0) return empty ? 'interrupted' : 'ours';
  if (all.every(v => v === kBlank)) return 'empty';
  throw new Error('В приборе не open-dsoPro. Первую прошивку ставят ниже, «Поставить поверх стока»');
}

/** Сбросить процессор и убедиться, что сброс был: сам он может оборвать обмен, но обмен мог оборваться и до него. */
async function reset(dap: Dap) {
  for (let tries = 0; tries < 3; tries++) {
    await dap.read(kDhcsr, 1);                               // забыть прошлые сбросы
    await dap.run({ write: kAircr, values: [0x05FA_0004] }).catch(e => { if (!(e instanceof TransferError)) throw e; });
    await sleep(50);
    if ((await dap.read(kDhcsr, 1))[0] & kWasReset) return;
  }
  throw new Error('процессор прибора не сбросился');
}

/** Остановить до первой команды: всё выключено, прошивка flash не читает. */
export async function resetHalt(dap: Dap) {
  await retry(() => dap.run({ write: kDhcsr, values: [0xA05F_0003] }, { write: kDemcr, values: [0x0100_0001] }));
  await reset(dap);
  for (let i = 0; !((await dap.read(kDhcsr, 1))[0] & kHalted); i++) {
    if (i === 20) throw new Error('процессор прибора не остановился');
    await sleep(20);
  }
}

export async function resetRun(dap: Dap) {
  await retry(() => dap.run({ write: kDemcr, values: [0x0100_0000] }));
  await reset(dap);
  await retry(() => dap.run({ write: kDhcsr, values: [0xA05F_0000] }));
  if ((await dap.read(kDhcsr, 1))[0] & kHalted) throw new Error('процессор прибора остался остановленным');
}

class BadPage extends Error {}

async function idle(dap: Dap, limit = 3000) {
  for (const from = Date.now(); ;) {
    const [sr] = await dap.read(kSr, 1);
    if (!(sr & kBusy)) {
      if (sr & kFailed) throw new BadPage(`контроллер flash сообщил об ошибке, SR = ${sr.toString(16)}`);
      return;
    }
    if (Date.now() - from > limit) throw new BadPage('стирание не закончилось');   // обычно 50 мс, по описанию чипа до 500
  }
}

async function unlock(dap: Dap) {
  if (!((await dap.read(kCr, 1))[0] & kLock)) return;
  await dap.run({ write: kKeyr, values: [0x4567_0123] }, { write: kKeyr, values: [0xCDEF_89AB] });
  if ((await dap.read(kCr, 1))[0] & kLock) throw new BadPage('контроллер flash не открылся');
}

async function erase(dap: Dap, at: number) {
  await dap.run({ write: kCr, values: [0] }, { write: kSr, values: [kClear] });
  await dap.run({ write: kCr, values: [kErase] }, { write: kCr + 4, values: [at] }, { write: kCr, values: [kErase | kStart] });
  await idle(dap);
  await dap.run({ write: kCr, values: [0] });
}

async function same(dap: Dap, at: number, w: Uint32Array, what: string) {
  if ((await dap.read(at, w.length)).some((v, i) => v !== w[i])) throw new BadPage(what);
}

/**
 * Снять защиту от чтения: стереть option bytes и записать в них «защиты нет». На этой записи чип сам стирает всю внутреннюю flash,
 * вернуть её нельзя. То же делает unlock в tools/scope.py (командой OpenOCD stm32f1x unlock). Новое значение действует после сброса.
 */
async function unprotect(dap: Dap, erasing: () => void) {
  await resetHalt(dap);
  await unlock(dap);
  await dap.run({ write: kObKeyr, values: [0x4567_0123] }, { write: kObKeyr, values: [0xCDEF_89AB] });
  if (!((await dap.read(kCr, 1))[0] & kOptionOpen)) throw new Error('option bytes не открылись');
  await dap.run({ write: kSr, values: [kClear] }, { write: kCr, values: [kOptionOpen | kOptionErase] },
    { write: kCr, values: [kOptionOpen | kOptionErase | kStart] });
  await idle(dap);
  await dap.run({ write: kCr, values: [kOptionOpen | kOptionProgram] });
  // Стирание всей flash долгое, обмен может не дождаться. Тогда только переждать и судить по итогу.
  erasing();
  try {
    await dap.run({ write: kOptions, values: [kNoProtection], halves: true });
    await idle(dap, 30_000);
  } catch (e) {
    if (!(e instanceof TransferError)) throw e;
    await sleep(5000);
  }
  await resetHalt(dap);
  if (await isProtected(dap)) throw new Error('защита от чтения не снялась');
}

/** Стереть всю flash незащищённого чипа: обычное обновление трогает только страницы новой прошивки, остальное осталось бы от стока. */
async function massErase(dap: Dap) {
  await resetHalt(dap);
  await unlock(dap);
  await dap.run({ write: kCr, values: [0] }, { write: kSr, values: [kClear] });
  await dap.run({ write: kCr, values: [kMassErase] }, { write: kCr, values: [kMassErase | kStart] });
  await idle(dap, 30_000);
  await dap.run({ write: kCr, values: [0] });
  if ((await dap.read(kFlash, kFlashSize / 4)).some(v => v !== kBlank)) throw new BadPage('flash стёрлась не вся');
}

/**
 * Памяти у чипа больше, чем у прибора: значит, это не тот чип. Объём flash под защитой от чтения не прочитать, а RAM отладчику доступна.
 * У GD32F103 с 256 КБ flash её 48 КБ, у старших 64. На приборе этот признак не проверялся, поэтому по нему только переспрашивают.
 */
export async function moreRam(dap: Dap) {
  return dap.read(kRam + kRamSize, 1).then(() => true, e => { if (!(e instanceof TransferError)) throw e; return false; });
}

/**
 * Первая прошивка поверх стока. Прибор уже остановлен haltUnderReset, дальше сток стирается безвозвратно. SPI-флеш не трогается.
 * Каждая ошибка отсюда говорит, цела ли прежняя прошивка. Оборвавшуюся запись доделывает обычное обновление, NRST ему не нужен.
 */
export async function installOverStock(dap: Dap, image: Image, progress: (share: number) => void) {
  const foreign = 'Это не процессор FNIRSI DSO Pro, прошивать нельзя';
  const wrongSize = async () => ((await dap.read(kSizes, 1))[0] & 0xFFFF) !== kFlashSize / 1024;
  const writeProtected = async () => (await dap.read(kWrpr, 1))[0] !== kBlank;
  let stock = 'intact' as 'intact' | 'unsure' | 'erased';
  try {
    const [cpu] = await dap.read(kCpuid, 1), [kind] = await dap.read(kChip, 1);
    if ((cpu >>> 4 & 0xFFF) !== 0xC23 || (kind & 0xFFF) !== 0x414) throw new Error(foreign);
    if (await isProtected(dap)) {
      // Объём и защиту от записи до снятия защиты от чтения не проверить.
      await unprotect(dap, () => { stock = 'unsure'; });
      stock = 'erased';
      if (await wrongSize()) throw new Error(foreign);
      if (await writeProtected()) throw new Error('Часть flash защищена от записи. Выключите и включите прибор и нажмите «Стереть сток и поставить» ещё раз');
    } else {
      if (await wrongSize()) throw new Error(foreign);
      if (await writeProtected()) throw new Error('Часть flash защищена от записи');
      stock = 'unsure';
      await massErase(dap);
      stock = 'erased';
    }
    await update(dap, image, 'empty', progress);
  } catch (e) {
    const what = { intact: 'Прошивка в приборе не тронута', unsure: 'Стёрлась ли прежняя прошивка, неизвестно. Выключите и включите прибор и нажмите «Стереть сток и поставить» ещё раз',
      erased: 'Прежняя прошивка уже стёрта' }[stock];
    throw new Error(`${what}. ${(e as Error).message}`);
  }
}

/** Проверить копию стоковой прошивки до того, как трогать прибор. */
export function parseStock(d: Uint8Array): Uint8Array {
  if (d.length !== kFlashSize) throw new Error('Нужна копия всей внутренней flash, ровно 256 КБ');
  const w = words(d), [stack, start] = w;
  if (stack <= kRam || stack > kRam + kRamSize || !(start & 1) || start < kFlash || start >= kFlash + kFlashSize) throw new Error('Это не копия внутренней flash');
  if (passport(w.subarray(0, 256))) throw new Error('Это open-dsoPro, а не стоковая прошивка');
  return d;
}

/**
 * Вернуть стоковую прошивку из копии. Прибор уже остановлен haltForCopy. Начало flash с адресом запуска пишется последним: пока копия
 * не легла целиком, прибор не запустится, и SWD остаётся открытым для повтора. Защиту от чтения обратно не ставим.
 */
export async function restoreFlash(dap: Dap, data: Uint8Array, progress: (share: number) => void) {
  const all = words(parseStock(data)), size = kPage / 4, pages = all.length / size, part = (i: number) => all.subarray(i * size, (i + 1) * size);
  const [cpu] = await dap.read(kCpuid, 1), [kind] = await dap.read(kChip, 1);
  if ((cpu >>> 4 & 0xFFF) !== 0xC23 || (kind & 0xFFF) !== 0x414) throw new Error('Это не процессор FNIRSI DSO Pro');
  if (await isProtected(dap)) throw new Error('Flash защищена от чтения: в приборе уже стоит сток. Прибор не тронут');
  if (((await dap.read(kSizes, 1))[0] & 0xFFFF) !== kFlashSize / 1024) throw new Error('Это не процессор FNIRSI DSO Pro');
  if ((await dap.read(kWrpr, 1))[0] !== kBlank) throw new Error('Часть flash защищена от записи. Прибор не тронут');
  progress(0);
  await massErase(dap);
  for (let i = 1; i < pages; i++) {
    if (part(i).some(v => v !== kBlank)) await page(dap, kFlash + i * kPage, () => program(dap, kFlash + i * kPage, part(i)));
    progress(i / pages);
  }
  await same(dap, kFlash + kPage, all.subarray(size), 'повторная сверка не сошлась');
  await page(dap, kFlash, async () => {
    await program(dap, kFlash + 8, part(0).subarray(2));
    await program(dap, kFlash, part(0).subarray(0, 2));
  });
  progress(1);
  await retry(() => dap.run({ write: kCr, values: [kLock] }, { write: kDemcr, values: [0] }));
  // Сток сразу отключает SWD, поэтому после сброса спрашивать прибор уже не о чем.
  await dap.run({ write: kAircr, values: [0x05FA_0004] }).catch(e => { if (!(e instanceof TransferError)) throw e; });
}

/** Записать в стёртое место и сразу сверить. */
async function program(dap: Dap, at: number, w: Uint32Array) {
  await dap.run({ write: kCr, values: [kProgram] });
  for (let i = 0; i < w.length; i += 240) await dap.run({ write: at + i * 4, values: [...w.subarray(i, i + 240)], halves: true });
  await idle(dap);
  await dap.run({ write: kCr, values: [0] });
  await same(dap, at, w, 'прочиталось не то, что записано');
}

/**
 * Стереть страницу flash и записать. После сбоя неизвестно, что успело записаться и в каком состоянии контроллер
 * (после половины ключа он закрыт до сброса), поэтому сбрасываем процессор и делаем страницу заново.
 */
async function page(dap: Dap, at: number, write: () => Promise<void>, begun = () => {}) {
  for (let left = 4, again = false; ; left--, again = true) {
    try {
      if (again) await resetHalt(dap);
      await unlock(dap);
      begun();
      await erase(dap, at);
      return await write();
    } catch (e) {
      if (!left || !(e instanceof TransferError || e instanceof BadPage)) throw e;
      await sleep(50);
    }
  }
}

type Stage = 'before' | 'unsure' | 'during' | 'after';          // стирание начала flash ещё не начато; неясно, прошло ли; идёт запись; всё записано
const running = new WeakSet<Dap>();

/**
 * Прошить и сверить. state: ответ inspect, полученный только что. Первая страница flash стирается первой, а пишется последней, и адрес
 * запуска в ней самым последним: пока новая прошивка не легла целиком, прибор не запустит её наполовину. На это время в начале лежит метка.
 */
export async function update(dap: Dap, image: Image, state: State, progress: (share: number) => void) {
  if (running.has(dap)) throw new Error('Обновление уже идёт');
  running.add(dap);
  let stage = (state === 'ours' ? 'before' : 'during') as Stage;
  try {
    const all = words(image.data), pages = Math.ceil(image.data.length / kPage), part = (i: number) => all.subarray(i * kPage / 4, (i + 1) * kPage / 4);
    const blank = new Uint32Array(kPage / 4).fill(kBlank);
    progress(0);
    await resetHalt(dap);
    const marked = blank.slice();
    marked.set(kMark, kMarkAt / 4);
    // Метка от прошлой попытки уже на месте: стирать её опасно, без неё остаток двух прошивок выглядит чужим.
    if (!(await dap.read(kFlash, kPage / 4)).every((v, i) => v === marked[i])) await page(dap, kFlash, async () => {
      await same(dap, kFlash, blank, 'начало flash не стёрлось');   // на нём держится вся защита от запуска наполовину
      await program(dap, kFlash + kMarkAt, Uint32Array.from(kMark));
    }, () => { if (stage === 'before') stage = 'unsure'; });
    stage = 'during';
    for (let i = 1; i < pages; i++) {
      await page(dap, kFlash + i * kPage, () => program(dap, kFlash + i * kPage, part(i)));
      progress(i / pages);
    }
    await same(dap, kFlash + kPage, all.subarray(kPage / 4), 'повторная сверка не сошлась');   // целиком: соседние страницы могли пострадать
    await page(dap, kFlash, async () => {
      await program(dap, kFlash + 8, part(0).subarray(2));
      await program(dap, kFlash, part(0).subarray(0, 2));
    });
    stage = 'after';
    progress(1);
    await retry(() => dap.run({ write: kCr, values: [kLock] }));
    await resetRun(dap);
  } catch (e) {
    const why = (e as Error).message, stopped = stage as Stage;
    if (stopped === 'unsure') throw new Error(`Обновление прервано: ${why}. Прибор может не запуститься. Нажмите «Обновить» ещё раз`);
    if (stopped === 'during') throw new Error(`Обновление не закончено: ${why}. Прибор пока не запустится. Нажмите «Обновить» ещё раз`);
    if (stopped === 'after') throw new Error(`Прошивка записана и сверена, но перезапустить прибор не удалось: ${why}. Выключите и включите его`);
    const alive = await resetRun(dap).then(() => true, () => false);
    throw new Error(`Обновление не началось: ${why}. Прошивка в приборе не тронута${alive ? '' : '. Если экран застыл, выключите и включите прибор'}`);
  } finally { running.delete(dap); }
}
