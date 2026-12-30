// Вместо ESP32: принимает от страницы команды CMSIS-DAP и отдаёт обращения к памяти симулятору прибора (src/sim/debugger.cpp).
// Посмотреть страницу без платы: npm run sim, затем адрес 127.0.0.1.
import { spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { createServer } from 'node:http';
import { connect, type AddressInfo, type Socket } from 'node:net';
import { resolve } from 'node:path';
import { imageCrc } from '../src/flash.ts';

const kSim = resolve(import.meta.dirname, '../../.pio/build/sim/program.exe');

/** Порт отладчика симулятора: команда и ответ заканчиваются байтом 0x1A. */
class Memory {
  private readonly s: Socket;
  private text = '';
  private readonly waiting: ((s: string) => void)[] = [];
  constructor(s: Socket) {
    this.s = s;
    s.setNoDelay(true);
    s.on('data', d => {
      this.text += d;
      for (let e; (e = this.text.indexOf('\x1a')) >= 0; this.text = this.text.slice(e + 1)) this.waiting.shift()!(this.text.slice(0, e));
    });
  }
  private async run(command: string) {
    this.s.write(`set c [catch {${command}} r]; format "%d %s" $c $r\x1a`);
    const r = await new Promise<string>(ok => this.waiting.push(ok));
    if (r[0] !== '0') throw new Error(r);
    return r.slice(1).trim();
  }
  async read(a: number, n: number) { return (await this.run(`read_memory 0x${a.toString(16)} 32 ${n}`)).split(' ').map(Number); }
  async write(a: number, v: number[]) { await this.run(`write_memory 0x${a.toString(16)} 32 {${v.join(' ')}}`); }
}

/**
 * Процессор прибора без самой прошивки: внутренняя flash, её контроллер, остановка и сброс. Прошивку исполняет симулятор, а чип решает,
 * работает ли она: пока процессор стоит или запускать нечего, страница видит RAM такой, какой она была, вместе со старым ящиком.
 */
export class Chip {
  flash = new Uint8Array(256 * 1024).fill(0xFF);
  protect = false;
  writeProtect = 0xFFFF_FFFF;
  halted = false;
  runs = true;                                               // прошивка исполняется
  erased: number[] = [];                                     // страницы по порядку
  wrong: string[] = [];                                      // что настоящий контроллер не принял бы
  resets = 0;
  eraseMs = 3;
  private vectorCatch = false;
  private wasReset = false;
  private locked = true;
  private jammed = false;                                    // неверный ключ: закрыт до сброса
  private key = false;
  private cr = 0;
  private sr = 0;
  private ar = 0;
  private until = 0;
  get frozen() { return this.halted || !this.runs; }
  get busy() { return performance.now() < this.until; }
  has(a: number) { return a < 0x2000_0000 || a >= 0x4000_0000; }
  word(at: number) { return new DataView(this.flash.buffer).getUint32(at, true); }

  /** Запустится ли то, что лежит во flash: таблица векторов на месте и прошивка целая. */
  bootable() {
    const info = Buffer.from(this.flash.buffer).subarray(0, 1024).indexOf('dopoimg1');
    if (this.word(0) !== 0x2000_C000 || !(this.word(4) & 1)) return false;
    if (info < 0) return true;                               // прошивка без паспорта, верим
    const size = this.word(info + 8) - 0x0800_0000, crc = this.word(info + 20);
    if (size > this.flash.length) return false;
    return crc === 0xFFFF_FFFF || imageCrc(this.flash.subarray(0, size), info + 20) === crc;
  }
  private bad(what: string): null { this.wrong.push(what); return null; }

  /** null: ошибка шины. */
  read(a: number): number | null {
    if (a >= 0x0800_0000 && a < 0x0804_0000) return this.word(a - 0x0800_0000);
    if (a === 0x4002_200C) return this.sr | (this.busy ? 1 : 0);
    if (a === 0x4002_2010) return this.cr | (this.locked ? 0x80 : 0);
    if (a === 0x4002_201C) return this.protect ? 2 : 0;
    if (a === 0x4002_2020) return this.writeProtect;
    if (a === 0xE000_ED00) return 0x412F_C231;
    if (a === 0x1FFF_F7E0) return 48 << 16 | 256;
    if (a === 0xE000_EDF0) { const v = (this.halted ? 0x2_0000 : 0) | (this.wasReset ? 0x200_0000 : 0); this.wasReset = false; return v; }
    if (a === 0xE000_EDFC) return 0x0100_0000 | Number(this.vectorCatch);
    return this.bad(`чтение 0x${a.toString(16)}`);
  }
  write(a: number, v: number, halves: boolean): true | null {
    if (a >= 0x0800_0000 && a < 0x0804_0000) {
      if (!this.halted) return this.bad('запись во flash при работающем процессоре');
      if (this.locked || this.cr !== 1 || !halves) return this.bad(`запись во flash не по порядку, 0x${a.toString(16)}`);
      const at = a - 0x0800_0000;
      if (this.word(at) !== 0xFFFF_FFFF) { this.sr |= 4; this.bad('запись в нестёртое место'); return true; }
      new DataView(this.flash.buffer).setUint32(at, v, true);
      return true;
    }
    if (halves) return this.bad('регистр пишут половинами');
    if (a === 0x4002_2004) {
      if (this.jammed) return this.bad('ключ после неверного ключа');
      if (!this.key && v === 0x4567_0123) this.key = true;
      else if (this.key && v === 0xCDEF_89AB) this.locked = false;
      else { this.jammed = this.locked = true; return this.bad('неверный ключ'); }
    } else if (a === 0x4002_200C) this.sr &= ~v;
    else if (a === 0x4002_2014) this.ar = v;
    else if (a === 0x4002_2010) {
      if (v & 0x80) { this.locked = true; this.key = false; return true; }
      if (this.locked) return this.bad('CR закрыт');
      this.cr = v & 0x3F;
      if (v === 0x42) {
        if (!this.halted || this.busy) return this.bad('стирание не по порядку');
        const at = this.ar - 0x0800_0000 & ~2047;
        this.erased.push(at / 2048);
        this.flash.fill(0xFF, at, at + 2048);
        this.until = performance.now() + this.eraseMs;
      }
    } else if (a === 0xE000_EDF0) {
      const was = this.halted;
      this.halted = (v & 3) === 3;
      if (was && !this.halted) this.runs = this.fresh && this.bootable();   // без сброса после записи исполнялось бы непонятно что
      if (!was && this.halted) this.fresh = false;
    } else if (a === 0xE000_EDFC) this.vectorCatch = !!(v & 1);
    else if (a === 0xE000_ED0C && v === 0x05FA_0004) {
      this.resets++;
      this.wasReset = true;
      this.halted = this.vectorCatch;
      this.fresh = !this.halted;
      this.locked = true;
      this.key = this.jammed = false;
      this.cr = this.sr = this.until = 0;
      if (!this.halted) this.runs = this.bootable();
    } else return this.bad(`запись 0x${a.toString(16)}`);
    return true;
  }
  private fresh = true;                                      // после последнего сброса процессор пошёл сам
}

export type Fake = {
  chip: Chip;
  port: number;
  writes: number[];                                          // адреса, куда писала страница
  exchanges: number;                                         // сколько было обменов с памятью
  late: ((request: Buffer) => number) | null;                // то же, что fail, но обмен выполняется, теряется только ответ
  fail: ((request: Buffer) => number) | null;                // на каком обращении оборвать обмен, 0 = не обрывать, -1 = прибор молчит
  hangUp(): void;                                            // оборвать соединение, как при пропаже Wi-Fi
  close(): void;
};

async function dial(port: number) {
  for (let i = 0; ; i++) {
    const s = connect(port, '127.0.0.1');
    try {
      await new Promise<void>((ok, no) => s.once('connect', ok).once('error', no));
      return s;
    } catch (e) { if (i === 100) throw e; await new Promise(r => setTimeout(r, 50)); }
  }
}

/** signal = null: без симулятора, прошивки нет, есть только чип. */
/** own: на ESP32 своя прошивка, с командами 0x80 и 0x81. */
export async function start(signal: string | null = 'sine', port = 0, own = false): Promise<Fake> {
  const simPort = 20_000 + Math.floor(Math.random() * 20_000);
  const sim = signal === null ? null : spawn(kSim, ['--signal', signal, '--remote', String(simPort), '--realtime', '1'], { stdio: 'ignore' });
  const mem = sim ? new Memory(await dial(simPort)) : null;
  let frozen: Map<number, number> | null = null;             // RAM остановленного процессора
  const ram = {
    async read(a: number, n: number) {
      return frozen || !mem ? Array.from({ length: n }, (_, i) => frozen?.get(a + i * 4) ?? 0) : mem.read(a, n);
    },
    async write(a: number, v: number[]) { if (frozen || !mem) v.forEach((w, i) => frozen?.set(a + i * 4, w)); else await mem.write(a, v); },
    async follow() {
      if (!chip.frozen) frozen = null;
      else if (!frozen) {
        frozen = new Map();
        for (let at = 0; mem && at < 12288; at += 256) for (const [i, w] of (await mem.read(0x2000_0000 + at * 4, 256)).entries()) frozen.set(0x2000_0000 + (at + i) * 4, w);
      }
    },
  };
  const chip = new Chip();
  let tar = 0, power = 0, grow = true, halves = false, sticky = false;

  async function transfer(d: Buffer): Promise<Buffer> {
    const total = d[2], words: number[] = [];
    let at = 3, done = 0;
    const stop = fake.fail?.(d) ?? 0;
    if (stop < 0) return reply(0, 7, []);
    const late = fake.late?.(d) ?? 0;
    await ram.follow();
    const list: { q: number; v: number }[] = [];
    while (list.length < total) {
      const q = d[at++];
      const value = !(q & 2) || (q & 0x10) !== 0;
      list.push({ q, v: value ? d.readUInt32LE(at) : 0 });
      if (value) at += 4;
    }
    while (done < total) {
      if (stop && done === stop) { sticky = true; return reply(done, 4, words); }
      const { q, v } = list[done];
      let n = 1;
      if (q === 0x00) sticky = false;                        // после ошибки память недоступна, пока её не сбросят
      else if (sticky && q & 1) return reply(done, 4, words);
      if (q === 0x0F || q === 0x0D) while (done + n < total && list[done + n].q === q && done + n !== stop) n++;   // подряд одним обращением
      const next = tar + n * 4;
      if (q === 0x01) { grow = v !== 0x2300_0002; halves = v === 0x2300_0021; }
      else if (q === 0x1F) {
        if (grow) throw new Error('ожидание с растущим адресом');
        for (const from = performance.now(); ((await ram.read(tar, 1))[0] & 3) !== v;) if (performance.now() - from > 4) return reply(done, 0x11, words);
      } else if (q === 0x05) tar = v;
      else if (q === 0x04) power = (v | 0xA000_0000) >>> 0;
      else if (q === 0x02) words.push(0x1BA0_1477);
      else if (q === 0x06) words.push(power);
      else if (q === 0x0F || q === 0x0D) {
        if (!grow && n > 1) throw new Error('адрес не растёт, а читается подряд');
        if (tar >>> 10 !== next - 4 >>> 10) throw new Error('адрес перешёл границу 1 КБ, настоящий процессор вернулся бы к её началу');
        if (chip.has(tar)) {
          for (let i = 0; i < n; i++) {
            const a = tar + i * 4;
            while (a < 0x2000_0000 && chip.busy) await new Promise(ok => setTimeout(ok, 1));   // flash занята: процессор ждал бы
            const v = q === 0x0F ? chip.read(a) : chip.write(a, list[done + i].v, halves);
            if (v === null) { sticky = true; return reply(done + i, 4, words); }
            if (q === 0x0F) words.push(v as number);
          }
          await ram.follow();
        } else if (q === 0x0F) words.push(...await ram.read(tar, n));
        else if (halves) throw new Error('в RAM пишут половинами слов');
        else { fake.writes.push(tar); await ram.write(tar, list.slice(done, done + n).map(x => x.v)); }
        if (grow) tar = next;
      }
      done += n;
    }
    if (late) return reply(late < 0 ? 0 : late, late < 0 ? 7 : 4, []);
    return reply(done, 1, words);
  }
  /** Свои команды прошивки ESP32, собранные из обычных обменов: сбои в тестах тогда действуют и на них. */
  const mem1 = async (...ops: (number | [number, number])[]) => {
    const r = await transfer(Buffer.from([5, 0, ops.length, ...ops.flatMap(o => typeof o === 'number' ? [o] : [o[0], o[1] & 255, o[1] >>> 8 & 255, o[1] >>> 16 & 255, o[1] >>> 24])]));
    return { ack: r[1] === ops.length || r[2] !== 1 ? r[2] : 7, data: r.subarray(3) };
  };
  async function readWords(at: number, count: number) {
    const parts: Buffer[] = [];
    for (let done = 0; done < count;) {
      const a = at + done * 4, n = Math.min(250, count - done, (0x400 - (a & 0x3FF)) / 4), r = await mem1([0x05, a], ...Array<number>(n).fill(0x0F));
      if (r.ack !== 1) return { ack: r.ack, data: Buffer.concat(parts) };
      parts.push(r.data);
      done += n;
    }
    return { ack: 1, data: Buffer.concat(parts) };
  }
  async function ownCommand(d: Buffer): Promise<Buffer> {
    const at = d.readUInt32LE(1), count = d.readUInt16LE(5), size = count * 4;
    if (4 + size > 8192) throw new Error('ответ длиннее 8 КБ');
    if (d[0] === 0x80) {
      const g = await mem1([0x01, 0x2300_0012]), r = g.ack === 1 ? await readWords(at, count) : { ack: g.ack, data: Buffer.alloc(0) };
      return Buffer.concat([Buffer.from([0x80, r.ack, r.data.length / 4 & 255, r.data.length / 4 >> 8]), r.data]);
    }
    const chunks: Buffer[] = [];
    let ack = 1, last = 0;                                   // last: флаг последнего забранного куска
    while (last !== 2 && 4 + (chunks.length + 1) * size <= 8192) {
      let f = await mem1([0x01, 0x2300_0002], [0x05, at], 0x0F);
      for (const from = performance.now(); f.ack === 1 && !f.data[0] && performance.now() - from < 100;) f = await mem1(0x0F);
      ack = f.ack;
      if (ack !== 1) break;
      const flag = f.data[0];
      if (!flag) break;
      ack = (await mem1([0x01, 0x2300_0012])).ack;
      if (ack !== 1) break;
      const r = await readWords(at + 4, count);
      ack = r.ack;
      if (ack !== 1) break;
      ack = (await mem1([0x05, at], [0x0D, 0])).ack;
      if (ack !== 1) { ack |= 0x80; break; }
      chunks.push(r.data);
      last = flag;
    }
    if (ack === 1) ack = (await mem1([0x01, 0x2300_0012])).ack;
    return Buffer.concat([Buffer.from([0x81, chunks.length, ack, last]), ...chunks]);
  }

  function reply(done: number, ack: number, words: number[]) {
    const out = Buffer.alloc(3 + words.length * 4);
    out.set([5, done, ack]);
    words.forEach((w, i) => out.writeUInt32LE(w >>> 0, 3 + i * 4));
    if (out.length > 1196) throw new Error('ответ не помещается в буфер DAP');
    return out;
  }

  const server = createServer(), sockets = new Set<import('node:stream').Duplex>();
  server.on('upgrade', async (req, s) => {
    s.on('error', () => {});
    for (let i = 0; own && sockets.size && i < 20; i++) await new Promise(ok => setTimeout(ok, 50));   // своя прошивка ждёт, пока уйдёт прошлый
    const why = own && sockets.size ? 4001 : own && req.headers.origin === 'null' ? 4003 : 0;
    if (!why) sockets.add(s);
    s.on('close', () => sockets.delete(s));
    const key = createHash('sha1').update(req.headers['sec-websocket-key'] + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
    s.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${key}\r\n\r\n`);
    if (why) { s.end(Buffer.from([0x88, 2, why >> 8, why & 255])); return; }
    let buf = Buffer.alloc(0), last = Promise.resolve();
    s.on('data', (d: Buffer) => {
      buf = Buffer.concat([buf, d]);
      for (;;) {
        if (buf.length < 2) return;
        const long = (buf[1] & 127) === 126, head = (long ? 4 : 2) + 4;
        if (buf.length < head) return;
        const n = long ? buf.readUInt16BE(2) : buf[1] & 127;
        if (buf.length < head + n) return;
        const mask = buf.subarray(head - 4, head), body = Buffer.from(buf.subarray(head, head + n).map((b, i) => b ^ mask[i & 3]));
        const code = buf[0] & 15;
        buf = buf.subarray(head + n);
        if (code === 8) { s.end(); return; }
        last = last.then(async () => {
          if (body[0] === 5 || own && body[0] >= 0x80) fake.exchanges++;
          const r = body[0] === 5 ? await transfer(body) : own && body[0] >= 0x80 ? await ownCommand(body)
            : own && body[0] === 0 ? Buffer.concat([Buffer.from([0, 12]), Buffer.from('open-dsoPro\0')]) : Buffer.from([body[0], body[0] === 2 ? 1 : 0]);
          s.write(Buffer.concat([r.length < 126 ? Buffer.from([0x82, r.length]) : Buffer.from([0x82, 126, r.length >> 8, r.length & 255]), r]));
        }).catch(e => { console.error('поддельный DAP:', e); s.destroy(); });
      }
    });
  });
  await new Promise<void>(ok => server.listen(port, '127.0.0.1', ok));
  const fake: Fake = {
    port: (server.address() as AddressInfo).port, chip, writes: [], exchanges: 0, late: null, fail: null,
    hangUp() { for (const s of sockets) s.destroy(); },
    close() { server.close(); server.closeAllConnections(); for (const s of sockets) s.destroy(); sim?.kill(); },
  };
  return fake;
}

if (import.meta.main) {
  await start(process.argv[2] ?? 'sine', 3240);
  console.log('Симулятор ждёт страницу dist/scope.html, адрес 127.0.0.1. Остановить: Ctrl+C');
}
