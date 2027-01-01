// Поддельная чистая ESP32-C3 на COM-порту: отвечает как загрузчик в самой микросхеме, а потом как программа, которую он загрузил в ОЗУ.
// Команды и порядок байтов по описанию протокола esptool. Этого хватает, чтобы esptool-js прошла весь путь до конца.
import { createHash } from 'node:crypto';
import { inflateSync } from 'node:zlib';
import type { Port } from '../src/usb.ts';

export interface RomPort extends Port {
  flash: Buffer;
  chip: number;                                              // номер микросхемы: 5 у ESP32-C3
  size: number;                                              // степень двойки: 22 это 4 МБ
  deaf: boolean;                                             // не в режиме прошивки
  breaks: number;                                            // на каком куске данных замолчать, -1: ни на каком
  spoil: boolean;                                            // записать с ошибкой
  log: string[];
}

export function romPort(): RomPort {
  let readable: ReadableStream<Uint8Array> | null = null, writable: WritableStream<Uint8Array> | null = null;
  let out: ReadableStreamDefaultController<Uint8Array> | null = null, rest: number[] = [], packed: Buffer[] = [], at = 0, stub = false;
  const regs = new Map<number, number>(), kSpi = 0x60002000;
  const send = (d: Uint8Array) => {
    const slip = [0xC0];
    for (const b of d) if (b === 0xC0) slip.push(0xDB, 0xDC); else if (b === 0xDB) slip.push(0xDB, 0xDD); else slip.push(b);
    out?.enqueue(new Uint8Array([...slip, 0xC0]));
  };
  const reply = (op: number, value = 0, data: Uint8Array = new Uint8Array(0)) => {
    const d = Buffer.alloc(8 + data.length + (stub ? 2 : 4));
    d.set([1, op]);
    d.writeUInt16LE(d.length - 8, 2);
    d.writeUInt32LE(value >>> 0, 4);
    d.set(data, 8);
    send(d);
  };
  function obey(p: Buffer) {
    const op = p[1], d = p.subarray(8);
    if (p[0] !== 0 || port.deaf) return;
    if (op === 0x08) { for (let i = 0; i < 8; i++) reply(op, stub ? 0 : 0x20120707); return; }
    if (op === 0x14) { const s = Buffer.alloc(20); s.writeUInt32LE(port.chip, 12); reply(op, 0, s); return; }
    if (op === 0x0A) { reply(op, regs.get(d.readUInt32LE(0)) ?? 0); return; }
    if (op === 0x09) {
      const reg = d.readUInt32LE(0), value = d.readUInt32LE(4);
      regs.set(reg, value);
      if (reg === kSpi) { regs.set(kSpi, 0); regs.set(kSpi + 0x58, port.size << 16 | 0x40C8); }   // команда «кто ты» микросхеме flash
      reply(op);
      return;
    }
    if (op === 0x06) { reply(op); stub = true; send(Buffer.from('OHAI')); port.log.push('stub'); return; }
    if (op === 0xD0) { port.flash.fill(0xFF); port.log.push('erase'); }
    if (op === 0x10) { at = d.readUInt32LE(12); packed = []; port.log.push(`write ${at}`); }
    if (op === 0x11) {
      if (packed.length === port.breaks) { port.deaf = true; return; }
      let sum = 0xEF;
      for (const b of d.subarray(16)) sum ^= b;
      if (sum !== p.readUInt32LE(4)) throw new Error('сумма куска не сошлась');
      packed.push(Buffer.from(d.subarray(16)));
    }
    if (op === 0x12) { port.flash.set(inflateSync(Buffer.concat(packed)), at); if (port.spoil) port.flash[5000] ^= 1; }
    if (op === 0x13) { const from = d.readUInt32LE(0); reply(op, 0, createHash('md5').update(port.flash.subarray(from, from + d.readUInt32LE(4))).digest()); return; }
    reply(op);
  }
  const port: RomPort = {
    flash: Buffer.alloc(4 * 1024 * 1024, 0x55), chip: 5, size: 22, deaf: false, breaks: -1, spoil: false, log: [],
    get readable() { return readable; },
    get writable() { return writable; },
    async open() {
      if (readable) throw new DOMException('The port is already open.', 'InvalidStateError');
      rest = [];
      readable = new ReadableStream<Uint8Array>({ start(c) { out = c; } });
      writable = new WritableStream<Uint8Array>({
        write(piece) {
          for (const b of piece) {
            if (b !== 0xC0) { rest.push(b); continue; }
            if (rest.length >= 8) obey(Buffer.from(rest.flatMap((x, i) => rest[i - 1] === 0xDB ? [] : x === 0xDB ? [rest[i + 1] === 0xDC ? 0xC0 : 0xDB] : [x])));
            rest = [];
          }
        },
      });
    },
    async close() {
      if (readable?.locked || writable?.locked) throw new TypeError('Cannot close a locked port');
      readable = writable = out = null;
      port.log.push('close');
    },
    async setSignals() {},
  };
  // esptool-js узнаёт по этому USB внутри самой микросхемы
  return Object.assign(port, { getInfo: () => ({ usbVendorId: 0x303A, usbProductId: 0x1001 }) });
}
