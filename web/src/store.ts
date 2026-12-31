// Прошивка осциллографа, которую хранит ESP32 (esp32/src/main.cpp, /firmware.bin). Страница забирает её отсюда и может положить другую.
// Файл всегда загружается в память целиком и сверяется: стирать прибор, пока он не здесь, нельзя.
import { type Image, parseImage } from './flash.ts';
import { t } from './lang.ts';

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
export async function stored(address: string, stop?: AbortSignal): Promise<Image> {
  const late = AbortSignal.timeout(30_000), r = await ask(address, stop ? AbortSignal.any([stop, late]) : late);
  // Плата с прошлой прошивкой на незнакомый адрес отвечает своей страницей.
  if (!r.ok || r.headers.get('content-type') !== 'application/octet-stream') throw new NoStore(t('store.none'));
  let d: ArrayBuffer;
  try { d = await r.arrayBuffer(); } catch { throw new NoAnswer(t('store.cut'), true); }
  return parseImage(new Uint8Array(d));
}

/** Положить в ESP32 и прочитать обратно. Осциллограф не затрагивается. */
export async function putStored(address: string, next: Image): Promise<Image> {
  let back: Image;
  try {
    const r = await ask(address, AbortSignal.timeout(90_000), new Uint8Array(next.data));
    if (!r.ok) throw new Error(t('store.refused', { error: await r.text().catch(() => String(r.status)) }));
    back = await stored(address);
  } catch (e) { throw e instanceof NoAnswer ? new NoAnswer(t('store.putLost'), true) : e; }   // дошла ли замена, неизвестно
  if (back.data.length !== next.data.length || back.data.some((v, i) => v !== next.data[i])) throw new Error(t('store.differs'));
  return back;
}
