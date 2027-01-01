// Прошивка осциллографа, которую хранит ESP32 (esp32/src/main.cpp). Страница забирает её отсюда и может положить другую:
// по Wi-Fi через /firmware.bin, по USB теми же кадрами, что и команды отладчика.
// Файл всегда загружается в память целиком и сверяется: стирать прибор, пока он не здесь, нельзя.
import { type Image, parseImage } from './flash.ts';
import { t } from './lang.ts';
import { type Cable, type kBoard, kGet, kPiece, kPut } from './usb.ts';

/** Плата ответила, но прошивку не хранит или не показывает этой странице. */
export class NoStore extends Error {}
/** Связи нет. holds: до обрыва стало ясно, что прошивку плата хранит. */
export class NoAnswer extends Error {
  readonly holds: boolean;
  constructor(message: string, holds = false) { super(message); this.holds = holds; }
}

async function ask(address: string, signal: AbortSignal, data?: Uint8Array<ArrayBuffer>): Promise<Response> {
  let r: Response;
  try {
    // Тело без типа: такой запрос браузер отправляет и со страницы, открытой с диска, не спрашивая разрешения отдельным запросом.
    r = await fetch(`http://${address}/firmware.bin`, { method: data ? 'POST' : 'GET', body: data, cache: 'no-store', signal });
  } catch { throw new NoAnswer(t('store.noAnswer')); }
  if (r.status === 403) throw new NoStore(t('dap.originRefused'));
  return r;
}

/** Что лежит в ESP32. Ошибка не NoStore и не NoAnswer: файл там негодный, его можно заменить. stop: ответ больше не нужен. */
export async function stored(from: string | Cable, stop?: AbortSignal): Promise<Image> {
  return parseImage(await (typeof from === 'string' ? byWifi(from, stop) : byCable(from)));
}

async function byWifi(address: string, stop?: AbortSignal): Promise<Uint8Array<ArrayBuffer>> {
  const late = AbortSignal.timeout(30_000), r = await ask(address, stop ? AbortSignal.any([stop, late]) : late);
  // Плата с прошлой прошивкой на незнакомый адрес отвечает своей страницей.
  if (!r.ok || r.headers.get('content-type') !== 'application/octet-stream') throw new NoStore(t('store.none'));
  let d: ArrayBuffer;
  try { d = await r.arrayBuffer(); } catch { throw new NoAnswer(t('store.cut'), true); }
  return new Uint8Array(d);
}

async function byCable(cable: Cable): Promise<Uint8Array<ArrayBuffer>> {
  const parts: Uint8Array<ArrayBuffer>[] = [];
  let packed = 0, total = 0, at = 0;
  do {
    const where = new Uint8Array(4);
    new DataView(where.buffer).setUint32(0, at, true);
    let r: Uint8Array;
    try { r = await cable.ask(kGet, where); } catch { throw new NoAnswer(t(at ? 'store.cut' : 'store.noAnswer'), at > 0); }
    const head = r.length > 9 ? new DataView(r.buffer, r.byteOffset) : null;
    if (!at && head) { packed = r[0]; total = head.getUint32(1, true); }
    // Между кусками прошивку могли заменить по Wi-Fi.
    if (!head || r[0] !== packed || head.getUint32(1, true) !== total || head.getUint32(5, true) !== at) throw new NoAnswer(t('store.cut'), true);
    parts.push(r.slice(9));
    at += r.length - 9;
  } while (at < total);
  const all = new Blob(parts);
  if (!packed) return new Uint8Array(await all.arrayBuffer());
  try { return new Uint8Array(await new Response(all.stream().pipeThrough(new DecompressionStream('gzip'))).arrayBuffer()); }
  catch { throw new NoAnswer(t('store.cut'), true); }
}

/** Отдать плате. Возвращает причину отказа, null: приняла. */
async function giveWifi(address: string, data: Uint8Array<ArrayBuffer>): Promise<string | null> {
  const r = await ask(address, AbortSignal.timeout(90_000), data);
  return r.ok ? null : r.text().catch(() => String(r.status));
}
export async function giveCable(cable: Cable, kind: typeof kPut | typeof kBoard, data: Uint8Array, onShare = (_share: number) => {}): Promise<string | null> {
  for (let at = 0; at < data.length; at += kPiece) {
    const piece = data.subarray(at, at + kPiece), body = new Uint8Array(8 + piece.length), head = new DataView(body.buffer);
    head.setUint32(0, data.length, true);
    head.setUint32(4, at, true);
    body.set(piece, 8);
    let r: Uint8Array;
    try { r = await cable.ask(kind, body); } catch { throw new NoAnswer(t('store.putLost'), true); }
    if (r[0] !== 0) return new TextDecoder().decode(r.subarray(1));
    onShare(Math.min(1, (at + kPiece) / data.length));
  }
  return null;
}

/** Положить в ESP32 и прочитать обратно. Осциллограф не затрагивается. */
export async function putStored(to: string | Cable, next: Image): Promise<Image> {
  let back: Image;
  try {
    const data = new Uint8Array(next.data), why = await (typeof to === 'string' ? giveWifi(to, data) : giveCable(to, kPut, data));
    if (why !== null) throw new Error(t('store.refused', { error: why }));
    back = await stored(to);
  } catch (e) { throw e instanceof NoAnswer ? new NoAnswer(t('store.putLost'), true) : e; }   // дошла ли замена, неизвестно
  if (back.data.length !== next.data.length || back.data.some((v, i) => v !== next.data[i])) throw new Error(t('store.differs'));
  return back;
}
