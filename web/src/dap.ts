// Связь с прибором через ESP32 с wireless-esp8266-dap. Один двоичный кадр WebSocket это одна команда CMSIS-DAP
// (стандартный набор команд отладчика), ответ приходит таким же кадром. Дальше ESP32 говорит с процессором по SWD.
// С нашей прошивкой ESP32 те же команды идут и по USB: usb.ts.
// Каждый обмен ждёт сеть, поэтому обращения к памяти собираются в один кадр.
import { t } from './lang.ts';

// halves: слово пишется двумя половинами по 16 бит, иначе внутренняя flash не принимает.
export type Op = { write: number; values: number[]; halves?: boolean } | { read: number; count: number };

const TAR = 0x05, DRW_WRITE = 0x0D, DRW_READ = 0x0F;        // регистры доступа к памяти: адрес, запись, чтение
const CSW = 0x01, kStay = 0x2300_0002, kGrow = 0x2300_0012, kHalves = 0x2300_0021;  // слова по 32 бита; адрес стоит на месте или растёт сам
const kMatchMask = 0x20, kMatchDrw = 0x1F, kMismatch = 0x10; // ESP32 сама перечитывает слово, пока оно не станет нужным
const kMatchTries = 100;                                     // несколько миллисекунд
const kBuffer = 1400, kFrame = 11;                           // отправленное вперёд должно влезть в буфер DAP, 1500 байт; 11 на заголовки
const kMostWords = 250;                                      // у DAP счётчик в один байт и буфер ответа 1200 байт
const kReadMemory = 0x80, kStream = 0x81, kUnsure = 0x80;      // команды своей прошивки ESP32, описаны в esp32/src/dap.hpp
const kOwnWords = 2000;                                      // её ответ не длиннее 8 КБ
const kRam = 0x2000_0000;
const kRefused: Record<number, () => string> = {                   // коды отказа нашей прошивки ESP32, esp32/src/server.cpp
  4001: () => t('dap.busy'),
  4003: () => t('dap.originRefused'),
};
const kNoTarget = 7;                                         // на проводах SWD тишина

const u32 = (v: number) => [v & 255, v >>> 8 & 255, v >>> 16 & 255, v >>> 24];

/** До платы не достучались или связь с ней пропала: прибор тут ни при чём. */
export class NoBoard extends Error {}
/** Плата на связи, но прибором через неё управляет кто-то другой. */
export class Taken extends Error {}
/** Обращение к памяти не прошло. ops: сколько операций из списка точно выполнено. */
export class TransferError extends Error {
  readonly ops: number;
  readonly silent: boolean;                                  // на проводах тишина: прибор выключен или не подключён
  constructor(ack: number, ops: number) {
    super(ack === kNoTarget ? t('dap.noTarget')
                            : t('dap.linkFailure', { code: ack }));
    this.ops = ops;
    this.silent = ack === kNoTarget;
  }
}

/** Чем команды доходят до ESP32: сообщение туда, сообщение обратно, по порядку. */
export interface Wire {
  readonly isOpen: boolean;
  send(bytes: Uint8Array<ArrayBuffer>): void;
  close(): void;
  onmessage: ((reply: Uint8Array) => void) | null;
  onclose: ((why?: string) => void) | null;                  // why: причина, если она известна
}

function openWeb(host: string, port: number): Promise<Wire> {
  return new Promise((ok, fail) => {
    const ws = new WebSocket(`ws://${host}:${port}/`);
    ws.binaryType = 'arraybuffer';
    const wire: Wire = {
      onmessage: null, onclose: null,
      get isOpen() { return ws.readyState === WebSocket.OPEN; },
      send: bytes => ws.send(bytes),
      close: () => ws.close(),
    };
    const timer = setTimeout(() => {
      fail(new NoBoard(t('dap.noReply')));
      ws.close();
    }, 5000);
    ws.onopen = () => { clearTimeout(timer); ok(wire); };
    ws.onmessage = e => wire.onmessage?.(new Uint8Array(e.data as ArrayBuffer));
    ws.onclose = e => {
      clearTimeout(timer);
      fail(new NoBoard(t('dap.noConnection')));
      wire.onclose?.(kRefused[e.code]?.());
    };
  });
}

export class Dap {
  exchanges = 0;                                             // для замера скорости
  onclose: (() => void) | null = null;
  private readonly wire: Wire;
  private readonly again: () => Promise<Wire>;
  private readonly waiting: { ok: (r: Uint8Array) => void; fail: (e: Error) => void }[] = [];   // ответы приходят по порядку
  private last: Promise<unknown> = Promise.resolve();        // операции идут строго по одной

  private torn = false;                                      // данные пришли целиком, но связь после них надо восстановить
  private lost = false;                                      // последний обмен не удался и связь ещё не восстановлена

  why: Error = new NoBoard(t('error.linkLost'));             // почему связи больше нет
  private own = false;                                       // на ESP32 наша прошивка: обмениваться можно реже

  private constructor(wire: Wire, again: () => Promise<Wire>) {
    this.wire = wire;
    this.again = again;
    wire.onmessage = reply => this.waiting.shift()?.ok(reply);
    wire.onclose = why => {
      if (why) this.why = why === t('dap.busy') || why === t('usb.gone') ? new Taken(why) : new NoBoard(why);
      for (const w of this.waiting.splice(0)) w.fail(this.why);
      this.onclose?.();
    };
  }

  static open(host: string, port = 3240): Promise<Dap> { return Dap.over(() => openWeb(host, port)); }
  /** connect: как соединиться. Понадобится ещё раз, если связь оборвётся в неудачный момент. */
  static async over(connect: () => Promise<Wire>): Promise<Dap> { return new Dap(await connect(), connect); }

  close() { this.wire.close(); }
  get isOpen() { return this.wire.isOpen; }

  /** Обмен с памятью прибора. Если прошлый кончился ошибкой, режим доступа мог остаться чужим: сначала восстановить связь. */
  private memory<T>(work: () => Promise<T>): Promise<T> {
    return this.exclusive(async () => {
      if (this.lost) await this.attach();
      this.lost = true;
      this.torn = false;
      const result = await work();
      this.lost = this.torn;
      return result;
    });
  }

  private exclusive<T>(work: () => Promise<T>): Promise<T> {
    const result = this.last.then(work);
    this.last = result.catch(() => {});
    return result;
  }

  private async send(...bytes: number[]): Promise<Uint8Array> {
    if (!this.isOpen) throw this.why;
    let timer;
    try {
      const reply = await new Promise<Uint8Array>((ok, fail) => {
        this.waiting.push({ ok, fail });
        timer = setTimeout(() => {
          fail(new NoBoard(t('dap.stoppedAnswering')));
          this.wire.close();                                 // опоздавший ответ достался бы следующей команде
        }, 5000);
        this.wire.send(new Uint8Array(bytes));
      });
      this.exchanges++;
      if (reply[0] !== bytes[0]) throw new Error(t('dap.wrongReply'));
      return reply;
    } finally {
      clearTimeout(timer);
    }
  }

  private async command(...bytes: number[]) {
    if ((await this.send(...bytes))[1] !== 0) throw new Error(t('dap.refused', { command: bytes[0] }));
  }

  private async register(request: number, value?: number): Promise<number> {
    const r = await this.send(0x05, 0, 1, request, ...(value === undefined ? [] : u32(value)));
    if (r[1] !== 1 || r[2] !== 1) throw new TransferError(r[2], 0);
    return value === undefined ? new DataView(r.buffer, r.byteOffset).getUint32(3, true) : 0;
  }

  /** Включить SWD. Процессор не останавливается и не сбрасывается. */
  async connect() {
    await this.hold(false);                                  // прошлая связь могла оборваться, пока прибор держали в сбросе
    const name = await this.exclusive(() => this.send(0x00, 9));
    this.own = new TextDecoder().decode(name.subarray(2, 2 + name[1])).startsWith('open-dsoPro');
    // wireless-esp8266-dap с 2 МГц и выше заданную частоту не держит, а работает без пауз: прибор тогда не отвечает.
    const speeds = this.own ? [5_000_000, 1_900_000, 1_000_000] : [1_900_000, 1_000_000];   // медленнее для длинных проводов
    for (const hz of speeds) {
      try {
        await this.start(hz);
        if (hz > 2_000_000) for (let i = 0; i < 2; i++) await this.memory(() => this.bulk(kRam, kOwnWords));   // выдерживают ли её провода
        return;
      } catch (e) {
        if (!(e instanceof TransferError) || hz === speeds.at(-1)) throw e;
      }
    }
  }

  /** Прижать линию сброса прибора к земле или отпустить. ESP32 с нашей прошивкой отпустит её и сама, если страница пропадёт, wireless-esp8266-dap нет. */
  hold(on: boolean) { return this.exclusive(async () => { await this.send(0x10, on ? 0 : 0x80, 0x80, ...u32(20_000)); }); }   // ответ это уровни ножек

  /** Связь оборвалась, пока прибор держали в сбросе: подключиться ещё раз и отпустить. false: не вышло. */
  async holdOffAgain(): Promise<boolean> {
    this.close();
    await new Promise(ok => setTimeout(ok, 1000));            // ESP32 работает с одной программой, дать ей заметить обрыв
    try {
      const again = await Dap.over(this.again);
      try { await again.hold(false); } finally { again.close(); }
      return true;
    } catch { return false; }
  }

  /** Подключиться, пока прибор в сбросе. Память ещё недоступна, только регистры отладки. Потом обязательно hold(false). */
  async connectHeld() {
    await this.hold(true);
    await this.start(1_000_000);
  }

  private start(hz: number) {
    return this.exclusive(async () => {
      if ((await this.send(0x02, 1))[1] !== 1) throw new Error(t('dap.noSwd'));
      await this.command(0x11, ...u32(hz));
      await this.command(0x04, 0, 100, 0, kMatchTries, 0);   // до 100 повторов, пока память занята
      await this.command(0x13, 0);
      await this.attach();
    });
  }

  private async attach() {
    // Переключение с JTAG на SWD: не меньше 50 единиц, код 0xE79E, снова единицы, затем нули.
    await this.command(0x12, 136, ...Array<number>(7).fill(255), 0x9E, 0xE7, ...Array<number>(7).fill(255), 0);
    await this.register(0x02);
    await this.register(0x00, 0x1E);                         // сбросить старые ошибки
    await this.register(0x08, 0);
    await this.register(0x04, 0x5000_0000);                  // питание отладочной части
    for (let i = 0; (await this.register(0x06) >>> 28 & 0xA) !== 0xA; i++)
      if (i === 20) throw new Error(t('dap.noDebugPower'));
    await this.register(kMatchMask, 3);
    await this.register(CSW, kGrow);
    this.lost = false;
  }

  private encode(ops: Op[]) {
    const bytes: number[] = [], ends: number[] = [];
    let transfers = 0, reads = 0;
    for (const op of ops) {
      const halves = 'write' in op && op.halves;
      if (halves) { bytes.push(CSW, ...u32(kHalves)); transfers++; }
      const at = 'read' in op ? op.read : op.write, count = 'read' in op ? op.count : op.values.length;
      for (let i = 0; i < count; i++) {
        const a = at + i * 4;
        if (!i || !(a & 0x3FF)) { bytes.push(TAR, ...u32(a)); transfers++; }   // сам адрес растёт только внутри 1 КБ
        if ('read' in op) { bytes.push(DRW_READ); reads++; } else bytes.push(DRW_WRITE, ...u32(op.values[i]));
        transfers++;
      }
      if (halves) { bytes.push(CSW, ...u32(kGrow)); transfers++; }
      ends.push(transfers);
    }
    if (transfers > 255 || reads > kMostWords) throw new Error(t('dap.tooLarge'));
    return { bytes, ends, transfers, reads };
  }

  private async bulk(address: number, count: number): Promise<Uint32Array> {
    const r = await this.send(kReadMemory, ...u32(address), count & 255, count >> 8), view = new DataView(r.buffer, r.byteOffset);
    if (r[1] !== 1 || view.getUint16(2, true) !== count) throw new TransferError(r[1], 0);
    return Uint32Array.from({ length: count }, (_, i) => view.getUint32(4 + i * 4, true));
  }

  /** То же, что stream, но куски забирает сама ESP32 и отдаёт по многу сразу. */
  private async ownStream(start: { transfers: number; bytes: number[] }, flag: number, count: number): Promise<Uint32Array[]> {
    const out: Uint32Array[] = [], request = () => this.send(kStream, ...u32(flag), count & 255, count >> 8);
    const begun = this.send(0x05, 0, start.transfers, ...start.bytes);
    let next = request(), errors = 0, moved = Date.now();    // вдогонку, не дожидаясь ответа
    next.catch(() => {});
    const b = await begun;
    if (b[1] !== start.transfers || b[2] !== 1) {
      await next;
      await this.attach().catch(() => {});
      throw new TransferError(b[2], 0);
    }
    for (;;) {
      const r = await next, [, chunks, ack, last] = r, view = new DataView(r.buffer, r.byteOffset + 4);
      for (let k = 0; k < chunks; k++) out.push(Uint32Array.from({ length: count }, (_, i) => view.getUint32((k * count + i) * 4, true)));
      if (chunks) { moved = Date.now(); errors = 0; }
      if (chunks && last === 2 && !(ack & kUnsure)) {         // забрано всё, даже если потом был сбой
        this.torn = ack !== 1;
        return out;
      }
      if (ack === 1) {
        if (Date.now() - moved > 15_000) throw new Error(t('dap.scopeSilent'));
      } else {
        if (ack & kUnsure || ++errors > 20) throw new TransferError(ack & ~kUnsure, 0);
        await this.attach();
      }
      next = request();
    }
  }

  /** Все операции одним обменом, по порядку. Возвращает прочитанные слова подряд. */
  run(...ops: Op[]): Promise<Uint32Array> {
    const { bytes, ends, transfers, reads } = this.encode(ops);
    return this.memory(async () => {
      const r = await this.send(0x05, 0, transfers, ...bytes);
      if (r[1] !== transfers || r[2] !== 1) {
        // Запись подтверждает только следующее обращение, поэтому последнее из прошедших не считаем.
        const error = new TransferError(r[2], ends.filter(e => e < r[1]).length);
        await this.attach().catch(() => {});
        throw error;
      }
      if (r.length < 3 + reads * 4) throw new Error(t('dap.shortReply'));
      const view = new DataView(r.buffer, r.byteOffset + 3);
      return Uint32Array.from({ length: reads }, (_, i) => view.getUint32(i * 4, true));
    });
  }

  /**
   * Начать с операций first и забрать поток кусков из памяти прибора. Слово flag: 0 = кусок не готов, 1 = готов, 2 = готов последний.
   * За ним count слов куска. Каждый запрос: дождаться 1 (для последнего 2), прочитать, записать 0. Если не дождался, ESP32 бросает
   * запрос до записи, поэтому их можно слать вперёд, не дожидаясь ответов. expect: сколько кусков ждём, если известно: тогда в конце
   * нет лишних запросов, каждый из которых ждал бы впустую несколько миллисекунд. Ошибка в нём ничего не портит.
   */
  stream(first: Op[], flag: number, count: number, expect = Infinity): Promise<Uint32Array[]> {
    const start = this.encode(first), rest: number[] = [];
    if (this.own) return this.memory(() => this.ownStream(start, flag, count));
    let total = 5;
    for (let i = 0, a = flag + 4; i < count; i++, a += 4) {
      if (!i || !(a & 0x3FF)) { rest.push(TAR, ...u32(a)); total++; }
      rest.push(DRW_READ);
      total++;
    }
    const untouched = total;                                 // до этого места прибор ещё не знает, что кусок забрали
    rest.push(TAR, ...u32(flag), DRW_WRITE, ...u32(0));
    total += 2;
    const request = (value: number) => [CSW, ...u32(kStay), TAR, ...u32(flag), DRW_READ, kMatchDrw, ...u32(value), CSW, ...u32(kGrow), ...rest];
    if (total > 255 || request(1).length + kFrame > kBuffer) throw new Error(t('dap.chunkTooLarge'));

    return this.memory(async () => {
      const out: Uint32Array[] = [], sent: { reply: Promise<Uint8Array>; size: number; value: number }[] = [];
      let done = false, broken = false, stays = false, errors = 0, moved = Date.now();
      const post = (transfers: number, bytes: number[], value: number) => {
        const reply = this.send(0x05, 0, transfers, ...bytes);
        reply.catch(() => {});                               // ошибку увидим, когда дойдёт очередь
        sent.push({ reply, size: bytes.length + kFrame, value });
      };
      post(start.transfers, start.bytes, 0);
      for (let begun = false; ;) {
        while (!done && !broken) {
          // Запрос мог прийти раньше куска и пропасть, поэтому считаем не номера, а сколько каких запросов ещё в пути.
          const value = out.length + sent.filter(r => r.value === 1).length < expect - 1 ? 1 : 2;
          if (value === 2 && sent.some(r => r.value === 2)) break;
          const bytes = request(value);
          if (sent.reduce((n, r) => n + r.size, bytes.length + kFrame) > kBuffer) break;
          post(total, bytes, value);
        }
        const next = sent.shift();
        if (!next) {
          if (broken) await this.attach(); else if (stays) await this.register(CSW, kGrow);
          if (done) return out;
          broken = stays = false;
          continue;
        }
        const r = await next.reply, view = new DataView(r.buffer, r.byteOffset + 3), [, passed, ack] = r;
        if (!begun) {
          begun = true;
          if (passed === start.transfers && ack === 1) continue;
          for (const s of sent) await s.reply;
          await this.attach().catch(() => {});
          throw new TransferError(ack, 0);
        }
        stays = false;
        if (passed === total && ack === 1) {
          done = next.value === 2;                           // само слово прочитано до ожидания и могло быть ещё нулём
          out.push(Uint32Array.from({ length: count }, (_, i) => view.getUint32(4 + i * 4, true)));
          moved = Date.now();
          errors = 0;
        } else if (ack & kMismatch) {
          stays = true;                                      // запрос брошен до того, как адрес снова стал расти
          const now = view.getUint32(0, true);
          if (now === 2) expect = out.length + 1;            // следующий уже последний
          else if (now === 1 && expect === out.length + 1) expect = Infinity;   // кусков больше, чем ждали
          if (Date.now() - moved > 15_000) throw new Error(t('dap.scopeSilent'));
        } else {
          if (!broken) errors++;                             // после ошибки память недоступна, и всё отправленное следом тоже вернётся ошибкой
          broken = true;                                     // дочитать отправленное, потом восстановить связь
          if (passed > untouched || errors > 20) throw new TransferError(ack, 0);
        }
      }
    });
  }

  /** Чтение любой длины. Повтор ничего не портит, поэтому случайный сбой не виден. */
  async read(address: number, count: number): Promise<Uint32Array> {
    const out = new Uint32Array(count);
    for (let done = 0; done < count;) {
      const n = Math.min(this.own ? kOwnWords : kMostWords, count - done), at = address + done * 4;
      out.set(await retry(() => this.own ? this.memory(() => this.bulk(at, n)) : this.run({ read: at, count: n })), done);
      done += n;
    }
    return out;
  }
}

export async function retry<T>(work: () => Promise<T>): Promise<T> {
  for (let left = 2; ; left--) {
    try { return await work(); } catch (e) { if (!left || !(e instanceof TransferError)) throw e; }
  }
}
