// Связь с прибором через ESP32 с wireless-esp8266-dap. Один двоичный кадр WebSocket это одна команда CMSIS-DAP
// (стандартный набор команд отладчика), ответ приходит таким же кадром. Дальше ESP32 говорит с процессором по SWD.
// Каждый обмен ждёт сеть, поэтому обращения к памяти собираются в один кадр.

export type Op = { write: number; values: number[] } | { read: number; count: number };

const TAR = 0x05, DRW_WRITE = 0x0D, DRW_READ = 0x0F;        // регистры доступа к памяти: адрес, запись, чтение
const CSW = 0x01, kStay = 0x2300_0002, kGrow = 0x2300_0012;  // слова по 32 бита; адрес стоит на месте или растёт сам
const kMatchMask = 0x20, kMatchDrw = 0x1F, kMismatch = 0x10; // ESP32 сама перечитывает слово, пока оно не станет нужным
const kMatchTries = 100;                                     // несколько миллисекунд
const kAhead = 6;                                            // запросов вперёд: все вместе должны влезть в буфер DAP, 1500 байт
const kMostWords = 250;                                      // у DAP счётчик в один байт и буфер ответа 1200 байт
const kNoTarget = 7;                                         // на проводах SWD тишина

const u32 = (v: number) => [v & 255, v >>> 8 & 255, v >>> 16 & 255, v >>> 24];

/** Обращение к памяти не прошло. ops: сколько операций из списка точно выполнено. */
export class TransferError extends Error {
  readonly ops: number;
  constructor(ack: number, ops: number) {
    super(ack === kNoTarget ? 'ESP32 отвечает, а прибор нет: он выключен или отошёл провод SWDIO, SWCLK или GND'
                            : `Сбой связи ESP32 с прибором, код ${ack}`);
    this.ops = ops;
  }
}

export class Dap {
  exchanges = 0;                                             // для замера скорости
  onclose: (() => void) | null = null;
  private readonly ws: WebSocket;
  private readonly waiting: { ok: (r: Uint8Array) => void; fail: (e: Error) => void }[] = [];   // ответы приходят по порядку
  private last: Promise<unknown> = Promise.resolve();        // операции идут строго по одной

  private constructor(ws: WebSocket) { this.ws = ws; }

  static open(host: string, port = 3240): Promise<Dap> {
    return new Promise((ok, fail) => {
      const ws = new WebSocket(`ws://${host}:${port}/`), dap = new Dap(ws);
      ws.binaryType = 'arraybuffer';
      const timer = setTimeout(() => {
        fail(new Error('ESP32 не ответила. Проверьте адрес, вместо имени можно вписать IP. Другая программа не должна держать отладчик'));
        ws.close();
      }, 5000);
      ws.onopen = () => { clearTimeout(timer); ok(dap); };
      ws.onmessage = e => dap.waiting.shift()?.ok(new Uint8Array(e.data as ArrayBuffer));
      ws.onclose = () => {
        clearTimeout(timer);
        fail(new Error('Нет соединения с ESP32: неверный адрес или браузер запретил доступ к локальной сети'));
        for (const w of dap.waiting.splice(0)) w.fail(new Error('Соединение с ESP32 оборвалось'));
        dap.onclose?.();
      };
    });
  }

  close() { this.ws.close(); }
  get isOpen() { return this.ws.readyState === WebSocket.OPEN; }

  private exclusive<T>(work: () => Promise<T>): Promise<T> {
    const result = this.last.then(work);
    this.last = result.catch(() => {});
    return result;
  }

  private async send(...bytes: number[]): Promise<Uint8Array> {
    if (!this.isOpen) throw new Error('Соединение с ESP32 закрыто');
    let timer;
    try {
      const reply = await new Promise<Uint8Array>((ok, fail) => {
        this.waiting.push({ ok, fail });
        timer = setTimeout(() => {
          fail(new Error('ESP32 перестала отвечать'));
          this.ws.close();                                   // опоздавший ответ достался бы следующей команде
        }, 5000);
        this.ws.send(new Uint8Array(bytes));
      });
      this.exchanges++;
      if (reply[0] !== bytes[0]) throw new Error('ESP32 ответила не на ту команду');
      return reply;
    } finally {
      clearTimeout(timer);
    }
  }

  private async command(...bytes: number[]) {
    if ((await this.send(...bytes))[1] !== 0) throw new Error(`Отладчик отказал в команде ${bytes[0]}`);
  }

  private async register(request: number, value?: number): Promise<number> {
    const r = await this.send(0x05, 0, 1, request, ...(value === undefined ? [] : u32(value)));
    if (r[1] !== 1 || r[2] !== 1) throw new TransferError(r[2], 0);
    return value === undefined ? new DataView(r.buffer, r.byteOffset).getUint32(3, true) : 0;
  }

  /** Включить SWD. Процессор не останавливается и не сбрасывается. */
  async connect() {
    // С 2 МГц и выше этот DAP заданную частоту не держит, а работает без пауз: прибор тогда не отвечает.
    try { await this.start(1_900_000); } catch (e) {
      if (!(e instanceof TransferError)) throw e;
      await this.start(1_000_000);                           // длинные провода
    }
  }

  private start(hz: number) {
    return this.exclusive(async () => {
      if ((await this.send(0x02, 1))[1] !== 1) throw new Error('Отладчик не включил SWD');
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
      if (i === 20) throw new Error('Отладочная часть процессора не включилась');
    await this.register(kMatchMask, 3);
    await this.register(CSW, kGrow);
  }

  /** Все операции одним обменом, по порядку. Возвращает прочитанные слова подряд. */
  run(...ops: Op[]): Promise<Uint32Array> {
    const bytes: number[] = [], ends: number[] = [];
    let transfers = 0, reads = 0;
    for (const op of ops) {
      const at = 'read' in op ? op.read : op.write, count = 'read' in op ? op.count : op.values.length;
      for (let i = 0; i < count; i++) {
        const a = at + i * 4;
        if (!i || !(a & 0x3FF)) { bytes.push(TAR, ...u32(a)); transfers++; }   // сам адрес растёт только внутри 1 КБ
        if ('read' in op) { bytes.push(DRW_READ); reads++; } else bytes.push(DRW_WRITE, ...u32(op.values[i]));
        transfers++;
      }
      ends.push(transfers);
    }
    if (transfers > 255 || reads > kMostWords) throw new Error('Слишком большой обмен');
    return this.exclusive(async () => {
      const r = await this.send(0x05, 0, transfers, ...bytes);
      if (r[1] !== transfers || r[2] !== 1) {
        // Запись подтверждает только следующее обращение, поэтому последнее из прошедших не считаем.
        const error = new TransferError(r[2], ends.filter(e => e < r[1]).length);
        await this.attach().catch(() => {});
        throw error;
      }
      if (r.length < 3 + reads * 4) throw new Error('Ответ ESP32 пришёл не целиком');
      const view = new DataView(r.buffer, r.byteOffset + 3);
      return Uint32Array.from({ length: reads }, (_, i) => view.getUint32(i * 4, true));
    });
  }

  /**
   * Поток кусков из памяти прибора. Слово flag: 0 = кусок не готов, 1 = готов, 2 = готов последний. За ним count слов куска.
   * Каждый запрос: дождаться 1, прочитать, записать 0. Если не дождался, ESP32 бросает запрос до записи, поэтому
   * их можно слать вперёд, не дожидаясь ответов. Последний кусок остаётся непрочитанным.
   */
  stream(flag: number, count: number): Promise<Uint32Array[]> {
    const bytes = [CSW, ...u32(kStay), TAR, ...u32(flag), DRW_READ, kMatchDrw, ...u32(1), CSW, ...u32(kGrow)];
    let total = 5;
    for (let i = 0, a = flag + 4; i < count; i++, a += 4) {
      if (!i || !(a & 0x3FF)) { bytes.push(TAR, ...u32(a)); total++; }
      bytes.push(DRW_READ);
      total++;
    }
    const untouched = total;                                 // до этого места прибор ещё не знает, что кусок забрали
    bytes.push(TAR, ...u32(flag), DRW_WRITE, ...u32(0));
    total += 2;
    if (total > 255 || kAhead * (bytes.length + 11) > 1400) throw new Error('Слишком большой кусок');

    return this.exclusive(async () => {
      const out: Uint32Array[] = [], sent: Promise<Uint8Array>[] = [];
      let last = false, broken = false, errors = 0, moved = Date.now();
      for (;;) {
        while (!last && !broken && sent.length < kAhead) {
          const p = this.send(0x05, 0, total, ...bytes);
          p.catch(() => {});                                 // ошибку увидим, когда дойдёт очередь
          sent.push(p);
        }
        const next = sent.shift();
        if (!next) {
          await this.attach();
          if (last) return out;
          broken = false;
          continue;
        }
        const r = await next, view = new DataView(r.buffer, r.byteOffset + 3), [, done, ack] = r;
        if (done === total && ack === 1) {
          out.push(Uint32Array.from({ length: count }, (_, i) => view.getUint32(4 + i * 4, true)));
          moved = Date.now();
          errors = 0;
        } else if (ack & kMismatch) {
          last ||= view.getUint32(0, true) === 2;
          if (Date.now() - moved > 15_000) throw new Error('Прибор не ответил');
        } else {
          broken = true;                                     // дочитать отправленное, потом восстановить связь
          if (done > untouched || ++errors > 20) throw new TransferError(ack, 0);
        }
      }
    });
  }

  /** Чтение любой длины. Повтор ничего не портит, поэтому случайный сбой не виден. */
  async read(address: number, count: number): Promise<Uint32Array> {
    const out = new Uint32Array(count);
    for (let done = 0; done < count;) {
      const n = Math.min(kMostWords, count - done);
      out.set(await retry(() => this.run({ read: address + done * 4, count: n })), done);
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
