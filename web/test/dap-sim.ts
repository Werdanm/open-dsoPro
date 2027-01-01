// Вместо ESP32: принимает от страницы команды CMSIS-DAP и отдаёт обращения к памяти симулятору прибора (src/sim/debugger.cpp).
// С нашей прошивкой (own) отдаёт и страницу, и прошивку осциллографа, как esp32/src/main.cpp.
// Посмотреть страницу без платы: npm run sim, затем http://127.0.0.1:8080
import { spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { gzipSync } from 'node:zlib';
import { type NetSim, netSim } from './net-sim.ts';
import { readFileSync } from 'node:fs';
import { createServer, type IncomingMessage, type ServerResponse } from 'node:http';
import { connect, type AddressInfo, type Socket } from 'node:net';
import { resolve } from 'node:path';
import { imageCrc } from '../src/flash.ts';

// Программа чтения SPI-флеш из scope.py: страница должна загружать ту же самую.
const kReader = readFileSync(resolve(import.meta.dirname, '../../tools/scope.py'), 'utf8').match(/SPI_READER = \[(.*?)\]/)![1].split(',').map(Number);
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
  async run(command: string) {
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
  stock = false;                                             // работающая прошивка отключает SWD
  deafToSoft = false;                                        // программный сброс не действует
  wired = true;                                              // провод NRST подключён
  held = false;                                              // прибор держат в сбросе
  spi = new Uint8Array(1 << 21).fill(0xFF);
  spiWrites: number[] = [];                                  // команды SPI-флеш, которые что-то меняют
  id = [0xEF, 0x40, 0x15];                                   // так называет себя SPI-флеш, последнее это размер
  readMs = 0;                                                // сколько работает программа страницы в RAM
  private reading = 0;                                       // до какого времени она работает
  private stopped = false;                                   // процессор стоит на её последней команде, bkpt
  exec: ((regs: Map<number, number>) => void) | null = null;   // исполнить программу страницы в RAM
  private readonly regs = new Map<number, number>();
  private data = 0;
  private selected = false;
  spiErased: number[] = [];                                  // стёртые секторы SPI-флеш
  private writeEnabled = false;
  private optionKey = false;
  private optionOpen = false;                                // можно менять option bytes
  private optionsErased = false;
  private unprotected = false;                               // защита снята, но подействует после сброса
  ramKb = 48;
  flashKb = 256;
  stubborn = false;                                          // защита не снимается
  private command: number[] = [];
  private answer = 0;
  private readonly setup = new Map<number, number>();
  get deaf() { return this.stock && !this.held && !this.halted; }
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
  /** Линия сброса. Пока она прижата, доступны только регистры отладки. */
  reset(low: boolean) {
    if (!this.wired || low === this.held) return;
    this.held = low;
    if (low) { this.halted = false; this.selected = false; this.setup.clear(); } else this.restart();
  }
  private get working() { return performance.now() < this.reading; }
  private restart() {
    this.reading = 0;
    this.stopped = false;
    this.resets++;
    this.wasReset = true;
    this.halted = this.vectorCatch;
    this.fresh = !this.halted;
    this.locked = true;
    this.key = this.jammed = false;
    this.optionKey = this.optionOpen = false;
    if (this.unprotected) this.protect = this.unprotected = false;
    this.cr = this.sr = this.until = 0;
    if (!this.halted) this.runs = this.stock || this.bootable();
  }
  /** Микросхему отпустили: теперь она выполняет запись и стирание. */
  private spiDone() {
    const [c, x, y, z] = this.command, at = (x << 16 | y << 8 | z) & this.spi.length - 1;
    if (c === 0x06) { this.writeEnabled = true; return; }
    if (c !== 0x20 && c !== 0x02) return;
    if (!this.writeEnabled) { this.bad('запись в SPI-флеш без разрешения'); return; }
    this.writeEnabled = false;
    if (c === 0x20 && this.command.length === 4) { this.spi.fill(0xFF, at & ~4095, (at & ~4095) + 4096); this.spiErased.push(at >> 12); }
    if (c === 0x02) this.command.slice(4).forEach((v, i) => { this.spi[(at & ~255) + (at + i & 255)] &= v; });
  }
  /** Байт туда и байт обратно по SPI. */
  exchange(b: number): number {
    if (!this.selected || !this.halted || this.setup.get(0x4001_3000) !== 0x344 || this.setup.get(0x4001_0800) !== 0xB4B4_4444) { this.bad('SPI не настроен'); return 0xFF; }
    this.command.push(b);
    const [c, x, y, z] = this.command, n = this.command.length;
    if (n === 1 && ![0xAB, 0x9F, 5, 3].includes(b)) this.spiWrites.push(b);
    if (c === 0x9F) return [0xFF, ...this.id][n - 1] ?? 0;
    if (c === 5) return n > 1 ? 0 : 0xFF;
    return c === 3 && n > 4 ? this.spi[(x << 16 | y << 8 | z) + n - 5 & this.spi.length - 1] : 0xFF;
  }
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
    if (this.held && a < 0xE000_0000) return this.bad('чтение памяти под сбросом');
    if (this.protect && (a < 0x0804_0000 || a >= 0x1FFF_0000 && a < 0x2000_0000)) return null;   // измерено на приборе со стоком
    if (a === 0xE004_2000) return 0x1309_0414;
    if (a >= 0x1FFF_F7E8 && a < 0x1FFF_F7F4) return 0x0403_0201 + (a & 0xF);
    if (a === 0x4001_300C) return this.answer;
    if (a >= 0x0800_0000 && a < 0x0804_0000) return this.word(a - 0x0800_0000);
    if (a === 0x4002_200C) return this.sr | (this.busy ? 1 : 0);
    if (a === 0x4002_2010) return this.cr | (this.locked ? 0x80 : 0) | (this.optionOpen ? 0x200 : 0);
    if (a === 0x4002_201C) return this.protect ? 2 : 0;
    if (a === 0x4002_2020) return this.writeProtect;
    if (a === 0xE000_ED00) return 0x412F_C231;
    if (a === 0x1FFF_F7E0) return this.ramKb << 16 | this.flashKb;
    if (a === 0xE000_EDF0) { const v = 0x1_0000 | (this.halted && !this.working ? 0x2_0000 : 0) | (this.wasReset ? 0x200_0000 : 0); this.wasReset = false; return v; }
    if (a === 0xE000_EDFC) return 0x0100_0000 | Number(this.vectorCatch);
    return this.bad(`чтение 0x${a.toString(16)}`);
  }
  write(a: number, v: number, halves: boolean): true | null {
    if (this.held && a < 0xE000_0000) return this.bad('запись в память под сбросом');
    if (this.working && a !== 0xE000_EDF0) return this.bad(`запись 0x${a.toString(16)}, пока работает программа в RAM`);
    if (a === 0xE000_EDF0 && (v & 3) === 3) this.reading = 0;
    if (a === 0xE000_EDF8) { this.data = v; return true; }
    if (a === 0xE000_EDF4) { if (!this.halted) return this.bad('регистры при работающем процессоре'); this.regs.set(v & 31, this.data); return true; }
    if (a === 0x4001_1010 || a === 0x4001_1014) { if (v !== 16) return this.bad('чужая ножка'); if (a === 0x4001_1010 && this.selected) this.spiDone(); this.selected = a === 0x4001_1014; this.command = []; return true; }
    if (a === 0x4001_300C) { this.answer = this.exchange(v); return true; }
    if ([0x4002_1018, 0x4001_1000, 0x4001_0800, 0x4001_3000].includes(a)) { this.setup.set(a, v); return true; }
    if (a === 0xE000_EDF0 && this.halted && (v & 3) === 1 && this.regs.has(15)) { this.exec!(this.regs); this.regs.clear(); this.reading = performance.now() + this.readMs; this.stopped = true; return true; }
    if (a === 0xE000_EDF0 && this.stopped && v & 1) return true;   // снова встал на том же bkpt
    if (a === 0x1FFF_F800) {
      if (!this.halted || !this.optionOpen || this.cr !== 0x10 || !this.optionsErased || !halves || this.busy) return this.bad('option bytes не по порядку');
      if ((v & 0xFFFF) === 0x5AA5 && !this.stubborn) {       // чип при этом стирает всю flash
        this.flash.fill(0xFF);
        this.unprotected = true;
        this.until = performance.now() + this.eraseMs;
      }
      this.optionsErased = false;
      return true;
    }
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
    } else if (a === 0x4002_2008) {
      if (this.locked) return this.bad('ключ option bytes при закрытом контроллере');
      if (!this.optionKey && v === 0x4567_0123) this.optionKey = true;
      else if (this.optionKey && v === 0xCDEF_89AB) this.optionOpen = true;
      else return this.bad('неверный ключ option bytes');
    } else if (a === 0x4002_200C) this.sr &= ~v;
    else if (a === 0x4002_2014) this.ar = v;
    else if (a === 0x4002_2010) {
      if (v & 0x80) { this.locked = true; this.key = false; return true; }
      if (this.locked) return this.bad('CR закрыт');
      this.cr = v & 0x3F;
      if (v === 0x44) {                                      // стирание всей flash
        if (!this.halted || this.busy || this.protect || this.writeProtect !== 0xFFFF_FFFF) return this.bad('стирание всей flash не по порядку');
        this.flash.fill(0xFF);
        this.until = performance.now() + this.eraseMs;
      }
      if (v & 0x20) {                                        // стирание option bytes
        if (!this.halted || !this.optionOpen || this.busy) return this.bad('стирание option bytes не по порядку');
        if (v & 0x40) { this.optionsErased = true; this.until = performance.now() + this.eraseMs; }
      }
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
      if (this.deafToSoft) return true;
      this.restart();
    } else return this.bad(`запись 0x${a.toString(16)}`);
    return true;
  }
  private fresh = true;                                      // после последнего сброса процессор пошёл сам
}

export type Fake = {
  chip: Chip;
  volts(v: number): Promise<unknown>;                        // постоянное напряжение на входе
  port: number;
  writes: number[];                                          // адреса, куда писала страница
  exchanges: number;                                         // сколько было обменов с памятью
  late: ((request: Buffer) => number) | null;                // то же, что fail, но обмен выполняется, теряется только ответ
  fail: ((request: Buffer) => number) | null;                // на каком обращении оборвать обмен, 0 = не обрывать, -1 = прибор молчит
  // Прошивки внутри ESP32: вшитая и загруженная. spoil: портить загружаемую, cut: оборвать следующий GET или POST на середине,
  // off: не отвечать, delay: сколько мс думать, fromDisk: пускать ли страницу с диска.
  store: { builtIn: Buffer | null; put: Buffer | null; spoil: boolean; cut: '' | 'GET' | 'POST'; off: boolean; delay: number; fromDisk: boolean };
  net: NetSim;                                               // Wi-Fi платы
  serve(q: IncomingMessage, r: ServerResponse): Promise<void>;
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
  chip.exec = regs => {
    const code = Array.from({ length: 6 }, (_, i) => frozen?.get(0x2000_0000 + i * 4)), from = regs.get(1)!, size = regs.get(2)!;
    if (String(code) !== String(kReader) || regs.get(0) !== 0x4001_3000 || regs.get(15) !== 0x2000_0000 || !(regs.get(16)! & 0x0100_0000) || from + size > 0x2000_C000)
      throw new Error('в RAM не та программа');
    for (let at = 0; at < size; at += 4) {
      let w = 0;
      for (let i = 0; i < 4 && at + i < size; i++) w |= chip.exchange(0xFF) << i * 8;
      frozen!.set(from + at, w >>> 0);
    }
  };
  let tar = 0, power = 0, grow = true, halves = false, sticky = false;

  async function transfer(d: Buffer): Promise<Buffer> {
    const total = d[2], words: number[] = [];
    let at = 3, done = 0;
    const stop = fake.fail?.(d) ?? 0;
    if (stop < 0 || chip.deaf) return reply(0, 7, []);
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
      if ((q === 0x0F || q === 0x0D) && tar >= 0x2000_0000 + chip.ramKb * 1024 && tar < 0x4000_0000) { sticky = true; return reply(done, 4, words); }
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

  const net = netSim();
  const store: Fake['store'] = { builtIn: null, put: null, spoil: false, cut: '', off: false, delay: 0, fromDisk: false };
  async function serve(q: IncomingMessage, r: ServerResponse) {
    if (!own) { r.destroy(); return; }                       // у wireless-esp8266-dap страницы нет
    if (q.url === '/') { r.setHeader('Content-Type', 'text/html; charset=utf-8'); r.end(readFileSync(resolve(import.meta.dirname, '../dist/scope.html'))); return; }
    if (net.away && net.away--) { r.destroy(); return; }
    if (q.url!.startsWith('/api/') && q.headers.origin && q.headers.origin !== `http://${q.headers.host}`) {   // сюда и странице с диска нельзя, даже с галочкой
      r.writeHead(403).end('The request is not from this page');
      return;
    }
    if (q.url === '/api/board' && q.method === 'POST') {
      for (let i = 0; sockets.size && i < 30; i++) await new Promise(ok => setTimeout(ok, 50));   // страница только что отключилась
      if (sockets.size) { r.writeHead(409).end('The scope is being controlled by another program'); return; }
      const parts: Buffer[] = [];
      for await (const d of q) parts.push(d);
      const all = Buffer.concat(parts), cut = store.cut === 'POST';
      if (cut) { store.cut = ''; if (net.mute) net.take(all); r.destroy(); return; }   // mute: файл дошёл целиком, потерян только ответ
      const why = net.take(all);
      r.writeHead(why ? 400 : 200).end(why ?? 'ok');
      return;
    }
    if (q.url === '/api/net' && q.method === 'POST') {
      const parts: Buffer[] = [];
      for await (const d of q) parts.push(d);
      const { ok, text } = net.hear(String(Buffer.concat(parts)), false);
      r.writeHead(ok ? 200 : 400, { 'Content-Type': ok ? 'application/json' : 'text/plain; charset=utf-8' }).end(text);
      return;
    }
    if (q.url !== '/firmware.bin') { r.writeHead(302, { Location: '/' }).end(); return; }
    if (store.delay) await new Promise(ok => setTimeout(ok, store.delay));
    if (store.off) { r.destroy(); return; }
    const from = q.headers.origin, disk = from === 'null' || from === 'file://', cut = store.cut === q.method;
    if (cut) store.cut = '';
    if (disk) r.setHeader('Access-Control-Allow-Origin', '*');
    if (from && !(disk ? store.fromDisk : from === `http://${q.headers.host}`)) { r.writeHead(403).end('The request is not from this page'); return; }
    if (q.method === 'POST') {
      const size = Number(q.headers['content-length']);      // размер плата проверяет до того, как стереть прежнюю
      if (size < 2048 || size > 256 * 1024) { r.writeHead(400).end('Not a scope firmware: wrong size'); return; }
      store.put = null;
      if (cut) { r.destroy(); return; }
      const parts: Buffer[] = [];
      for await (const d of q) parts.push(d);
      const all = Buffer.concat(parts);
      if (store.spoil) all[3000] ^= 1;
      store.put = all;
      r.end('ok');
      return;
    }
    if (!store.put && !store.builtIn) { r.writeHead(302, { Location: '/' }).end(); return; }   // так отвечает прошивка ESP32 из выпуска 0.3
    r.setHeader('Content-Type', 'application/octet-stream');
    if (cut) { r.write((store.put ?? store.builtIn!).subarray(0, 5000), () => r.destroy()); return; }
    if (store.put) r.end(store.put); else { r.setHeader('Content-Encoding', 'gzip'); r.end(gzipSync(store.builtIn!)); }
  }
  const server = createServer((q, r) => void serve(q, r).catch(() => r.destroy())), sockets = new Set<import('node:stream').Duplex>();
  server.on('upgrade', async (req, s) => {
    s.on('error', () => {});
    for (let i = 0; own && sockets.size && i < 20; i++) await new Promise(ok => setTimeout(ok, 50));   // своя прошивка ждёт, пока уйдёт прошлый
    const why = own && sockets.size ? 4001 : own && req.headers.origin === 'null' ? 4003 : 0;
    if (!why) sockets.add(s);
    s.on('close', () => { sockets.delete(s); if (own && !why) chip.reset(false); });   // wireless-esp8266-dap линию сброса не отпускает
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
          if (body[0] === 0x10 && body[2] & 0x80) chip.reset(!(body[1] & 0x80));
          const r = body[0] === 5 ? await transfer(body) : own && body[0] >= 0x80 ? await ownCommand(body)
            : own && body[0] === 0 ? Buffer.concat([Buffer.from([0, 12]), Buffer.from('open-dsoPro\0')]) : Buffer.from([body[0], body[0] === 2 ? 1 : 0]);
          s.write(Buffer.concat([r.length < 126 ? Buffer.from([0x82, r.length]) : Buffer.from([0x82, 126, r.length >> 8, r.length & 255]), r]));
        }).catch(e => { console.error('поддельный DAP:', e); s.destroy(); });
      }
    });
  });
  await new Promise<void>(ok => server.listen(port, '127.0.0.1', ok));
  const fake: Fake = {
    port: (server.address() as AddressInfo).port, chip, volts: v => mem!.run(`volts ${v}`), writes: [], exchanges: 0, late: null, fail: null, store, net, serve,
    hangUp() { for (const s of sockets) s.destroy(); },
    close() { server.close(); server.closeAllConnections(); for (const s of sockets) s.destroy(); sim?.kill(); },
  };
  return fake;
}

if (import.meta.main) {
  const fake = await start(process.argv[2] ?? 'sine', 3240, true);
  try { fake.store.builtIn = readFileSync(resolve(import.meta.dirname, '../../.pio/build/dsopro/firmware.bin')); } catch { console.log('Прошивки осциллографа нет: pio run -e dsopro'); }
  Object.assign(fake.net, { ssid: 'home', connected: true });
  createServer((q, r) => void fake.serve(q, r).catch(() => r.destroy())).listen(8080, '127.0.0.1');
  console.log('Страница: http://127.0.0.1:8080. Остановить: Ctrl+C');
}
