// Связь со страницей по USB: Web Serial, порт самой ESP32-C3. Кадры описаны в esp32/src/usb.hpp.
// Браузер даёт порт только странице по https или файлу с диска, а с http://dsopro.local не даёт.
import { NoBoard, Taken, type Wire } from './dap.ts';
import { crc32 } from './flash.ts';
import { t } from './lang.ts';

/** Нужная часть SerialPort: в типах TypeScript его нет, а в тестах порт поддельный. */
export interface Port {
  readonly readable: ReadableStream<Uint8Array> | null;
  readonly writable: WritableStream<Uint8Array> | null;
  open(options: { baudRate: number; bufferSize: number }): Promise<void>;
  close(): Promise<void>;
  setSignals(signals: { dataTerminalReady?: boolean; requestToSend?: boolean }): Promise<void>;
}
interface Serial extends EventTarget {
  getPorts(): Promise<Port[]>;
  requestPort(options: { filters: { usbVendorId: number; usbProductId: number }[] }): Promise<Port>;
}
const serial = (globalThis.navigator as (Navigator & { serial?: Serial }) | undefined)?.serial;
export const usbWorks = !!serial;

/** Порт, который браузер уже разрешил этой странице, если он один. Спрашивать не нужно. */
export async function knownPort(): Promise<Port | null> {
  const known = await serial?.getPorts() ?? [];
  return known.length === 1 ? known[0] : null;
}
/** Порт ESP32. Уже разрешённый берём сразу, иначе спросит браузер. null: пользователь передумал. Только по нажатию. */
export async function choosePort(): Promise<Port | null> {
  const known = await knownPort();
  if (known) return known;
  try { return await serial!.requestPort({ filters: [{ usbVendorId: 0x303A, usbProductId: 0x1001 }] }); } catch (e) {
    if ((e as Error).name === 'NotFoundError') return null;
    throw e;
  }
}

/** Тот же порт среди доступных сейчас. Если плату переподключили, браузер выдаёт новый объект, а прежний уже не открыть. */
export const again = (old: Port, known: Port[]) => known.includes(old) || known.length !== 1 ? old : known[0];
export const samePort = async (old: Port) => again(old, await serial?.getPorts() ?? []);

/** Кабель вставили или выдернули. Только про порты, которые браузер этой странице уже разрешил. */
export function watchPorts(plugged: () => void, gone: (port: Port) => void) {
  serial?.addEventListener('connect', () => plugged());
  serial?.addEventListener('disconnect', e => gone(e.target as unknown as Port));
}

const kHello = 1, kCommand = 2, kAlive = 3, kBye = 4, kGone = 5;
export const kGet = 6, kPut = 7, kPiece = 4096;              // прошивка осциллографа внутри ESP32: store.ts
export const kNet = 8;                                       // Wi-Fi платы: wifi.ts
export const kBoard = 9;                                     // прошивка самой платы: board.ts
/** Связь по USB. Кроме команд отладчика умеет спросить саму плату, осциллограф при этом не нужен. */
export interface Cable extends Wire {
  ask(kind: typeof kGet | typeof kPut | typeof kNet | typeof kBoard, body: Uint8Array): Promise<Uint8Array>;
  greet(ms: number): Promise<boolean>;                       // плата перезапустилась: поздороваться снова, не закрывая порт
}
const kMost = 8193, kAround = 8;
const kHelloMs = 400, kGreetMs = 8000;                       // открытие порта может перезапустить плату, тогда она отвечает не сразу
const closing = new WeakMap<Port, Promise<void>>();          // порт закрывается не мгновенно, а открыть его могут тут же
export const released = (port: Port) => closing.get(port);

export function frame(body: Uint8Array): Uint8Array {
  const out = new Uint8Array(body.length + kAround), view = new DataView(out.buffer);
  view.setUint16(0, 0xA55A);
  view.setUint16(2, body.length, true);
  out.set(body, 4);
  view.setUint32(4 + body.length, crc32(body), true);
  return out;
}

/** Собирает кадры из того, как их нарезал порт. Текст диагностики между ними пропускает. */
export class Frames {
  private rest = new Uint8Array(0);
  clear() { this.rest = new Uint8Array(0); }
  push(piece: Uint8Array): Uint8Array[] {
    const d = new Uint8Array(this.rest.length + piece.length), view = new DataView(d.buffer), out: Uint8Array[] = [];
    d.set(this.rest);
    d.set(piece, this.rest.length);
    let at = 0;
    for (; at < d.length; at++) {
      if (d[at] !== 0xA5 || at + 1 < d.length && d[at + 1] !== 0x5A) continue;
      if (d.length - at < 4) break;
      const size = view.getUint16(at + 2, true);
      if (!size || size > kMost) continue;
      if (d.length - at < size + kAround) break;
      const body = d.slice(at + 4, at + 4 + size);
      if (crc32(body) !== view.getUint32(at + 4 + size, true)) continue;
      out.push(body);
      at += size + kAround - 1;
    }
    this.rest = d.slice(at);
    return out;
  }
}

export async function openUsb(port: Port, greetMs = kGreetMs): Promise<Cable> {
  await closing.get(port);
  try { await port.open({ baudRate: 115200, bufferSize: 65536 }); } catch { throw new NoBoard(t('usb.portBusy')); }
  const frames = new Frames(), writer = port.writable!.getWriter();
  let reader: ReadableStreamDefaultReader<Uint8Array> | null = null, open = true, greeted = (_busy: boolean) => {};
  let alive: ReturnType<typeof setInterval> | undefined;
  const post = (kind: number, body: Uint8Array = new Uint8Array(0)) => {
    const all = new Uint8Array(body.length + 1);
    all[0] = kind;
    all.set(body, 1);
    return writer.write(frame(all));
  };

  const asked = new Map<number, { ok: (r: Uint8Array) => void; fail: (e: Error) => void }>();
  const wire: Cable = {
    onmessage: null, onclose: null,
    get isOpen() { return open; },
    send(bytes) { post(kCommand, bytes).catch(() => finish()); },
    close() { finish(); },
    async greet(ms) { return await hello(ms) === false; },
    async ask(kind, body) {
      if (!open || asked.has(kind)) throw new Error(t('error.linkLost'));
      let timer;
      try {
        return await new Promise<Uint8Array>((ok, fail) => {
          asked.set(kind, { ok, fail });
          timer = setTimeout(() => fail(new Error(t('dap.stoppedAnswering'))), 5000);
          post(kind, body).catch(() => finish());
        });
      } finally { clearTimeout(timer); asked.delete(kind); }
    },
  };
  function finish(why?: string) {
    if (!open) return;
    open = false;
    clearInterval(alive);
    for (const a of asked.values()) a.fail(new Error(why ?? t('error.linkLost')));
    closing.set(port, (async () => {
      const quiet = (p: Promise<unknown> | undefined) => Promise.race([p?.catch(() => {}), new Promise(ok => setTimeout(ok, 1000))]);
      await quiet(post(kBye));
      // Плата перезапускается, когда RTS есть, а DTR нет. Поэтому сначала снять RTS.
      await quiet(port.setSignals({ requestToSend: false }));
      await quiet(port.setSignals({ dataTerminalReady: false }));
      await quiet(reader?.cancel());
      await quiet(writer.abort());
      writer.releaseLock();
      await quiet(port.close());
    })());
    queueMicrotask(() => wire.onclose?.(why));               // как у WebSocket: не внутри close()
  }
  void (async () => {
    while (open && port.readable) {                          // после сбоя чтения порт даёт новый поток, после обрыва null
      reader = port.readable.getReader();
      try {
        for (;;) {
          const { value, done } = await reader.read();
          if (done) break;
          for (const body of frames.push(value)) {
            if (body[0] === kCommand) wire.onmessage?.(body.slice(1));
            else if (body[0] === kHello) greeted(body[1] !== 0);
            else if (body[0] === kGone) finish(t('usb.gone'));
            else asked.get(body[0])?.ok(body.slice(1));
          }
        }
      } catch { /* решает условие цикла */ } finally { reader.releaseLock(); }
    }
    finish();
  })();

  /** Поздороваться. Возвращает, занят ли прибор, null: плата молчит. */
  async function hello(ms: number): Promise<boolean | null> {
    const answer = new Promise<boolean>(ok => { greeted = ok; }), until = Date.now() + ms;
    let busy: boolean | null = null;
    while (open && busy === null && Date.now() < until) {
      frames.clear();                                        // мог остаться хвост от прошлой страницы
      post(kHello).catch(() => finish());
      let timer;
      busy = await Promise.race([answer, new Promise<null>(ok => { timer = setTimeout(() => ok(null), kHelloMs); })]);
      clearTimeout(timer);
    }
    return busy;
  }
  const busy = await hello(greetMs);
  if (!open || busy !== false) {
    finish();
    await closing.get(port);
    throw busy ? new Taken(t('dap.busy')) : new NoBoard(t('usb.noReply'));
  }
  alive = setInterval(() => post(kAlive).catch(() => finish()), 2000);
  return wire;
}
