// «Почтовый ящик» прошивки: команды, снимки экрана, кнопки. Устройство ящика описано в src/core/remote.hpp,
// то же самое на Python делает tools/scope.py.
import { type Dap, type Op, TransferError, retry } from './dap.ts';
import { crc32 } from './flash.ts';
import { type Frame, kColumns, parse } from './screen.ts';
import { t } from './lang.ts';

const kRam = 0x2000_0000, kRamWords = 48 * 1024 / 4;
const kMagic = [0x4F73_6444, 0x3178_6F42], kCrash = 0x4853_5243;
const kTicks = 8, kCmd = 12, kArg = 16, kKeyMask = 20, kKeyMs = 24, kStage = 28, kFull = 32, kData = 60;   // смещения полей
const kHead = (kData - kFull) / 4, kDataWords = 640 / 4;
const kRunning = 8;                                          // board::Stage: запуск закончен
const kTicksPerMs = 120_000 / 4096;
const Cmd = { Info: 1, Shot: 2, Files: 5, Get: 6, Curve: 8, Delete: 9, Calibrate: 11 } as const;
const Kind = { Text: 1, OldPixels: 2, OldFill: 3, Bytes: 5, Picture: 8, Columns: 9 } as const;

export const kWidth = 320, kHeight = 240;
export const kKeys = ['acdc', 'up', 'menu', 'run', 'left', 'ok', 'right', 'auto', 'probe', 'down', 'trig', 'half'] as const;
export type Key = typeof kKeys[number];

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));

class BadShot extends Error {}                                // пришло не всё, стоит спросить ещё раз

export type StoredFile = { number: number; ext: 'png' | 'gz'; size: number; crc?: number };   // crc не говорит только старая прошивка
/** Поправки вольт: пять ступеней и щуп X10, 0,1%. uv: микровольт на код без поправок. reading: замер на ступени, пока он идёт. */
export type Calibration = { trims: number[]; uv: number[]; x10: number; zero: string; error?: string;
  reading?: { gain: number; seen: number; codes: number; min: number; max: number } };
const fileKey = (f: StoredFile) => f.number << 2 | (f.ext === 'png' ? 1 : 2);   // fileKey и FileKind в src/core/files.hpp

function join(parts: Uint8Array[]): Uint8Array<ArrayBuffer> {
  const all = new Uint8Array(parts.reduce((n, p) => n + p.length, 0));
  parts.reduce((at, p) => { all.set(p, at); return at + p.length; }, 0);
  return all;
}

/** Поток Kind::Picture в точки RGB565. */
export function unpack(data: Uint8Array): Uint16Array {
  const screen = new Uint16Array(kWidth * kHeight), seen = new Uint8Array(screen.length);
  const bad = () => new BadShot(t('scope.shotCorrupted'));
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
  if (seen.includes(0)) throw new BadShot(t('scope.shotIncomplete'));
  return screen;
}

export class Scope {
  readonly keys: Keys;
  private readonly dap: Dap;
  private readonly box: number;
  private last: Promise<unknown> = Promise.resolve();        // команды прибору идут по одной, вместе с повторами после сбоя
  private stopped = false;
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
    throw new Error(t('scope.noMailbox'));
  }

  private async ready() {
    if ((await this.dap.read(this.box + kData, 1))[0] === kCrash)
      throw new Error(t('scope.crashed'));
    // RAM переживает сброс, и ящик мог остаться от прошлой прошивки. Живая прошивка двигает часы.
    const first = await this.ticks();
    for (const from = Date.now(); await this.ticks() === first; await sleep(50)) {
      if ((await this.dap.read(this.box + kStage, 1))[0] < kRunning) {
        if (Date.now() - from > 10_000) throw new Error(t('scope.notStarted'));
      } else if (Date.now() - from > 5000) throw new Error(t('scope.clockStopped'));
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
      else if (Date.now() - moved > 10_000) throw new Error(t('scope.notResponding'));
      await sleep(5);
    }
  }

  /** Кнопки с ПК. Прибор обнуляет keyMs, когда увидел нажатие. */
  async setKeys(mask: number, ms: number) {
    await retry(() => this.dap.run({ write: this.box + kKeyMask, values: [mask, ms] }));
    for (const from = Date.now(); (await this.dap.read(this.box + kKeyMs, 1))[0];) {
      if (Date.now() - from > 10_000) throw new Error(t('scope.keysRefused'));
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
  private async ask(cmd: number, expect?: number, arg = 0, data: number[] = []): Promise<{ kind: number; x: number; y: number; data: Uint8Array }[]> {
    const taken: Op = { write: this.box + kFull, values: [0] };
    const parts = await this.dap.stream([taken, ...data.length ? [{ write: this.box + kData, values: data }] : [], { write: this.box + kArg, values: [arg] }, { write: this.box + kCmd, values: [cmd] }],
                                        this.box + kFull, kHead - 1 + kDataWords, expect);
    return parts.map(m => ({ kind: m[0], x: m[1], y: m[2], data: new Uint8Array(m.buffer, (kHead - 1) * 4, Math.min(m[5], kDataWords * 4)) }));
  }

  /** Одна команда целиком. После сбоя связи повторяем её до трёх раз: work знает, какая это попытка. */
  private command<T>(work: (attempt: number) => Promise<T>): Promise<T> {
    const result = this.last.then(async () => {
      if (this.stopped) throw new Error(t('scope.busyUpdating'));
      for (let attempt = 0; ; attempt++) {
        try { return await work(attempt); } catch (e) {
          if (attempt === 2 || !(e instanceof TransferError || e instanceof BadShot)) throw e;
          await this.drain();
        }
      }
    });
    this.last = result.catch(() => {});
    return result;
  }

  /** Больше не давать прибору команд и дождаться конца начатой. */
  async stop() {
    this.stopped = true;
    while (!this.keys.quiet) await sleep(10);
    await this.last;
  }

  private async words(cmd: number, expect?: number, arg = 0, data: number[] = []): Promise<Map<string, string>> {
    const parts = await this.ask(cmd, expect, arg, data), text = new TextDecoder().decode(join(parts.filter(p => p.kind === Kind.Text).map(p => p.data)));
    return new Map(text.split('\n').filter(Boolean).map(line => line.split('=', 2) as [string, string]));
  }

  info() { return this.command(() => this.words(Cmd.Info, 1)); }

  /** Поправки и, если велено, дело. Все дела можно повторять: после сбоя связи так и будет. null: прошивка старая и этого не умеет. */
  calibration(what?: 'end' | 'zero' | { gain: number } | { write: readonly number[] }): Promise<Calibration | null> {
    const arg = !what ? 0 : what === 'end' ? 1 : what === 'zero' ? 3 : 'gain' in what ? 8 + what.gain : 2;
    const data = typeof what === 'object' && 'write' in what ? what.write.map(v => v >>> 0) : [];
    return this.command(async () => {
      const r = await this.words(Cmd.Calibrate, 1, arg, data), n = (name: string) => Number(r.get(name));
      if (!r.has('probe')) return null;
      return { trims: [0, 1, 2, 3, 4].map(i => n(`v${i}`)).concat(n('probe')), uv: [0, 1, 2, 3, 4].map(i => n(`u${i}`)), x10: n('x10'),
               zero: r.get('zero')!, error: r.get('error'),
               reading: n('gain') < 0 ? undefined : { gain: n('gain'), seen: n('seen'), codes: n('mean_q8') / 256, min: n('min'), max: n('max') } };
    });
  }

  /** Файлы на приборе, новые первыми. free: свободно килобайт, старая прошивка этого не говорит. */
  files(): Promise<{ list: StoredFile[]; free: number | null }> {
    return this.command(async () => {
      const list: StoredFile[] = [];
      let free: number | null = null;
      for (const [name, value] of await this.words(Cmd.Files)) {
        const m = /^(\d+)\.(png|gz)$/.exec(name);
        if (m) list.push({ number: +m[1], ext: m[2] as StoredFile['ext'], size: +value });
        else if (name.endsWith('.crc') && list.length && name === `${list.at(-1)!.number}.${list.at(-1)!.ext}.crc`) list.at(-1)!.crc = +value;
        else if (name === 'free') free = +value;
      }
      return { list, free };
    });
  }

  file(f: StoredFile): Promise<Uint8Array<ArrayBuffer>> {
    return this.command(async () => {
      const parts = (await this.ask(Cmd.Get, undefined, fileKey(f))).filter(p => p.kind === Kind.Bytes);
      if (!parts.length) throw new Error(t('scope.fileGoneOrDamaged', { number: f.number, ext: f.ext }));
      const all = join(parts.map(p => p.data));
      let at = 0;
      for (const p of parts) { if (p.x !== at) throw new BadShot(t('scope.filePieceLost')); at += p.data.length; }
      if (at !== parts[0].y) throw new BadShot(t('scope.fileIncomplete'));
      if (f.crc !== undefined && crc32(all) !== f.crc) throw new Error(t('scope.fileReplaced', { number: f.number }));
      return all;
    });
  }

  remove(f: StoredFile): Promise<void> {
    return this.command(async attempt => {
      const reply = await this.words(Cmd.Delete, 1, fileKey(f), [f.crc ?? 0]), why = reply.get('error');
      if (reply.has('deleted') || (why === 'missing' || why === 'changed') && attempt) return;   // удалила прошлая попытка, ответ потерялся
      throw new Error(why === 'roll' ? t('scope.rollMode')
        : why === 'changed' ? t('scope.fileReplacedKept', { number: f.number })
        : why === 'missing' ? t('scope.fileGone', { number: f.number, ext: f.ext })
        : why ? t('scope.deleteFailed', { number: f.number, ext: f.ext }) : t('scope.oldNoDelete'));
    });
  }

  /** Экран прибора: 320×240 точек RGB565 по строкам. */
  shot(): Promise<Uint16Array> {
    return this.command(async () => {
      const parts = await this.ask(Cmd.Shot);
      if (parts.some(p => p.kind === Kind.OldPixels || p.kind === Kind.OldFill)) throw new Error(t('scope.oldUncompressed'));
      return unpack(join(parts.filter(p => p.kind === Kind.Picture).map(p => p.data)));
    });
  }

  /**
   * Из чего сейчас состоит экран: захват при этом не останавливается. 'shot' = открыто меню или картинка, нужен снимок,
   * 'old' = прошивка так не умеет.
   */
  curve(): Promise<Frame | 'shot' | 'old'> {
    return this.command(async () => {
      const parts = await this.ask(Cmd.Curve, this.curveParts);
      this.curveParts = parts.length;
      const text = join(parts.filter(p => p.kind === Kind.Text).map(p => p.data));
      if (!text.length) return 'old';
      const columns = (y: number) => new Uint16Array(join(parts.filter(p => p.kind === Kind.Columns && p.y === y).map(p => p.data)).buffer);
      const beam = columns(0), ref = columns(1), frame = parse(text, beam, ref.length ? ref : null);
      if (frame.fields.get('drawn') === '0') return 'shot';
      if (beam.length !== kColumns * 2 || ref.length && ref.length !== beam.length || !frame.fields.has('end')) throw new BadShot(t('scope.curveIncomplete'));
      return frame;
    });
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
