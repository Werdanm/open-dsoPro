// Обновление open-dsoPro со страницы: внутренняя flash процессора пишется прямо через отладчик, без помощи прошивки.
// Поэтому прерванное обновление можно просто повторить, даже если прибор уже не запускается.
// Стоковую прошивку страница не трогает: для первой прошивки нужны копии и снятие защиты, это умеет scope.py.
import { type Dap, TransferError } from './dap.ts';

const kFlash = 0x0800_0000, kFlashSize = 256 * 1024, kPage = 2048;
const kRam = 0x2000_0000, kRamSize = 48 * 1024;
const kKeyr = 0x4002_2004, kSr = 0x4002_200C, kCr = 0x4002_2010, kObr = 0x4002_201C;   // контроллер flash, FMC
const kProgram = 1, kErase = 2, kStart = 0x40, kLock = 0x80;                           // биты CR
const kBusy = 1, kFailed = 0x14, kClear = 0x34;                                       // биты SR: занят; запись не удалась, страница защищена
const kDhcsr = 0xE000_EDF0, kDemcr = 0xE000_EDFC, kAircr = 0xE000_ED0C, kCpuid = 0xE000_ED00;
const kSizes = 0x1FFF_F7E0;                                                           // сколько у чипа flash и RAM, КБ
const kInfo = [0x6F70_6F64, 0x6761_6D69];                                             // «dopoimag»: ImageInfo в src/target/startup.cpp
const kBox = [0x4F73_6444, 0x3178_6F42];                                              // ящик есть и в прошивках без ImageInfo

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));

export type Build = { version: string; id: string };         // id: контрольная сумма, у двух сборок одной версии она разная
export type Image = Build & { data: Uint8Array };

export function crc32(d: Uint8Array): number {
  let c = ~0;
  for (const b of d) { c ^= b; for (let i = 0; i < 8; i++) c = c >>> 1 ^ (c & 1 ? 0xEDB8_8320 : 0); }
  return ~c >>> 0;
}
const words = (d: Uint8Array) => { const v = new DataView(d.buffer, d.byteOffset, d.length); return Uint32Array.from({ length: d.length >> 2 }, (_, i) => v.getUint32(i * 4, true)); };
const find = (w: Uint32Array, pair: number[]) => w.findIndex((v, i) => v === pair[0] && w[i + 1] === pair[1]);

/** Паспорт в начале прошивки: где она кончается и её версия. */
function passport(start: Uint32Array): { size: number; version: string } | null {
  const at = find(start.subarray(0, 256), kInfo);
  if (at < 0) return null;
  const text = new Uint8Array(start.slice(at + 3, at + 5).buffer);
  return { size: start[at + 2] - kFlash, version: String.fromCharCode(...text).split('\0')[0] };
}

/** Проверить файл firmware.bin до того, как трогать прибор. */
export function parseImage(d: Uint8Array): Image {
  if (d.length < kPage || d.length > kFlashSize || d.length % 4) throw new Error('Это не прошивка open-dsoPro: нужен файл firmware.bin');
  const w = words(d), info = passport(w), [stack, start] = w;
  if (!info || stack <= kRam || stack > kRam + kRamSize || !(start & 1) || start < kFlash || start >= kFlash + d.length)
    throw new Error('Это не прошивка open-dsoPro или она старше 0.3: нужен файл firmware.bin');
  if (info.size !== d.length) throw new Error(`Файл прошивки не целый: ${d.length} байт вместо ${info.size}`);
  return { data: d, version: info.version, id: crc32(d).toString(16).padStart(8, '0') };
}

/** Что прошито сейчас. Прибор при этом работает. null: паспорта нет, прошивка старше 0.3 или не наша. */
export async function installed(dap: Dap): Promise<Build | null> {
  const info = passport(await dap.read(kFlash, 256));
  if (!info || info.size < kPage || info.size > kFlashSize) return null;
  const all = await dap.read(kFlash, info.size / 4);
  return { version: info.version, id: crc32(new Uint8Array(all.buffer)).toString(16).padStart(8, '0') };
}

/** Можно ли сюда писать. ours: ящик уже нашли, прошивка точно наша. */
async function check(dap: Dap, ours: boolean) {
  const [cpu] = await dap.read(kCpuid, 1), [sizes] = await dap.read(kSizes, 1);
  if ((cpu >>> 4 & 0xFFF) !== 0xC23 || (sizes & 0xFFFF) !== kFlashSize / 1024) throw new Error('Это не процессор FNIRSI DSO Pro, прошивать нельзя');
  if ((await dap.read(kObr, 1))[0] & 2) throw new Error('Flash защищена от чтения: в приборе сток. Первую прошивку страница пока не умеет, порядок описан ниже');
  if (ours) return;
  const head = await dap.read(kFlash, 256);
  if (passport(head) || (head[0] === 0xFFFF_FFFF && head[1] === 0xFFFF_FFFF)) return;   // пусто в начале: прошлое обновление прервали
  if (find(await dap.read(kFlash, kFlashSize / 4), kBox) < 0)
    throw new Error('В приборе не open-dsoPro. Первую прошивку страница пока не умеет: стоковую надо сначала сохранить');
}

/** Сбросить процессор и остановить до первой команды: всё выключено, прошивка flash не читает. */
async function resetHalt(dap: Dap) {
  await dap.run({ write: kDhcsr, values: [0xA05F_0003] }, { write: kDemcr, values: [0x0100_0001] });
  await dap.run({ write: kAircr, values: [0x05FA_0004] }).catch(e => { if (!(e instanceof TransferError)) throw e; });   // сброс может оборвать и сам обмен
  await sleep(50);
  for (let i = 0; !((await dap.read(kDhcsr, 1))[0] & 0x2_0000); i++) {
    if (i === 20) throw new Error('Процессор прибора не остановился');
    await sleep(20);
  }
}

async function resetRun(dap: Dap) {
  await dap.run({ write: kDemcr, values: [0x0100_0000] });
  await dap.run({ write: kAircr, values: [0x05FA_0004] }).catch(e => { if (!(e instanceof TransferError)) throw e; });
  await sleep(50);
  const [demcr] = await dap.read(kDemcr, 1);
  if (demcr & 1) throw new Error('Прошивка записана, но прибор не перезапустился: выключите и включите его');
  await dap.run({ write: kDhcsr, values: [0xA05F_0000] });
}

async function idle(dap: Dap) {
  for (const from = Date.now(); ;) {
    const [sr] = await dap.read(kSr, 1);
    if (!(sr & kBusy)) {
      if (sr & kFailed) throw new BadPage(`контроллер flash сообщил об ошибке, SR = ${sr.toString(16)}`);
      return;
    }
    if (Date.now() - from > 3000) throw new BadPage('стирание не закончилось');   // обычно 50 мс, по описанию чипа до 500
  }
}

class BadPage extends Error {}

async function unlock(dap: Dap) {
  if (!((await dap.read(kCr, 1))[0] & kLock)) return;
  await dap.run({ write: kKeyr, values: [0x4567_0123] }, { write: kKeyr, values: [0xCDEF_89AB] });
  if ((await dap.read(kCr, 1))[0] & kLock) throw new Error('Контроллер flash не открылся. Выключите и включите прибор и повторите');
}

async function erase(dap: Dap, at: number) {
  await idleOrClear(dap);
  await dap.run({ write: kCr, values: [kErase] }, { write: kCr + 4, values: [at] }, { write: kCr, values: [kErase | kStart] });
  await idle(dap);
  await dap.run({ write: kCr, values: [0] });
}

async function idleOrClear(dap: Dap) {
  await idle(dap).catch(e => { if (!(e instanceof BadPage)) throw e; });
  await dap.run({ write: kCr, values: [0] }, { write: kSr, values: [kClear] });
}

/** Записать в стёртое место и сразу сверить. */
async function program(dap: Dap, at: number, w: Uint32Array) {
  await dap.run({ write: kCr, values: [kProgram] });
  for (let i = 0; i < w.length; i += 240) await dap.run({ write: at + i * 4, values: [...w.subarray(i, i + 240)], halves: true });
  await idle(dap);
  await dap.run({ write: kCr, values: [0] });
  const back = await dap.read(at, w.length);
  if (back.some((v, i) => v !== w[i])) throw new BadPage('прочиталось не то, что записано');
}

/** Сбой связи посреди записи: что успело записаться, неизвестно, поэтому страница flash стирается и пишется заново. */
async function page(dap: Dap, at: number, write: () => Promise<void>) {
  for (let left = 4; ; left--) {
    try {
      await unlock(dap);
      await erase(dap, at);
      return await write();
    } catch (e) {
      if (!left || !(e instanceof TransferError || e instanceof BadPage)) throw e;
      await sleep(50);
    }
  }
}

/**
 * Прошить и сверить. Первая страница flash стирается первой, а пишется последней, и адрес запуска в ней самым последним:
 * пока новая прошивка не легла целиком, прибор не запустит её наполовину, а страница узнает прерванное обновление по пустому началу.
 */
export async function update(dap: Dap, image: Image, ours: boolean, progress: (share: number) => void) {
  await check(dap, ours);
  const all = words(image.data), pages = Math.ceil(image.data.length / kPage), part = (i: number) => all.subarray(i * kPage / 4, (i + 1) * kPage / 4);
  progress(0);
  await resetHalt(dap);
  try {
    await page(dap, kFlash, async () => {});
    for (let i = 1; i < pages; i++) {
      await page(dap, kFlash + i * kPage, () => program(dap, kFlash + i * kPage, part(i)));
      progress(i / pages);
    }
    const back = await dap.read(kFlash + kPage, all.length - kPage / 4);   // ещё раз целиком: соседние страницы могли пострадать
    if (back.some((v, i) => v !== all[i + kPage / 4])) throw new BadPage('повторная сверка не сошлась');
    await page(dap, kFlash, async () => {
      await program(dap, kFlash + 8, part(0).subarray(2));
      await program(dap, kFlash, part(0).subarray(0, 2));
    });
    await dap.run({ write: kCr, values: [kLock] });
  } catch (e) {
    throw new Error(`Обновление не закончено: ${(e as Error).message}. Прибор пока не запустится. Не выключайте его и нажмите «Обновить» ещё раз`);
  }
  progress(1);
  await resetRun(dap);
}
