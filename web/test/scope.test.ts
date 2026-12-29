// Код страницы против настоящей прошивки в симуляторе. Сначала собрать его: pio run -s -e sim
import assert from 'node:assert/strict';
import { describe, test } from 'node:test';
import { gunzipSync } from 'node:zlib';
import { niceStep } from '../src/plot.ts';
import { parseRecording, seconds, toCsv, unpackRecording, volts } from '../src/raw.ts';
import { Dap } from '../src/dap.ts';
import { installed, parseImage, update } from '../src/flash.ts';
import { type Key, Scope, unpack } from '../src/scope.ts';
import { start, type Fake } from './dap-sim.ts';

async function session(work: (scope: Scope, dap: Dap, fake: Fake) => Promise<void>) {
  const fake = await start();
  let dap: Dap | undefined;
  try {
    dap = await Dap.open('127.0.0.1', fake.port);
    await dap.connect();
    await work(await Scope.find(dap), dap, fake);
  } finally {
    dap?.close();
    fake.close();
  }
}
const sleep = (ms: number) => new Promise(ok => setTimeout(ok, ms));
const differ = (a: Uint16Array, b: Uint16Array) => a.reduce((n, v, i) => n + Number(v !== b[i]), 0);
async function tap(scope: Scope, key: Key) {
  scope.keys.down(key);
  scope.keys.up(key);
  while (!scope.keys.quiet) await sleep(10);
}

describe('страница', { concurrency: true }, () => {
test('снимок, кнопки, долгое и парное нажатие', () => session(async (scope, dap, fake) => {
  const field = async (name: string) => (await scope.info()).get(name);
  const state = await field('state');
  await tap(scope, 'run');
  assert.notEqual(await field('state'), state);
  assert.equal(await field('state'), 'STOP');

  const from = dap.exchanges, still = await scope.shot();
  assert.ok(dap.exchanges - from < 400, `обменов ${dap.exchanges - from}`);
  assert.equal(differ(still, await scope.shot()), 0, 'после STOP экран не меняется');

  const tb = Number(await field('tb_ns'));
  for (let i = 0; i < 3; i++) { scope.keys.down('left'); scope.keys.up('left'); }   // быстрее, чем прибор успевает
  while (!scope.keys.quiet) await sleep(10);
  const tb3 = Number(await field('tb_ns'));
  assert.ok(tb3 * 8 <= tb && tb3 * 12.5 >= tb, `три нажатия: ${tb} -> ${tb3}`);

  await tap(scope, 'menu');
  assert.notEqual(await field('menu'), '0');
  assert.ok(differ(still, await scope.shot()) > 5000, 'меню видно на снимке');
  await tap(scope, 'menu');
  assert.equal(await field('menu'), '0');

  // Нажатие посреди снимка не теряется и не портит его.
  const shot = scope.shot();
  await sleep(5);
  scope.keys.down('menu'); scope.keys.up('menu');
  await shot;
  while (!scope.keys.quiet) await sleep(10);
  assert.notEqual(await field('menu'), '0', 'нажатие во время снимка');
  await tap(scope, 'menu');

  // Удержание стрелки повторяет её, снимки в это время разрешены и не отпускают кнопку. TRIG со стрелкой двигает уровень.
  const level = Number(await field('level_uv')), period = await field('tb_ns');
  scope.keys.down('trig'); await sleep(200);
  scope.keys.down('up'); await sleep(200);
  scope.keys.up('up'); await sleep(150);
  scope.keys.up('trig');
  while (!scope.keys.quiet) await sleep(10);
  assert.ok(Number(await field('level_uv')) > level, 'TRIG и вверх');
  assert.equal(await field('tb_ns'), period);
  scope.keys.down('left');
  while (!scope.keys.quiet) await sleep(10);
  await scope.shot();
  scope.keys.up('left');
  while (!scope.keys.quiet) await sleep(10);
  assert.ok(Number(await field('tb_ns')) * 50 <= Number(period), 'автоповтор');

  assert.ok(fake.writes.every(a => a >= 0x2000_2A40 + 12 && a <= 0x2000_2A40 + 32), 'пишем только в ящик');
}));

test('кривая: захват не перезапускается, меню просит снимок', () => session(async (scope, dap) => {
  const records = async () => Number((await scope.info()).get('records'));
  const read = async () => { const f = await scope.curve(); assert.ok(typeof f === 'object', String(f)); return f; };
  const from = await records(), exchanges = dap.exchanges;
  for (let i = 0; i < 10; i++) await read();
  assert.ok((dap.exchanges - exchanges) / 10 < 12, `обменов ${(dap.exchanges - exchanges) / 10}`);
  assert.ok(await records() > from);

  const f = await read();
  assert.match(f.fields.get('time')!, /^H .*s$/);
  assert.equal(f.fields.get('theme')!.length, 23 * 4);
  assert.ok(f.texts.length > 4 && f.texts.some(t => /Hz$/.test(t.text)), JSON.stringify(f.texts));
  const codes = [...f.beam].map(v => v / 16);
  assert.ok(codes.every(v => v <= 255) && Math.max(...codes) - Math.min(...codes) > 50, 'на входе синус');

  await tap(scope, 'menu');
  assert.equal(await scope.curve(), 'shot');
  await tap(scope, 'menu');
  await tap(scope, 'run');
  assert.equal((await read()).fields.get('state'), 'STOP');
  assert.deepEqual((await read()).beam, (await read()).beam);
}));

test('файлы: список, скачивание, удаление', () => session(async (scope, _dap, fake) => {
  assert.deepEqual((await scope.files()).list, []);
  for (let i = 1; i <= 2; i++) {                             // долгое 1X/10X, затем Both
    // На занятом компьютере продление нажатия может опоздать, и прибор отпустит кнопку сам: тогда нажимаем снова.
    for (let k = 0; (await scope.info()).get('menu') !== '1'; k++) {
      assert.ok(k < 5, 'вопрос о сохранении не появился');
      scope.keys.down('probe'); await sleep(1000); scope.keys.up('probe');
      while (!scope.keys.quiet) await sleep(10);
    }
    await tap(scope, 'down'); await tap(scope, 'down'); await tap(scope, 'ok');
    for (let k = 0; (await scope.files()).list.length < i * 2; k++) { assert.ok(k < 100, 'файл не записался'); await sleep(50); }
  }
  const { list, free } = await scope.files();
  assert.deepEqual(list.map(f => `${f.number}.${f.ext}`), ['2.gz', '2.png', '1.gz', '1.png']);
  assert.ok(free! > 500 && free! < 1200, String(free));

  let n = 0;
  fake.fail = d => d[2] > 100 && ++n % 11 === 0 ? 40 : 0;    // связь сбоит, файлы целы; кривая в это время тоже нужна
  const [raw, png, frame] = await Promise.all([scope.file(list[2]), scope.file(list[3]), scope.curve()]);
  fake.fail = null;
  assert.equal(raw.length, list[2].size);
  assert.equal(gunzipSync(raw).subarray(0, 5).toString('latin1'), 'DSOR\x01');
  const wave = await unpackRecording(raw);                   // тот же файл глазами страницы: синус симулятора, 1 кГц
  const top = Math.max(...wave.hi), bottom = Math.min(...wave.lo);
  assert.ok(wave.triggered && !wave.lost && top - bottom > 3.6 && top - bottom < 4.6, `${bottom} … ${top}`);
  const periods: number[] = [];
  let armed = false;                                         // переход считаем после захода ниже −0,5 В: у нуля шум
  wave.lo.forEach((v, i) => { if (v < -.5) armed = true; else if (armed && v >= 0) { armed = false; periods.push(i); } });
  assert.ok(Math.abs((periods.at(-1)! - periods[0]) * wave.step / (periods.length - 1) - 1e-3) < 2e-5);
  assert.ok(wave.start < 0 && wave.start + wave.lo.length * wave.step > 0);
  assert.equal(Buffer.from(png).subarray(1, 4).toString(), 'PNG');
  assert.equal(Buffer.from(png).subarray(-8, -4).toString(), 'IEND');
  assert.ok(frame !== 'old');

  await scope.remove(list[3]);
  assert.deepEqual((await scope.files()).list, list.slice(0, 3));
  await assert.rejects(scope.remove(list[3]), /уже нет/);
  await assert.rejects(scope.file(list[3]), /уже нет/);
  let once = true;
  fake.fail = d => d[2] > 100 && once ? (once = false, d[2] - 1) : 0;   // удалено, но подтверждение оборвалось
  await scope.remove(list[2]);
  fake.fail = null;
  assert.deepEqual((await scope.files()).list, list.slice(0, 2));
  assert.deepEqual(gunzipSync(await scope.file(list[0])).subarray(0, 4).toString(), 'DSOR');
}));

test('прошивка: запись, сбои связи, прерванное обновление, чужая прошивка', () => session(async (scope, dap, fake) => {
  const { chip } = fake, old = firmwareFile(60_000, '0.3', 1), next = parseImage(firmwareFile(70_004, '0.4', 2));
  const run = (image = next, ours = false, progress = (_: number) => {}) => update(dap, image, ours, progress);
  chip.flash.set(old);
  assert.equal((await installed(dap))?.version, '0.3');
  await scope.stop();
  await assert.rejects(scope.info(), /занят/);

  let n = 0;
  fake.fail = d => d[2] > 200 && ++n % 7 === 0 ? 150 : 0;    // связь рвётся посреди записи и чтения
  const seen: number[] = [];
  await run(next, true, share => seen.push(share));
  fake.fail = null;
  assert.ok(Buffer.from(chip.flash).subarray(0, 70_004).equals(next.data) && !chip.halted && chip.power);
  assert.ok(chip.erased[0] === 0 && chip.erased.at(-1) === 0 && chip.erased.lastIndexOf(34) < chip.erased.lastIndexOf(0));
  assert.ok(seen[0] === 0 && seen.at(-1) === 1 && seen.every((v, i) => !i || v >= seen[i - 1]));
  assert.deepEqual(await installed(dap), { version: '0.4', id: next.id });

  let left = 60;                                             // связь пропала совсем на середине
  fake.fail = () => --left < 0 ? -1 : 0;
  await assert.rejects(run(parseImage(old)), /ещё раз/);
  fake.fail = null;
  assert.ok(chip.flash.subarray(0, 2048).every(b => b === 0xFF), 'недописанная прошивка запустилась бы');
  await dap.connect();
  await run();                                               // прошивки уже нет, узнаём по пустому началу
  assert.ok(Buffer.from(chip.flash).subarray(0, 70_004).equals(next.data) && chip.power);

  chip.flash.fill(0x55);                                     // чужое не трогаем
  chip.erased = [];
  await assert.rejects(run(), /не open-dsoPro/);
  chip.protect = true;
  await assert.rejects(run(), /сток/);
  assert.ok(!chip.erased.length && !chip.halted && chip.flash.every(b => b === 0x55));
}));

test('кривая переживает сбои SWD', () => session(async (scope, _dap, fake) => {
  await tap(scope, 'run');
  const good = await scope.curve();
  assert.ok(typeof good === 'object');
  let n = 0;
  fake.fail = d => d[2] > 100 && ++n % 7 === 0 ? 40 : 0;
  for (let i = 0; i < 5; i++) {
    const f = await scope.curve();
    assert.ok(typeof f === 'object');
    assert.deepEqual(f.beam, good.beam);
  }
  assert.ok(n > 7);
}));

test('снимок переживает сбои SWD', () => session(async (scope, _dap, fake) => {
  await tap(scope, 'run');
  const good = await scope.shot();
  let n = 0;
  fake.fail = d => d[2] > 100 && ++n % 3 === 0 ? 40 : 0;     // чтение оборвалось, кусок остался в приборе
  assert.equal(differ(good, await scope.shot()), 0);
  assert.ok(n > 3);
  let once = true;
  fake.fail = d => d[2] > 100 && ++n % 9 === 0 && once ? (once = false, d[2] - 1) : 0;   // неясно, прошло ли подтверждение
  assert.equal(differ(good, await scope.shot()), 0);
  assert.equal(once, false);
}));

test('прибор не отвечает', async () => {
  const fake = await start();
  try {
    const dap = await Dap.open('127.0.0.1', fake.port);
    fake.fail = () => -1;
    await assert.rejects(dap.connect(), /прибор нет/);
    dap.close();
  } finally { fake.close(); }
});

test('на быстром SWD прибор молчит, на медленном отвечает', async () => {
  const fake = await start();
  try {
    const dap = await Dap.open('127.0.0.1', fake.port);
    let n = 0;
    fake.fail = () => n++ ? 0 : -1;
    await dap.connect();
    await Scope.find(dap);
    dap.close();
  } finally { fake.close(); }
});

test('испорченный снимок', () => {
  assert.throws(() => unpack(new Uint8Array([0, 0, 0, 1, 0, 1, 1, 0, 0])), /не целиком/);
  assert.throws(() => unpack(new Uint8Array([0, 0, 0, 1, 0, 1, 2, 0, 0])), /испорчен/);
  assert.throws(() => unpack(new Uint8Array([0, 0, 0, 65])), /испорчен/);
  assert.equal(unpack(new Uint8Array([0, 0, 0, 64, 1, 240, 0, 0x34, 0x12]))[320 * 240 - 1], 0x1234);
});
});

/** Файл записи без сжатия: заголовок по docs/ru/raw-format.md и тело. */
function recordingFile(store: number, n: number, body: number[]) {
  const d = new Uint8Array(64 + body.length), v = new DataView(d.buffer);
  d.set([...'DSOR'].map(c => c.charCodeAt(0)));
  d.set([1, store, 0b011], 4);
  v.setUint32(8, n, true);
  v.setUint32(12, 120, true);                                // 1 мкс на точку
  v.setUint32(20, 120_000_000, true);
  v.setBigInt64(24, 98304n, true);                           // триггер на точке 1,5
  v.setInt32(36, 20_000, true);
  v.setInt16(40, 100, true);
  d.set(body, 64);
  return d;
}

test('запись сигнала: обычная, Peak, HD, таблица', async () => {
  const near = (a: ArrayLike<number>, b: number[]) => { assert.equal(a.length, b.length); b.forEach((v, i) => assert.ok(Math.abs(a[i] - v) < 1e-9, `${[...Array.from(a)]}`)); };
  const plain = parseRecording(recordingFile(0, 3, [100, 50, 206]));   // коды 100, 150, 100: разность по модулю 256
  near(plain.lo, [0, 1, 0]);
  assert.ok(plain.triggered && plain.x10 && !plain.ac && plain.hi === plain.lo && Math.abs(plain.start + 1.5e-6) < 1e-15);
  const peak = parseRecording(recordingFile(2, 2, [90, 10, 20, 0]));
  near(peak.lo, [-.2, 0]);
  near(peak.hi, [.2, 0]);
  near(parseRecording(recordingFile(3, 2, [0x48, 0xF8, 0x06, 0xFF])).lo, [.01, 0]);   // 0x648 = 100,5 × 16, затем −8

  assert.equal(toCsv(plain, 1, 3, false), 'time_s,volts\r\n-0.0000005000,1.0000\r\n0.0000005000,0.0000\r\n');
  assert.equal(toCsv(peak, 0, 1, true), '\uFEFFВремя, с;Наименьшее, В;Наибольшее, В\r\n-0,0000015000;-0,2000;0,2000\r\n');

  assert.throws(() => parseRecording(recordingFile(0, 4, [1, 2, 3])), /длина/);
  assert.throws(() => parseRecording(new Uint8Array(100)), /не запись/);
  await assert.rejects(unpackRecording(new Uint8Array([1, 2, 3])), /не распаковывается/);
  assert.deepEqual([seconds(1.5e-3), seconds(-2e-7), seconds(0), volts(.25), volts(-12)], ['1,5 мс', '−200 нс', '0', '250 мВ', '−12 В']);
  assert.deepEqual([niceStep(10, 5), niceStep(7, 5), niceStep(.9, 1)].map(v => +v.toPrecision(3)), [2, 2, 1]);
});

/** Похоже на firmware.bin: векторы, паспорт, шум. */
function firmwareFile(size: number, version: string, seed: number) {
  const d = Buffer.alloc(size);
  for (let i = 0; i < size; i++) d[i] = (seed = seed * 48271 % 2147483647) >> 8;
  d.writeUInt32LE(0x2000_C000, 0);
  d.writeUInt32LE(0x0800_0201, 4);
  d.write('dopoimag', 0x130, 'latin1');
  d.writeUInt32LE(0x0800_0000 + size, 0x138);
  d.fill(0, 0x13C, 0x144).write(version, 0x13C, 'latin1');
  return new Uint8Array(d);
}

test('файл прошивки: целый, обрезанный, чужой', () => {
  const good = firmwareFile(5000, '0.3', 1);
  assert.equal(parseImage(good).version, '0.3');
  assert.throws(() => parseImage(good.subarray(0, 4000)), /не целый/);
  assert.throws(() => parseImage(new Uint8Array(5000)), /не прошивка/);
  const chars = new TextEncoder().encode('не прошивка');
  assert.throws(() => parseImage(chars), /firmware.bin/);
  const wrong = good.slice();
  wrong[3] = 0x10;                                           // стек не в RAM
  assert.throws(() => parseImage(wrong), /не прошивка/);
});
