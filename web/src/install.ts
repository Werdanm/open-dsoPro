// Первая прошивка платы ESP32-C3 по USB, со страницы install.html на сайте проекта. Пишет esp32c3-full.bin с адреса 0 через загрузчик,
// который есть в самой микросхеме; говорит с ним библиотека Espressif esptool-js. Плату с нашей прошивкой обновляет board.ts.
import { ESPLoader, Transport } from 'esptool-js';
import { type BoardImage, parseBoard } from './board.ts';
import { t } from './lang.ts';
import { openUsb, type Port, released, samePort } from './usb.ts';
import { asker, type Net } from './wifi.ts';

export interface Whole { data: Uint8Array<ArrayBuffer>; board: BoardImage }
const kFlash = 4 * 1024 * 1024;

/** Файл для чистой платы: загрузчик, таблица разделов и прошивка. Одна прошивка без них с адреса 0 не запустится. */
export function parseWhole(file: Uint8Array): Whole {
  const board = parseBoard(file);
  if (file[0x8000] !== 0xAA || file[0x8001] !== 0x50 || file[0x10000] !== 0xE9 || file.length > kFlash) throw new Error(t('blank.notWhole'));
  return { data: new Uint8Array(file), board };
}

/** Плата не вошла в режим прошивки: нужна кнопка BOOT. */
export class NoBoot extends Error {}

/** Что стоит на плате. null: не наша прошивка, версия 0.4 и старше или режим прошивки. */
export async function probe(port: Port, greetMs = 1500): Promise<Net | null> {
  let cable;
  try { cable = await openUsb(port, greetMs); } catch (e) {
    if ((e as Error).message === t('usb.noReply')) return null;
    throw e;
  }
  try { return await asker(cable)('state'); } finally { cable.close(); await released(port); }
}

export interface Burning {
  onErase(): void;
  onShare(share: number): void;
}
/** Стереть плату и записать файл. Библиотека сверяет записанное по MD5. Потом плата перезапускается, если не держит режим прошивки. */
export async function burn(port: Port, whole: Whole, how: Burning): Promise<void> {
  await released(port);
  const transport = new Transport(port as unknown as ConstructorParameters<typeof Transport>[0]);
  transport.trace = () => {};                                // иначе пишет каждый шаг в консоль
  const terminal = { clean() {}, write() {}, writeLine() {} };
  const loader = new ESPLoader({ transport, terminal, baudrate: 115200, romBaudrate: 115200 });   // у USB внутри C3 скорость не важна
  let ready = false;
  try {
    try { await loader.connect('default_reset', 3); } catch (e) {
      if (/Unexpected|chip/i.test((e as Error).name + (e as Error).message)) throw new Error(t('blank.otherChip', { chip: '?' }));
      throw new NoBoot(transport.baudrate ? t('blank.noBoot') : t('usb.portBusy'));
    }
    if (loader.chip.CHIP_NAME !== 'ESP32-C3') throw new Error(t('blank.otherChip', { chip: loader.chip.CHIP_NAME }));
    await loader.runStub();
    const size = await loader.detectFlashSize();
    if (!size || loader.flashSizeBytes(size as never) < kFlash) throw new Error(t('blank.smallFlash', { size: size ?? '?' }));
    ready = true;
    how.onErase();
    await loader.writeFlash({
      fileArray: [{ data: whole.data, address: 0 }], flashMode: 'keep', flashFreq: 'keep', flashSize: 'keep', eraseAll: true, compress: true,
      reportProgress: (_file, written, total) => how.onShare(written / total),
    });
    await loader.after('hard_reset').catch(() => {});        // порт мог пропасть вместе с перезапуском
  } catch (e) {
    throw ready ? new Error(t('blank.broke', { error: (e as Error).message })) : e;
  } finally { await transport.disconnect().catch(() => {}); }
}

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));

/** Дождаться платы с новой прошивкой. onSilent: сама не запустилась, надо переподключить кабель. */
export async function arise(port: Port, onSilent: () => void, { silentMs = 9000, waitMs = 600_000, greetMs = 1500, every = 500, find = samePort } = {}): Promise<{ net: Net; port: Port }> {
  const from = Date.now();
  let told = false;
  while (Date.now() - from < waitMs) {
    await sleep(every);
    try {
      port = await find(port);
      const net = await probe(port, greetMs);
      if (net) return { net, port };
    } catch { /* порта сейчас нет */ }
    if (!told && Date.now() - from > silentMs) { told = true; onSilent(); }
  }
  throw new Error(t('blank.silent'));
}
