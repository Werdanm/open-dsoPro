// «Почтовый ящик» прошивки: команды, снимки экрана, кнопки. Устройство ящика описано в src/core/remote.hpp,
// то же самое на Python делает tools/scope.py.
import { type Dap, type Op, TransferError, retry } from './dap.ts';
import { type Frame, kColumns, parse } from './screen.ts';

const kRam = 0x2000_0000, kRamWords = 48 * 1024 / 4;
const kMagic = [0x4F73_6444, 0x3178_6F42], kCrash = 0x4853_5243;
const kTicks = 8, kCmd = 12, kArg = 16, kKeyMask = 20, kKeyMs = 24, kStage = 28, kFull = 32, kData = 60;   // смещения полей
const kHead = (kData - kFull) / 4, kDataWords = 640 / 4;
const kRunning = 8;                                          // board::Stage: запуск закончен
const kTicksPerMs = 120_000 / 4096;
const Cmd = { Info: 1, Shot: 2, Curve: 8 } as const;
const Kind = { Text: 1, OldPixels: 2, OldFill: 3, Picture: 8, Columns: 9 } as const;

export const kWidth = 320, kHeight = 240;
export const kKeys = ['acdc', 'up', 'menu', 'run', 'left', 'ok', 'right', 'auto', 'probe', 'down', 'trig', 'half'] as const;
export type Key = typeof kKeys[number];

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));

class BadShot extends Error {}

function join(parts: Uint8Array[]): Uint8Array {
  const all = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  parts.reduce((at, p) => { all.set(p, at); return at + p.length; }, 0);
  return all;
}

/** Поток Kind::Picture в точки RGB565. */
export function unpack(data: Uint8Array): Uint16Array {
  const screen = new Uint16Array(kWidth * kHeight), seen = new Uint8Array(screen.length);
  const bad = () => new BadShot('Снимок испорчен по дороге');
  const u16 = (i: number) => data[i] | data[i + 1] << 8;
  for (let at = 0; at < data.length;) {
    const x = u16(at), y = data[at + 2], w = u16(at + 3), h = data[at + 5], area = w * h;
    at += 6;
    if (at > data.length || !area || x + w > kWidth || y + h > kHeight) throw bad();
    for (let i = 0; i < area;) {
      if (at + 3 > data.length) throw bad();
      const n = data[at] || area - i, color = u16(at + 1);
      at += 3;
      if (i + n > area) throw bad();
      for (const end = i + n; i < end; i++) {
        const to = (y + Math.floor(i / w)) * kWidth + x + i % w;
        screen[to] = color;
        seen[to] = 1;
      }
    }
  }
  if (seen.includes(0)) throw new BadShot('Снимок пришёл не целиком');
  return screen;
}

export class Scope {
  readonly keys: Keys;
  private readonly dap: Dap;
  private readonly box: number;
  private curveParts = 4;                                    // кусков в прошлом ответе curve()

  private constructor(dap: Dap, box: number) {
    this.dap = dap;
    this.box = box;
    this.keys = new Keys(this);
  }

  static async find(dap: Dap): Promise<Scope> {
    for (let i = 0; i < 6; i++) {                            // сразу после включения ящика ещё нет
      const ram = await dap.read(kRam, kRamWords);
      const at = ram.findIndex((v, k) => v === kMagic[0] && ram[k + 1] === kMagic[1]);
      if (at >= 0) {
        const scope = new Scope(dap, kRam + at * 4);
        await scope.ready();
        return scope;
      }
      await sleep(500);
    }
    throw new Error('В памяти прибора нет ящика: прошита не open-dsoPro, она старая или упала при запуске');
  }

  private async ready() {
    if ((await this.dap.read(this.box + kData, 1))[0] === kCrash)
      throw new Error('Прошивка прибора упала. Не выключая его, запустите scope.py crash: он покажет причину');
    const first = await this.ticks();
    for (let i = 0; (await this.dap.read(this.box + kStage, 1))[0] < kRunning && await this.ticks() === first; i++) {
      if (i === 100) throw new Error('Прибор не закончил запуск. Где застрял, покажет scope.py crash');
      await sleep(100);
    }
    await this.drain();
  }

  async ticks() { return (await this.dap.read(this.box + kTicks, 1))[0]; }

  /** Пауза по часам прибора: он может быть занят дольше, чем кажется отсюда. */
  async wait(ms: number) {
    const start = await this.ticks();
    for (let seen = start, moved = Date.now(); ;) {
      const now = await this.ticks();
      if ((now - start >>> 0) >= ms * kTicksPerMs) return;
      if (now !== seen) { seen = now; moved = Date.now(); }
      else if (Date.now() - moved > 10_000) throw new Error('Прошивка не отвечает: часы прибора стоят');
      await sleep(5);
    }
  }

  /** Кнопки с ПК. Прибор обнуляет keyMs, когда увидел нажатие. */
  async setKeys(mask: number, ms: number) {
    await retry(() => this.dap.run({ write: this.box + kKeyMask, values: [mask, ms] }));
    for (const from = Date.now(); (await this.dap.read(this.box + kKeyMs, 1))[0];) {
      if (Date.now() - from > 10_000) throw new Error('Прибор не принимает нажатия');
      await sleep(5);
    }
  }

  /** Дочитать то, что осталось от прерванного ответа, иначе оно смешается со следующим. */
  private async drain() {
    await retry(() => this.dap.run({ write: this.box + kCmd, values: [0] }));
    for (let quiet = Date.now(); Date.now() - quiet < 300;) {
      const full = (await this.dap.read(this.box + kFull, 1))[0];
      if (full) {
        await retry(() => this.dap.run({ write: this.box + kFull, values: [0] }));
        if (full === 2) return;
        quiet = Date.now();
      }
      await sleep(5);
    }
  }

  /** Куски ответа. expect: сколько их будет, если известно. */
  private async ask(cmd: number, expect?: number): Promise<{ kind: number; y: number; data: Uint8Array }[]> {
    const taken: Op = { write: this.box + kFull, values: [0] };
    const parts = await this.dap.stream([taken, { write: this.box + kArg, values: [0] }, { write: this.box + kCmd, values: [cmd] }],
                                        this.box + kFull, kHead - 1 + kDataWords, expect);
    return parts.map(m => ({ kind: m[0], y: m[2], data: new Uint8Array(m.buffer, (kHead - 1) * 4, Math.min(m[5], kDataWords * 4)) }));
  }

  async info(): Promise<Map<string, string>> {
    let text = '';
    for (const { kind, data } of await this.ask(Cmd.Info, 1)) if (kind === Kind.Text) text += new TextDecoder().decode(data);
    return new Map(text.trim().split('\n').map(line => line.split('=', 2) as [string, string]));
  }

  /** Экран прибора: 320×240 точек RGB565 по строкам. */
  async shot(): Promise<Uint16Array> {
    for (let left = 2; ; left--) {
      try {
        const parts: Uint8Array[] = [];
        for (const { kind, data } of await this.ask(Cmd.Shot)) {
          if (kind === Kind.OldPixels || kind === Kind.OldFill) throw new Error('Прошивка в приборе старая и отдаёт снимки несжатыми: прошейте свежую');
          if (kind === Kind.Picture) parts.push(data);
        }
        return unpack(join(parts));
      } catch (e) {
        if (!left || !(e instanceof TransferError || e instanceof BadShot)) throw e;
        await this.drain();
      }
    }
  }

  /**
   * Из чего сейчас состоит экран: захват при этом не останавливается. 'shot' = открыто меню или картинка, нужен снимок,
   * 'old' = прошивка так не умеет.
   */
  async curve(): Promise<Frame | 'shot' | 'old'> {
    for (let left = 2; ; left--) {
      try {
        const parts = await this.ask(Cmd.Curve, this.curveParts);
        this.curveParts = parts.length;
        const text = join(parts.filter(p => p.kind === Kind.Text).map(p => p.data));
        if (!text.length) return 'old';
        const columns = (y: number) => new Uint16Array(join(parts.filter(p => p.kind === Kind.Columns && p.y === y).map(p => p.data)).buffer);
        const beam = columns(0), ref = columns(1), frame = parse(text, beam, ref.length ? ref : null);
        if (frame.fields.get('drawn') === '0') return 'shot';
        if (beam.length !== kColumns * 2 || ref.length && ref.length !== beam.length || !frame.fields.has('end')) throw new BadShot('Кривая пришла не целиком');
        return frame;
      } catch (e) {
        if (!left || !(e instanceof TransferError || e instanceof BadShot)) throw e;
        await this.drain();
      }
    }
  }
}

/**
 * Кнопки, которые держат на странице. Нажатия стоят в очереди: пока прибор отдаёт снимок, он кнопок не видит,
 * и короткое нажатие пропало бы.
 */
export class Keys {
  onerror: (e: Error) => void = () => {};
  private readonly scope: Scope;
  private readonly queue: number[] = [];
  private mask = 0;
  private pumping = false;
  private heldSince = 0;                                     // когда прибор увидел последнее изменение
  private refreshed = 0;
  private long = false;                                      // прибор уже знает, что нажатие долгое

  constructor(scope: Scope) { this.scope = scope; }

  down(key: Key) { this.change(this.mask | 1 << kKeys.indexOf(key)); }
  up(key: Key) { this.change(this.mask & ~(1 << kKeys.indexOf(key))); }
  releaseAll() { this.change(0); }

  /** Можно ли снимать экран. Снимок посреди короткого нажатия растянул бы его до долгого. */
  get quiet() { return !this.pumping || !this.queue.length && this.long; }

  private change(mask: number) {
    if (mask === this.mask) return;
    this.mask = mask;
    this.long = false;
    this.queue.push(mask);
    if (!this.pumping) void this.pump();
  }

  private async pump() {
    this.pumping = true;
    try {
      while (this.queue.length || this.mask) {
        const next = this.queue.shift();
        if (next && this.queue[0] === 0) {                   // уже отпустили: длину короткого нажатия отмеряет прибор
          this.queue.shift();
          await this.scope.setKeys(next, 80);
          await this.scope.wait(160);
        } else if (next !== undefined) {
          await this.scope.setKeys(next, next ? 500 : 1);    // сеть запнулась: прибор отпустит раньше, чем сочтёт нажатие долгим
          this.heldSince = this.refreshed = Date.now();
          await this.scope.wait(80);
        } else {
          await sleep(10);
          if (!this.queue.length) await this.hold();
        }
      }
    } catch (e) {
      this.queue.length = this.mask = 0;
      this.onerror(e as Error);
    } finally {
      this.pumping = false;
    }
  }

  /** Продлить удержание. Долгому хватает 2 с: снимок в это время не даёт прибору увидеть продление. */
  private async hold() {
    if (Date.now() - this.refreshed < 150) return;
    const long = Date.now() - this.heldSince > 1000, mask = this.mask;
    this.refreshed = Date.now();
    await this.scope.setKeys(mask, long ? 2000 : 500);
    if (mask === this.mask) this.long = long;
  }
}
