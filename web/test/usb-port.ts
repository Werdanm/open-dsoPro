// Поддельный COM-порт с нашей прошивкой ESP32 за ним: кадры разбирает как esp32/src/server.cpp, а команды отдаёт поддельному DAP.
// Байты нарезает по 64, как USB, и подмешивает между кадрами текст диагностики.
import { gzipSync } from 'node:zlib';
import { Frames, frame, type Port } from '../src/usb.ts';
import type { Fake } from './dap-sim.ts';
import type { NetSim } from './net-sim.ts';

export interface FakePort extends Port {
  log: string[];                                             // что делали с портом, по порядку
  busy: boolean;                                             // прибором управляет другой
  deaf: number;                                              // сколько приветствий пропустить: плата ещё запускается
  mute: number;                                              // через сколько кусков прошивки плата замолчит, -1: никогда
  leaves: boolean;                                           // порт при перезапуске платы пропадает
  tail: boolean;                                             // начать с хвоста чужого кадра
  gone(): void;                                              // плата отдала прибор
  unplug(): void;
}

export function usbPort(address: string, store?: Fake['store'], net?: NetSim): FakePort {
  let coming: Buffer | null = null, done = 0, board = Buffer.alloc(0), got = 0, lost = false;
  let readable: ReadableStream<Uint8Array> | null = null, writable: WritableStream<Uint8Array> | null = null;
  let out: ReadableStreamDefaultController<Uint8Array> | null = null, ws: WebSocket | null = null, ready: Promise<unknown> = Promise.resolve();
  const text = new TextEncoder().encode('network: 192.168.1.50\r\n');
  const give = (d: Uint8Array) => { for (let i = 0; i < d.length; i += 64) out?.enqueue(d.slice(i, i + 64)); };
  const reply = (...body: number[]) => give(frame(new Uint8Array(body)));
  const release = () => { ws?.close(); ws = null; };
  const hear = async (body: Uint8Array) => {
    if (body[0] === 1) {
      if (fake.deaf) { fake.deaf--; return; }
      fake.log.push('hello');
      release();
      if (!fake.busy) {
        const next = ws = new WebSocket(address);
        next.binaryType = 'arraybuffer';
        next.onmessage = e => { give(text); reply(2, ...new Uint8Array(e.data as ArrayBuffer)); };
        ready = new Promise(ok => { next.onopen = ok; });
        await ready;
      }
      reply(1, fake.busy ? 1 : 0);
    } else if (body[0] === 2) { if (ws) ws.send(body.slice(1)); else reply(5, 0); }
    else if (body[0] === 6 || body[0] === 7) {
      if (!ws) { reply(5, 0); return; }
      if (!fake.mute) return;
      fake.mute--;
      const b = Buffer.from(body);
      if (body[0] === 6) {
        const at = b.readUInt32LE(1), all = store!.put ?? gzipSync(store!.builtIn!), head = Buffer.alloc(10);
        head.set([6, store!.put ? 0 : 1]);
        head.writeUInt32LE(all.length, 2);
        head.writeUInt32LE(at, 6);
        reply(...head, ...all.subarray(at, at + 4096));
        return;
      }
      const total = b.readUInt32LE(1), at = b.readUInt32LE(5), no = (why: string) => reply(7, 1, ...Buffer.from(why));
      if (!at) {
        if (total < 2048 || total > 256 * 1024) { no('Not a scope firmware: wrong size'); return; }
        store!.put = null;
        coming = Buffer.alloc(total);
        done = 0;
      }
      if (!coming || at !== done || b.length - 9 !== Math.min(4096, total - at)) { no('another upload has started'); return; }
      done += b.copy(coming, at, 9);
      if (done === total) { if (store!.spoil) coming[3000] ^= 1; store!.put = coming; coming = null; }
      reply(7, 0);
    } else if (body[0] === 9) {
      if (!ws) { reply(5, 0); return; }
      const b = Buffer.from(body), total = b.readUInt32LE(1), at = b.readUInt32LE(5);
      if (!at) {
        if (b.toString('latin1', 9 + 0x120, 9 + 0x128) !== 'dsoEsp32') { reply(9, 1, ...Buffer.from('Not a firmware of this board')); return; }
        board = Buffer.alloc(total);
        got = 0;
      }
      if (at !== got) { reply(9, 1, ...Buffer.from('did not arrive whole')); return; }
      got += b.copy(board, at, 9);
      const why = got === total ? net!.take(board) : null;
      reply(9, why ? 1 : 0, ...Buffer.from(why ?? ''));
      if (got === total && !why) { release(); fake.deaf = net!.away; net!.away = 0; if (fake.leaves) { lost = true; fake.unplug(); } }   // перезапуск
    } else if (body[0] === 8) {
      if (!ws) { reply(5, 0); return; }
      const { ok, text } = net!.hear(new TextDecoder().decode(body.subarray(1)), true);
      reply(8, ok ? 0 : 1, ...new TextEncoder().encode(text));
    } else if (body[0] === 4) { fake.log.push('bye'); release(); }
  };
  const fake: FakePort = {
    log: [], busy: false, deaf: 0, mute: -1, leaves: false, tail: false,
    get readable() { return readable; },
    get writable() { return writable; },
    async open() {
      if (lost) throw new DOMException('The device has been lost.', 'NetworkError');   // после переподключения нужен новый объект
      if (readable) throw new DOMException('The port is already open.', 'InvalidStateError');
      const frames = new Frames();
      let last = Promise.resolve();
      readable = new ReadableStream<Uint8Array>({ start(c) { out = c; } });
      writable = new WritableStream<Uint8Array>({ write(d) { for (const body of frames.push(d)) last = last.then(() => hear(body)); return last; } });
      give(text);
      if (fake.tail) give(new Uint8Array([0xA5, 0x5A, 0, 0x10, 1, 2, 3]));
    },
    async close() {
      if (readable?.locked || writable?.locked) throw new TypeError('Cannot close a locked port');   // как в Chrome
      readable = writable = out = null;
      fake.log.push('close');
    },
    async setSignals(s) { fake.log.push(...Object.entries(s).map(([k, v]) => `${k}=${v}`)); },
    gone() { release(); reply(5, 0); },
    unplug() { const c = out; readable = null; out = null; release(); c?.error(new DOMException('The device has been lost.', 'NetworkError')); },
  };
  return fake;
}
