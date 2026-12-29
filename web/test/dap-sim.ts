// Вместо ESP32: принимает от страницы команды CMSIS-DAP и отдаёт обращения к памяти симулятору прибора (src/sim/debugger.cpp).
// Посмотреть страницу без платы: npm run sim, затем адрес 127.0.0.1.
import { spawn } from 'node:child_process';
import { createHash } from 'node:crypto';
import { createServer } from 'node:http';
import { connect, type AddressInfo, type Socket } from 'node:net';
import { resolve } from 'node:path';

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

export type Fake = {
  port: number;
  writes: number[];                                          // адреса, куда писала страница
  fail: ((request: Buffer) => number) | null;                // на каком обращении оборвать обмен, 0 = не обрывать, -1 = прибор молчит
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

export async function start(signal = 'sine', port = 0): Promise<Fake> {
  const simPort = 20_000 + Math.floor(Math.random() * 20_000);
  const sim = spawn(kSim, ['--signal', signal, '--remote', String(simPort), '--realtime', '1'], { stdio: 'ignore' });
  const mem = new Memory(await dial(simPort));
  let tar = 0, power = 0, grow = true;

  async function transfer(d: Buffer): Promise<Buffer> {
    const total = d[2], words: number[] = [];
    let at = 3, done = 0;
    const stop = fake.fail?.(d) ?? 0;
    if (stop < 0) return reply(0, 7, []);
    const list: { q: number; v: number }[] = [];
    while (list.length < total) {
      const q = d[at++];
      const value = !(q & 2) || (q & 0x10) !== 0;
      list.push({ q, v: value ? d.readUInt32LE(at) : 0 });
      if (value) at += 4;
    }
    while (done < total) {
      if (stop && done === stop) return reply(done, 4, words);
      const { q, v } = list[done];
      let n = 1;
      if (q === 0x0F || q === 0x0D) while (done + n < total && list[done + n].q === q && done + n !== stop) n++;   // подряд одним обращением
      const next = tar + n * 4;
      if (q === 0x01) grow = v === 0x2300_0012;
      else if (q === 0x1F) {
        if (grow) throw new Error('ожидание с растущим адресом');
        for (const from = performance.now(); ((await mem.read(tar, 1))[0] & 3) !== v;) if (performance.now() - from > 4) return reply(done, 0x11, words);
      } else if (q === 0x05) tar = v;
      else if (q === 0x04) power = (v | 0xA000_0000) >>> 0;
      else if (q === 0x02) words.push(0x1BA0_1477);
      else if (q === 0x06) words.push(power);
      else if (q === 0x0F || q === 0x0D) {
        if (!grow && n > 1) throw new Error('адрес не растёт, а читается подряд');
        if (tar >>> 10 !== next - 4 >>> 10) throw new Error('адрес перешёл границу 1 КБ, настоящий процессор вернулся бы к её началу');
        if (q === 0x0F) words.push(...await mem.read(tar, n));
        else { fake.writes.push(tar); await mem.write(tar, list.slice(done, done + n).map(x => x.v)); }
        if (grow) tar = next;
      }
      done += n;
    }
    return reply(done, 1, words);
  }
  function reply(done: number, ack: number, words: number[]) {
    const out = Buffer.alloc(3 + words.length * 4);
    out.set([5, done, ack]);
    words.forEach((w, i) => out.writeUInt32LE(w >>> 0, 3 + i * 4));
    if (out.length > 1196) throw new Error('ответ не помещается в буфер DAP');
    return out;
  }

  const server = createServer();
  server.on('upgrade', (req, s) => {
    const key = createHash('sha1').update(req.headers['sec-websocket-key'] + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest('base64');
    s.write(`HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: ${key}\r\n\r\n`);
    s.on('error', () => {});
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
          const r = body[0] === 5 ? await transfer(body) : Buffer.from([body[0], body[0] === 2 ? 1 : 0]);
          s.write(Buffer.concat([r.length < 126 ? Buffer.from([0x82, r.length]) : Buffer.from([0x82, 126, r.length >> 8, r.length & 255]), r]));
        }).catch(e => { console.error('поддельный DAP:', e); s.destroy(); });
      }
    });
  });
  await new Promise<void>(ok => server.listen(port, '127.0.0.1', ok));
  const fake: Fake = {
    port: (server.address() as AddressInfo).port, writes: [], fail: null,
    close() { server.close(); server.closeAllConnections(); sim.kill(); },
  };
  return fake;
}

if (import.meta.main) {
  await start(process.argv[2] ?? 'sine', 3240);
  console.log('Симулятор ждёт страницу dist/scope.html, адрес 127.0.0.1. Остановить: Ctrl+C');
}
