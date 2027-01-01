// Код страницы против настоящей прошивки в симуляторе. Сначала собрать его: pio run -s -e sim
import assert from 'node:assert/strict';
import { describe, test } from 'node:test';
import { readFile } from 'node:fs/promises';
import { gunzipSync } from 'node:zlib';
import { niceStep } from '../src/plot.ts';
import { parseRecording, seconds, toCsv, unpackRecording, volts } from '../src/raw.ts';
import { Dap } from '../src/dap.ts';
import { imageCrc, inspect, installed, installOverStock, moreRam, parseImage, parseStock, restoreFlash, update } from '../src/flash.ts';
import { copySpi, haltAtStart, keyEmpty, letRun, sameDevice, restoreSpi, StillHeld } from '../src/stock.ts';
import { NoAnswer, NoStore, putStored, stored } from '../src/store.ts';
import { type Calibration, type Key, Scope, unpack } from '../src/scope.ts';
import { kSteps, parseVolts, solve, uvPerCode } from '../src/calibration.ts';
import { type Chip, start, type Fake } from './dap-sim.ts';
import { again, frame, Frames, openUsb } from '../src/usb.ts';
import { parseBoard, renew } from '../src/board.ts';
import { type Ask, asker, check, join, Lost, poor, scan, type Step, tryPower, tunePower, worse } from '../src/wifi.ts';
import { arise, burn, NoBoot, parseWhole, probe } from '../src/install.ts';
import { type RomPort, romPort } from './rom-port.ts';
import { usbPort } from './usb-port.ts';

type Work = (scope: Scope, dap: Dap, fake: Fake) => Promise<void>;
async function withScope(own: boolean, work: Work) {
  const fake = await start('sine', 0, own);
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

for (const own of [false, true]) describe(own ? 'страница, ESP32 с нашей прошивкой' : 'страница, ESP32 с wireless-esp8266-dap', { concurrency: true }, () => {
const session = (work: Work) => withScope(own, work);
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

test('калибровка: замер каждой ступени, щуп, запись, ноль', () => session(async (scope, _dap, fake) => {
  const first = (await scope.calibration())!, uv = (await scope.info()).get('uv_div');
  assert.deepEqual([first.trims, first.reading, first.x10], [[0, 0, 0, 0, 0, 0], undefined, 23]);
  const trims = first.trims.slice();
  for (const [i, s] of kSteps.entries()) {
    const wrong = 1 + (i - 3) / 50;                          // на столько врёт прибор
    await fake.volts(s.probe ? s.volts / 23 : s.volts);
    let c = (await scope.calibration({ gain: s.gain }))!;
    await sleep(300);                                        // замер мог начаться до нового напряжения
    const readings = [], seen = new Set([(await scope.calibration())!.reading!.seen]);
    for (const from = Date.now(); readings.length < 3; await sleep(20)) {
      assert.ok(Date.now() - from < 8000, `ступень ${i}: замеров ${readings.length}`);
      const r = (c = (await scope.calibration())!).reading!;
      assert.equal(r.gain, s.gain);
      if (!seen.has(r.seen)) { seen.add(r.seen); readings.push(r); }
    }
    const got = solve(c, i, readings, s.volts * wrong, trims), before = trims[s.probe ? 3 : 0];
    assert.ok(typeof got === 'number', `ступень ${i}: ${got}`);
    const want = s.probe ? wrong / (1 + before / 1000) : wrong;
    assert.ok(Math.abs(got - (want - 1) * 1000) < 12, `ступень ${i}: ${got}`);
    trims[s.probe ? 5 : i] = got;
    assert.ok(Math.abs(readings[0].codes * uvPerCode(c, i, trims) / 1e6 / (s.volts * wrong) - 1) < 0.01);
  }
  fake.fail = () => { fake.fail = null; return 1; };         // обрыв посреди записи: повторяется сама
  const saved = (await scope.calibration({ write: trims }))!;
  assert.deepEqual([saved.trims, saved.error], [trims, undefined]);
  assert.equal((await scope.calibration('end'))!.reading, undefined);
  assert.equal((await scope.info()).get('uv_div'), uv, 'предел вернулся');
  assert.equal((await scope.calibration({ write: [0, 0, 0, 0, 0, 999] }))!.error, 'range');
  const zero = async () => {
    let c = (await scope.calibration('zero'))!;
    for (const from = Date.now(); c.zero === 'busy' && Date.now() - from < 15_000; await sleep(50)) c = (await scope.calibration())!;
    return c;
  };
  assert.equal((await zero()).zero, 'signal');
  await fake.volts(0);
  const done = await zero();
  assert.deepEqual([done.zero, done.trims], ['done', trims]);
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
  await assert.rejects(scope.remove({ ...list[2], crc: list[2].crc! ^ 1 }), /другой файл/);   // номер тот же, файл новый
  await assert.rejects(scope.file({ ...list[2], crc: list[2].crc! ^ 1 }), /другой файл/);
  assert.equal((await scope.files()).list.length, 3);
  let once = true;
  fake.fail = d => d[2] > 100 && once ? (once = false, d[2] - 1) : 0;   // удалено, но подтверждение оборвалось
  await scope.remove(list[2]);
  fake.fail = null;
  assert.deepEqual((await scope.files()).list, list.slice(0, 2));
  assert.deepEqual(gunzipSync(await scope.file(list[0])).subarray(0, 4).toString(), 'DSOR');
}));

test('прошивка: обновление работающего прибора', () => session(async (scope, dap, fake) => {
  const { chip } = fake, old = firmwareFile(60_000, '0.3', 1), next = parseImage(firmwareFile(70_004, '0.4', 2));
  chip.flash.set(old);
  chip.eraseMs = 50;                                         // как на настоящем
  assert.deepEqual(await installed(dap), { version: '0.3', id: parseImage(old).id, whole: true });
  await scope.stop();
  await assert.rejects(scope.info(), /занят/);
  const seen: number[] = [];
  const work = inspect(dap).then(state => { assert.equal(state, 'ours'); return update(dap, next, state, share => seen.push(share)); });
  await sleep(300);
  await assert.rejects(update(dap, next, 'ours', () => {}), /уже идёт/);
  await work;
  assert.ok(Buffer.from(chip.flash).subarray(0, 70_004).equals(next.data) && !chip.halted && chip.runs);
  assert.deepEqual([chip.wrong, chip.erased[0], chip.erased.at(-1), chip.erased.length, chip.resets], [[], 0, 0, 36, 2]);
  assert.ok(seen[0] === 0 && seen.at(-1) === 1 && seen.every((v, i) => !i || v >= seen[i - 1]));
  assert.equal((await installed(dap))?.id, next.id);
  assert.ok((await (await Scope.find(dap)).info()).size > 5, 'прибор снова отвечает');

  chip.flash[40_000] ^= 1;
  assert.equal((await installed(dap))?.whole, false);
}));

test('прошивка: старый ящик в RAM не выдаёт чужую flash за свою', () => session(async (_scope, dap, fake) => {
  const { chip } = fake, next = parseImage(firmwareFile(6000, '0.4', 2));
  chip.flash.fill(0x55);
  chip.runs = false;
  await dap.run({ write: 0x2000_2A40 + 28, values: [8] });   // ящик от прошивки, которая успела запуститься
  await assert.rejects(Scope.find(dap), /часы стоят/);
  const refused = async (why: RegExp) => { await assert.rejects(inspect(dap), why); assert.ok(!chip.erased.length && !chip.halted && !chip.resets); };
  await refused(/не open-dsoPro/);
  chip.flash.fill(0xFF, 0, 8);                               // пустое начало ещё не значит, что дальше наше
  await refused(/не open-dsoPro/);
  chip.flash.fill(0xFF);
  assert.equal(await inspect(dap), 'empty');
  chip.writeProtect = 0xFFFF_FFFE;
  await refused(/от записи/);
  chip.protect = true;
  await refused(/сток/);
  chip.protect = false;
  chip.writeProtect = 0xFFFF_FFFF;
  new DataView(chip.flash.buffer).setUint32(5000, 0x4F73_6444, true);   // прошивка до 0.3: паспорта нет, есть ящик
  new DataView(chip.flash.buffer).setUint32(5004, 0x3178_6F42, true);
  new DataView(chip.flash.buffer).setUint32(0, 0x2000_C000, true);
  assert.equal(await inspect(dap), 'ours');
  await update(dap, next, 'ours', () => {});
  assert.ok(chip.runs && !chip.wrong.length);
}));

// Обновление обрывается на каждом обмене по очереди, тремя способами. После любого обрыва прибор либо цел, либо не запускается вовсе,
// сообщение говорит правду, а повтор доводит дело до конца.
test('прошивка: обрыв в любом месте', async () => {
  const old = firmwareFile(5000, '0.3', 1), next = parseImage(firmwareFile(6100, '0.4', 2));
  const whole = (chip: Chip, d: Uint8Array) => Buffer.from(chip.flash).subarray(0, d.length).equals(d);
  async function attempt(cut: number, how: 'fail' | 'late' | 'silence' | 'wifi') {
    const fake = await start(null, 0, own), { chip } = fake, where = `${how} на обмене ${cut}`;
    let dap = await Dap.open('127.0.0.1', fake.port);
    try {
      chip.flash.set(old);
      await dap.connect();
      const state = await inspect(dap), from = fake.exchanges;
      const now = () => fake.exchanges - from - 1;           // обмен уже посчитан
      if (how === 'fail') fake.fail = d => now() === cut ? Math.max(1, d[2] - 1) : 0;
      if (how === 'late') fake.late = () => now() === cut ? -1 : 0;
      if (how === 'silence') fake.fail = () => now() >= cut ? -1 : 0;
      if (how === 'wifi') fake.fail = () => { if (now() === cut) fake.hangUp(); return 0; };
      const error = await update(dap, next, state, () => {}).then(() => null, (e: Error) => e.message);
      const total = fake.exchanges - from;
      fake.fail = fake.late = null;
      if (how === 'fail' || how === 'late') assert.equal(error, null, `${where}: один сбой страница исправляет сама`);
      const started = chip.word(0) !== 0xFFFF_FFFF;
      if (error === null) assert.ok(whole(chip, next.data) && chip.runs && !chip.halted, where);
      else if (/не тронута/.test(error)) assert.ok(whole(chip, old) && !chip.erased.length, `${where}: ${error}`);
      else if (/может не запуститься/.test(error)) assert.ok(!started || whole(chip, old), `${where}: ${error}`);
      else if (/не закончено/.test(error)) assert.ok(!started || whole(chip, next.data), `${where}: ${error}`);
      else { assert.match(error, /записана и сверена/); assert.ok(whole(chip, next.data), `${where}: ${error}`); }
      if (error !== null) {
        dap.close();
        dap = await Dap.open('127.0.0.1', fake.port);
        await dap.connect();
        const state = await inspect(dap), again = fake.exchanges;   // и повтор обрывается, ближе к началу
        if (cut % 2) {
          fake.fail = () => fake.exchanges - again - 1 >= cut % 24 ? -1 : 0;
          await update(dap, next, state, () => {}).catch(() => {});
          fake.fail = null;
          await dap.connect();
        }
        await update(dap, next, await inspect(dap), () => {});
        assert.ok(whole(chip, next.data) && chip.runs && !chip.halted, `${where}: повтор`);
      }
      return total;
    } finally { dap.close(); fake.close(); }
  }
  const total = await attempt(1 << 30, 'silence');
  assert.ok(total > 40 && total < 150, `обменов ${total}`);
  const jobs = (['fail', 'late', 'silence', 'wifi'] as const).flatMap(how => Array.from({ length: total }, (_, cut) => [cut, how] as const));
  await Promise.all(Array.from({ length: 12 }, async () => { for (let job; (job = jobs.pop());) await attempt(...job); }));
});

test('после сбоя режим доступа к памяти восстанавливается', () => session(async (scope, dap, fake) => {
  let left = 2;                                              // обрыв ожидания и следом неудачное восстановление
  const waits = (d: Buffer) => own ? d[2] === 3 && d[3] === 0x01 : d[2] > 100;   // запрос, который ждёт кусок
  fake.fail = d => waits(d) && left === 2 ? (left--, own ? 2 : 3) : left === 1 && d[2] === 1 && d[3] !== 0x0F ? (left--, -1) : 0;
  await assert.rejects(dap.stream([{ write: 0x2000_2A40 + 32, values: [0] }], 0x2000_2A40 + 32, 100), /Сбой связи|не отвечает|прибор нет/);
  fake.fail = null;
  assert.equal(left, 0);
  const [a, b] = await dap.run({ read: 0x2000_2A40, count: 2 });
  assert.deepEqual([a, b], [0x4F73_6444, 0x3178_6F42]);
  assert.ok(await scope.ticks());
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
  fake.fail = d => d[2] > 100 && ++n * 7 % 11 < 4 ? 40 : 0;   // чтение оборвалось, кусок остался в приборе; сбои неравномерные
  assert.equal(differ(good, await scope.shot()), 0);
  assert.ok(n > 3);
  let once = true;
  fake.fail = d => d[2] > 100 && ++n % 9 === 0 && once ? (once = false, d[2] - 1) : 0;   // неясно, прошло ли подтверждение
  assert.equal(differ(good, await scope.shot()), 0);
  assert.equal(once, false);
}));

if (own) test('второй программе плата называет причину отказа', () => session(async (scope, _dap, fake) => {
  const second = await Dap.open('127.0.0.1', fake.port);
  await assert.rejects(second.connect(), /уже управляет другая/);
  assert.ok(await scope.ticks(), 'первой это не мешает');
}));

if (own) test('сбой после последнего куска ничего не портит', () => session(async (scope, _dap, fake) => {
  let after = false, once = true;                             // кусок забран, не прошло только возвращение режима
  const started = performance.now();
  fake.fail = d => {
    const taken = d[2] === 2 && d[3] === 0x05 && d[8] === 0x0D;
    if (after && once && d[2] === 1 && d[3] === 0x01) { once = false; return -1; }
    after = taken;
    return 0;
  };
  assert.ok((await scope.info()).size > 5);
  assert.equal(once, false);
  assert.ok(await scope.ticks() && performance.now() - started < 5000);
}));

test('сток: подключение под сбросом и копия SPI-флеш', async () => {
  const fake = await start(null, 0, own), { chip } = fake;
  const open = () => Dap.open('127.0.0.1', fake.port);
  let dap = await open();
  try {
    for (let i = 0; i < chip.spi.length; i += 97) chip.spi[i] = i;
    chip.stock = chip.protect = true;
    await assert.rejects(dap.connect(), /прибор нет/, 'сток отключил SWD');
    chip.wired = false;
    await assert.rejects(haltAtStart(dap), /прибор нет/);
    chip.wired = true;
    await haltAtStart(dap);
    assert.ok(chip.halted && !chip.held);
    await assert.rejects(inspect(dap), /в приборе сток/);
    const seen: number[] = [];
    let n = 0;
    fake.fail = d => ++n % 50 === 0 ? Math.max(1, d[2] - 1) : 0;   // редкие сбои проводов
    const copy = await copySpi(dap, v => seen.push(v));
    fake.fail = null;
    assert.ok(Buffer.from(copy.data).equals(chip.spi));
    assert.deepEqual([copy.chip, keyEmpty(copy.data), seen.at(-1)], [null, false, 1]);
    assert.ok(!keyEmpty(chip.spi) && keyEmpty(new Uint8Array(1 << 21).fill(0xFF)));
    assert.equal(await letRun(dap), false, 'защищённую прошивку запускает только включение');

    // Потерян ответ на пуск программы, а она ещё читает: повтор должен её дождаться или остановить.
    chip.readMs = 120;
    let lost = 0;
    fake.late = d => d.includes(Buffer.from([0xF0, 0xED, 0, 0xE0, 0x0D, 1, 0, 0x5F, 0xA0])) && ++lost === 3 ? -1 : 0;
    assert.ok(Buffer.from((await copySpi(dap, v => { if (v > 0.01) chip.readMs = 0; })).data).equals(chip.spi));
    assert.ok(lost > 100);
    fake.late = null;
    chip.id = [0xEF, 0x40, 0x14];
    await assert.rejects(copySpi(dap, () => {}), /неверный размер/);
    chip.id = [0xFF, 0xFF, 0xFF];
    await assert.rejects(copySpi(dap, () => {}), /не отвечает/);
    chip.id = [0xEF, 0x40, 0x15];

    chip.spi[5] ^= 1;                                         // память читается то так, то иначе
    let flips = 0;
    await assert.rejects(copySpi(dap, v => { if (v >= 0.5 && !flips++) chip.spi[5] ^= 1; }), /не совпали/);

    dap.close();                                              // страницу закрыли, пока прибор в сбросе
    dap = await open();
    await dap.connectHeld();
    assert.ok(chip.held);
    dap.close();
    await sleep(300);
    assert.equal(chip.held, !own, 'сама отпускает только наша прошивка');
    dap = await open();
    await dap.connect().catch(() => {});                      // сток молчит, но линия отпущена
    assert.ok(!chip.held);

    chip.halted = false;                                      // прибор выключили и включили: сток снова отключил SWD
    fake.fail = () => { if (chip.held) { fake.fail = null; fake.hangUp(); } return 0; };   // связь пропала на миг
    await assert.rejects(haltAtStart(dap), e => !(e instanceof StillHeld));
    assert.ok(!chip.held, 'страница подключилась ещё раз и отпустила');
    dap = await open();
    chip.halted = false;
    fake.fail = () => { if (chip.held) fake.close(); return 0; };   // пропала совсем
    await assert.rejects(haltAtStart(dap), e => e instanceof StillHeld && /перезагрузите/.test(e.message));
    assert.deepEqual([chip.erased, chip.spiWrites, chip.wrong], [[], [], []]);
  } finally { dap.close(); fake.close(); }
});

test('сток: снятие защиты и установка', async () => {
  const fake = await start(null, 0, own), { chip } = fake;
  const dap = await Dap.open('127.0.0.1', fake.port);
  const image = parseImage(firmwareFile(20_000, '1.0', 1));
  try {
    for (let i = 0; i < chip.spi.length; i += 97) chip.spi[i] = i;
    chip.flash.fill(0x5A);
    chip.stock = chip.protect = true;
    await haltAtStart(dap);
    assert.ok(await sameDevice(dap, chip.spi.slice()));
    const other = chip.spi.slice();
    other[0x19_0000] ^= 1;
    assert.ok(!await sameDevice(dap, other), 'копия другого прибора');

    chip.stubborn = true;
    await assert.rejects(installOverStock(dap, image, () => {}), /не снялась/);
    assert.ok(chip.protect && chip.flash[0] === 0x5A, 'сток на месте');

    chip.stubborn = chip.stock = false;                      // стёртая flash SWD не отключает
    await haltAtStart(dap);
    await installOverStock(dap, image, () => {});
    assert.ok(!chip.protect && chip.runs);
    assert.ok(Buffer.from(chip.flash.subarray(0, image.data.length)).equals(image.data));
    assert.ok(chip.flash.subarray(image.data.length).every(v => v === 0xFF), 'от стока ничего не осталось');
    assert.deepEqual([chip.spiWrites, chip.wrong], [[], []]);
  } finally { dap.close(); fake.close(); }
});

test('сток не отключил SWD: установка без NRST', async () => {
  const fake = await start(null, 0, own), { chip } = fake;
  const dap = await Dap.open('127.0.0.1', fake.port);
  const image = parseImage(firmwareFile(20_000, '1.0', 1));
  try {
    chip.flash.fill(0x5A);
    chip.protect = true;                                     // так было на приборе 30.12.2026
    chip.runs = chip.wired = false;
    await haltAtStart(dap);
    assert.ok(chip.halted && chip.flash.every(v => v === 0x5A), 'остановлен, ничего не стёрто');
    await installOverStock(dap, image, () => {});
    assert.ok(!chip.protect && chip.runs);
    assert.ok(Buffer.from(chip.flash.subarray(0, image.data.length)).equals(image.data));
    assert.deepEqual([chip.spiWrites, chip.wrong], [[], []]);
  } finally { dap.close(); fake.close(); }
});

test('сток без защиты: стирается весь, обрыв доделывает обновление', async () => {
  const fake = await start(null, 0, own), { chip } = fake;
  const dap = await Dap.open('127.0.0.1', fake.port);
  const image = parseImage(firmwareFile(20_000, '1.0', 1));
  try {
    chip.flash.fill(0x5A);
    await haltAtStart(dap);
    assert.equal(await moreRam(dap), false);
    chip.ramKb = 64;
    assert.equal(await moreRam(dap), true);
    chip.flashKb = 512;
    await assert.rejects(installOverStock(dap, image, () => {}), /не тронута.*не процессор/);
    assert.ok(chip.flash.every(v => v === 0x5A), 'отказ до стирания');
    chip.ramKb = 48;
    chip.flashKb = 256;

    await haltAtStart(dap);
    fake.fail = () => chip.flash[0] === 0xFF ? -1 : 0;       // связь пропала сразу после стирания
    await assert.rejects(installOverStock(dap, image, () => {}), /неизвестно|уже стёрта/);
    fake.fail = null;
    assert.ok(chip.flash.every(v => v === 0xFF));
    assert.equal(await inspect(dap), 'empty');
    await update(dap, image, 'empty', () => {});
    assert.ok(chip.runs);

    chip.flash.fill(0x5A);
    await haltAtStart(dap);
    await installOverStock(dap, image, () => {});
    assert.ok(chip.flash.subarray(image.data.length).every(v => v === 0xFF), 'от стока ничего не осталось');
    assert.deepEqual(chip.wrong, []);
  } finally { dap.close(); fake.close(); }
});

test('защищённый чип другого объёма: сообщение говорит, что прошивка стёрта', async () => {
  const fake = await start(null, 0, own), { chip } = fake;
  const dap = await Dap.open('127.0.0.1', fake.port);
  try {
    chip.flash.fill(0x5A);
    chip.protect = true;
    chip.flashKb = 512;
    await haltAtStart(dap);
    await assert.rejects(installOverStock(dap, parseImage(firmwareFile(20_000, '1.0', 1)), () => {}), /уже стёрта.*не процессор/);
  } finally { dap.close(); fake.close(); }
});

test('возврат на сток: SPI-флеш и прошивка', async () => {
  const fake = await start(null, 0, own), { chip } = fake;
  const dap = await Dap.open('127.0.0.1', fake.port);
  try {
    chip.flash.set(firmwareFile(6000, '0.3', 1));
    for (let i = 0; i < chip.spi.length; i += 97) chip.spi[i] = i;
    const copy = chip.spi.slice();
    for (const at of [5, 0x13_6010, 0x13_B000]) chip.spi[at] ^= 0x5A;
    const other = copy.slice();
    other[0x19_0000] ^= 1;
    chip.wired = false;
    await haltAtStart(dap);
    await assert.rejects(restoreSpi(dap, other, () => {}), /другого прибора/);
    assert.deepEqual(chip.spiErased, []);
    let n = 0;
    fake.fail = d => ++n % 200 === 0 ? Math.max(1, d[2] - 1) : 0;   // редкие сбои проводов
    assert.equal(await restoreSpi(dap, copy, () => {}), 3);
    fake.fail = null;
    assert.ok(Buffer.from(chip.spi).equals(copy));
    assert.ok(chip.spiErased.every(s => s < 300 || s === 0x136 || s === 0x13B), 'ключ и чужие секторы не тронуты');

    const stock = new Uint8Array(256 * 1024).fill(0xFF);
    new DataView(stock.buffer).setUint32(0, 0x2000_8000, true);
    new DataView(stock.buffer).setUint32(4, 0x0800_0201, true);
    stock.fill(0x3C, 0x200, 9000);
    assert.throws(() => parseStock(stock.subarray(0, 1024)), /256 КБ/);
    await restoreFlash(dap, stock, () => {});
    assert.ok(Buffer.from(chip.flash).equals(stock));
    assert.deepEqual(chip.wrong, []);
  } finally { dap.close(); fake.close(); }
});

test('копия SPI-флеш прибора с open-dsoPro: потом он работает дальше', () => session(async (scope, dap, fake) => {
  const { chip } = fake;
  chip.flash.set(firmwareFile(6000, '0.3', 1));
  await scope.stop();
  chip.wired = false;
  chip.deafToSoft = true;                                    // программный сброс не сработал, а провода нет
  await assert.rejects(haltAtStart(dap), /Остановить прибор не удалось/);
  assert.ok(!chip.halted, 'после неудачи прибор отпущен');
  chip.runs = true;                                          // симулятор не продолжает прошивку без сброса, настоящий процессор продолжает
  chip.wired = true;
  await haltAtStart(dap);
  const copy = await copySpi(dap, () => {});
  chip.wired = false;                                        // процессор стоит после копии, но не из-за сброса
  await assert.rejects(haltAtStart(dap), /Остановить прибор не удалось/);
  chip.wired = true;
  await haltAtStart(dap);
  assert.match(copy.chip!, /^[0-9a-f]{24}$/);
  assert.ok(keyEmpty(copy.data));
  chip.deafToSoft = false;
  assert.equal(await letRun(dap), true);
  assert.ok(chip.runs && !chip.halted && !chip.erased.length);

  chip.wired = false;                                        // программный сброс работает: провод не нужен
  await haltAtStart(dap);
  assert.ok(Buffer.from((await copySpi(dap, () => {})).data).equals(copy.data));
  assert.equal(await letRun(dap), true);
  chip.stock = chip.protect = true;                          // а если прошивка отключила SWD, без него не обойтись
  await assert.rejects(haltAtStart(dap), /прибор нет/);
  assert.deepEqual(chip.wrong, []);
}));

test('прибор не отвечает', async () => {
  const fake = await start('sine', 0, own);
  try {
    const dap = await Dap.open('127.0.0.1', fake.port);
    fake.fail = () => -1;
    await assert.rejects(dap.connect(), /прибор нет/);
    dap.close();
  } finally { fake.close(); }
});

test('на быстром SWD прибор молчит, на медленном отвечает', async () => {
  const fake = await start('sine', 0, own);
  try {
    const dap = await Dap.open('127.0.0.1', fake.port);
    let n = 0;
    fake.fail = () => n++ ? 0 : -1;
    await dap.connect();
    await Scope.find(dap);
    dap.close();
  } finally { fake.close(); }
});

test('калибровка: что вводят и от чего отказ', () => {
  for (const [text, volts] of [['1,8', 1.8], [' 0.404 ', 0.404], ['18', 18], ['.4', 0.4], ['4,', 4], ['', null], ['0', null], ['-3', null], ['1,8 В', null], ['1.2.3', null], ['1e3', null]] as const)
    assert.equal(parseVolts(text), volts, text);
  const c: Calibration = { trims: [0, 0, 0, 0, 0, 0], uv: [182750, 92000, 38000, 18500, 4255], x10: 23, zero: 'none' };
  const at = (codes: number, swing = 2) => [{ codes, min: 128 + Math.round(codes) - swing / 2, max: 128 + Math.round(codes) + swing / 2 }];
  assert.equal(solve(c, 4, at(101.9), 0.404, c.trims), -68);   // замер на приборе 01.01.2027
  assert.equal(solve(c, 4, at(101.9), 0.404, [0, 0, 0, 0, -92, 0]), -68, 'прежняя поправка не мешает');
  assert.equal(solve(c, 5, at(73.2), 30, [0, 0, 0, -32, 0, 77]), -5);
  assert.equal(solve(c, 4, at(126), 0.5, c.trims), 'cal.clipped');
  assert.equal(solve(c, 4, at(20), 0.08, c.trims), 'cal.tooLow');
  assert.equal(solve(c, 4, at(-90), 0.4, c.trims), 'cal.reversed');
  assert.equal(solve(c, 4, at(90, 40), 0.4, c.trims), 'cal.unstable');
  assert.equal(solve(c, 4, [...at(90), ...at(94)], 0.4, c.trims), 'cal.unstable');
  assert.equal(solve(c, 4, at(94), 4, c.trims), 'cal.tooFar');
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
  d.write('dopoimg1', 0x130, 'latin1');
  d.writeUInt32LE(0x0800_0000 + size, 0x138);
  d.writeUInt32LE(0x4F73_6444, size - 16);                   // ящик лежит в конце, среди начальных значений переменных
  d.writeUInt32LE(0x3178_6F42, size - 12);
  d.fill(0, 0x13C, 0x144).write(version, 0x13C, 'latin1');
  d.writeUInt32LE(imageCrc(d, 0x144), 0x144);
  return new Uint8Array(d);
}

test('прошивка внутри ESP32: вшитая, замена, порча, отказ', async () => {
  const own = await start(null, 0, true), other = await start(null, 0, false);
  try {
    const at = `127.0.0.1:${own.port}`, first = firmwareFile(60_000, '0.3', 1), second = parseImage(firmwareFile(70_004, '0.4', 2));
    await assert.rejects(stored(at), NoStore);               // прошлая прошивка ESP32 отвечает на этот адрес страницей
    own.store.builtIn = Buffer.from(first);
    assert.deepEqual((await stored(at)).data, first);
    assert.equal((await putStored(at, second)).id, second.id);
    assert.equal((await stored(at)).version, '0.4');
    own.store.spoil = true;
    await assert.rejects(putStored(at, parseImage(first)), /испорчен/);
    await assert.rejects(stored(at), e => !(e instanceof NoStore));   // файл там негодный, но заменить его можно
    own.store.spoil = false;
    await putStored(at, second);
    await assert.rejects(putStored(at, { ...second, data: new Uint8Array(100) }), /wrong size/);
    assert.equal((await stored(at)).id, second.id);          // отказ по размеру прежнюю не трогает
    const link = (holds: boolean) => (e: unknown) => e instanceof NoAnswer && e.holds === holds;
    own.store.cut = 'GET';
    await assert.rejects(stored(at), link(true));            // пришла половина: такая прошивка дальше не идёт
    assert.equal((await stored(at)).id, second.id);
    own.store.cut = 'POST';
    await assert.rejects(putStored(at, second), link(true));
    assert.deepEqual((await stored(at)).data, first);        // замена оборвалась: снова вшитая
    await assert.rejects(stored(`127.0.0.1:${other.port}`), link(false));
    const stop = new AbortController();
    own.store.delay = 5000;
    const late = stored(at, stop.signal), from = performance.now();
    stop.abort();
    await assert.rejects(late, NoAnswer);
    assert.ok(performance.now() - from < 1000);
    own.store.delay = 0;
  } finally {
    own.close();
    other.close();
  }
});

test('прошивка внутри ESP32: чужому сайту и странице с диска отказ', async () => {
  const own = await start(null, 0, true), real = globalThis.fetch;
  const as = (origin: string) => { globalThis.fetch = (url, init) => real(url, { ...init, headers: { origin } }); };
  try {
    const at = `127.0.0.1:${own.port}`, first = parseImage(firmwareFile(60_000, '0.3', 1));
    own.store.builtIn = Buffer.from(first.data);
    for (const origin of ['http://evil.com', 'null']) {
      as(origin);
      await assert.rejects(stored(at), e => e instanceof NoStore && /с диска/.test(e.message));
      await assert.rejects(putStored(at, first), NoStore);
      assert.equal(own.store.put, null);
    }
    own.store.fromDisk = true;
    assert.equal((await stored(at)).id, first.id);
    as(`http://${at}`);
    assert.equal((await putStored(at, first)).id, first.id);
  } finally {
    globalThis.fetch = real;
    own.close();
  }
});

test('файл прошивки: целый, обрезанный, чужой', () => {
  const good = firmwareFile(5000, '0.3', 1);
  assert.equal(parseImage(good).version, '0.3');
  const file = Buffer.from(good);                            // так файл читает build.mjs: проверка не должна его менять
  parseImage(file);
  assert.ok(file.equals(good));
  assert.throws(() => parseImage(good.subarray(0, 4000)), /не целый/);
  assert.throws(() => parseImage(new Uint8Array(5000)), /не прошивка/);
  const chars = new TextEncoder().encode('не прошивка');
  assert.throws(() => parseImage(chars), /firmware.bin/);
  const spoiled = good.slice();
  spoiled.fill(0, 3000);
  assert.throws(() => parseImage(spoiled), /испорчен/);
  const wrong = good.slice();
  wrong[3] = 0x10;                                           // стек не в RAM
  assert.throws(() => parseImage(wrong), /не прошивка/);
});

test('USB: кадры, порезанные как угодно, с мусором между ними', () => {
  const a = frame(new Uint8Array([2, 0, 9])), big = frame(new Uint8Array(8193).fill(7)), text = new Uint8Array([111, 0xA5, 107, 10]);
  assert.deepEqual([...a.subarray(0, 7)], [0xA5, 0x5A, 3, 0, 2, 0, 9]);
  const bad = a.slice();
  bad[6] ^= 1;
  const all = Uint8Array.from([...text, ...a, ...bad, 0xA5, 0x5A, 0, 0, ...big, ...text, ...a]);
  for (const step of [1, 7, 64, all.length]) {
    const frames = new Frames(), got: number[] = [];
    for (let i = 0; i < all.length; i += step) got.push(...frames.push(all.subarray(i, i + step)).map(b => b.length));
    assert.deepEqual(got, [3, 8193, 3], `кусками по ${step}`);
  }
});

test('USB: прибор целиком, отключение и второе подключение', async () => {
  const fake = await start('sine', 0, true), port = usbPort(`ws://127.0.0.1:${fake.port}/`);
  port.deaf = 1;                                             // открытие порта перезапустило плату
  port.tail = true;
  try {
    for (const time of ['первый', 'второй']) {
      const dap = await Dap.over(() => openUsb(port));
      await dap.connect();
      const scope = await Scope.find(dap), state = (await scope.info()).get('state');
      await tap(scope, 'run');
      assert.notEqual((await scope.info()).get('state'), state, time);
      assert.equal((await scope.shot()).length, 320 * 240);
      await assert.rejects(openUsb(port), /занят/, 'порт уже открыт этой страницей');
      dap.close();
      assert.ok(!dap.isOpen);
    }
    await sleep(100);
    const once = ['hello', 'bye', 'requestToSend=false', 'dataTerminalReady=false', 'close'];   // RTS раньше DTR, иначе плата перезапустится
    // Чужой хвост проглатывает ответ на первое приветствие, поэтому их может быть и два подряд.
    assert.deepEqual(port.log.filter((s, i, all) => s !== 'hello' || all[i - 1] !== 'hello'), [...once, ...once]);
  } finally { fake.close(); }
});

test('USB: занято, молчит, отдали другому, выдернули кабель', async () => {
  const fake = await start('sine', 0, true), port = usbPort(`ws://127.0.0.1:${fake.port}/`);
  try {
    port.busy = true;
    await assert.rejects(openUsb(port), /другая программа/);
    port.busy = false;
    port.deaf = 100;
    await assert.rejects(openUsb(port, 900), /не ответила/);
    port.deaf = 0;
    for (const [breakIt, why] of [[() => port.gone(), /другой программе/], [() => port.unplug(), /оборвалось/]] as const) {
      const dap = await Dap.over(() => openUsb(port));       // после каждого отказа порт свободен
      await dap.connect();
      const closed = new Promise<void>(ok => { dap.onclose = ok; });
      breakIt();
      await closed;
      assert.ok(!dap.isOpen);
      await assert.rejects(dap.read(0x2000_0000, 4), why);
      await sleep(50);
    }
  } finally { fake.close(); }
});

test('USB: прошивка внутри ESP32, пока прибором управляют', async () => {
  const fake = await start('sine', 0, true), port = usbPort(`ws://127.0.0.1:${fake.port}/`, fake.store);
  const first = firmwareFile(60_000, '0.3', 1), second = parseImage(firmwareFile(70_004, '0.4', 2));
  const link = (holds: boolean) => (e: unknown) => e instanceof NoAnswer && e.holds === holds;
  fake.store.builtIn = Buffer.from(first);
  try {
    let cable = await openUsb(port);
    const dap = await Dap.over(async () => cable);
    await dap.connect();
    const scope = await Scope.find(dap);
    let stop = false;
    const busy = (async () => { while (!stop) assert.equal((await scope.shot()).length, 320 * 240); })();
    assert.deepEqual((await stored(cable)).data, first);     // вшитая, сжатая
    assert.equal((await putStored(cable, second)).id, second.id);
    assert.deepEqual((await stored(cable)).data, second.data);
    stop = true;
    await busy;
    await assert.rejects(putStored(cable, { ...second, data: new Uint8Array(100) }), /wrong size/);
    assert.equal((await stored(cable)).id, second.id);
    fake.store.spoil = true;
    await assert.rejects(putStored(cable, second), /испорчен/);
    await assert.rejects(stored(cable), e => !(e instanceof NoAnswer));   // негодную можно заменить
    fake.store.spoil = false;
    await putStored(cable, second);
    for (const [work, pieces, holds] of [[() => stored(cable), 0, false], [() => stored(cable), 3, true], [() => putStored(cable, second), 3, true]] as const) {
      port.mute = pieces;
      const wait = assert.rejects(work(), link(holds));
      await sleep(300);
      port.gone();                                           // плата отдала прибор другому посреди передачи
      await wait;
      port.mute = -1;
      cable = await openUsb(port);
    }
    assert.deepEqual((await stored(cable)).data, first);     // замена оборвалась: снова вшитая
    cable.close();
    await assert.rejects(stored(cable), link(false));
  } finally { fake.close(); }
});

test('Wi-Fi платы: сеть по USB, мощность на пробу', async () => {
  const fake = await start(null, 0, true), port = usbPort(`ws://127.0.0.1:${fake.port}/`, fake.store, fake.net), { net } = fake;
  try {
    const cable = await openUsb(port), ask = asker(cable), fast = 1;
    assert.equal((await ask('state')).ssid, '');
    assert.deepEqual((await scan(ask, fast)).nets, ['home', 'cafe']);
    await assert.rejects(check(ask, fast), /не подключена к сети/);
    await assert.rejects(join(ask, 'home', 'short', fast), /от 8 до 63/);
    await assert.rejects(join(ask, 'home', 'wrong password', fast), /не подошёл пароль/);
    await assert.rejects(join(ask, 'дом', 'password', fast), /сеть не найдена/);
    const got = await tryPower(ask, 44, fast);               // сети нет: сравнить не с чем, но выбор остаётся
    assert.deepEqual([got.was, got.stays, net.kept], [null, true, 44]);
    assert.equal((await join(ask, 'home ', 'password', fast)).ip, '192.168.1.50');
    assert.equal((await check(ask, fast)).got, 20);

    net.lost = p => p === 78 ? 20 : p > 50 ? 5 : p === 8 ? 1 : 0;
    assert.ok((await tryPower(ask, 8, fast)).stays);         // один потерянный ответ ещё не повод
    assert.equal(net.kept, 8);
    for (const p of [60, 78]) {                              // хуже; плата выпала из сети
      const back = await tryPower(ask, p, fast);
      assert.deepEqual([back.stays, back.now === null, net.power, net.kept, net.connected], [false, p === 78, 8, 8, true]);
    }
    cable.close();

    const at = `127.0.0.1:${fake.port}`, web = asker(at);    // по Wi-Fi то же, кроме смены сети и поиска
    assert.ok((await tryPower(web, 34, fast)).stays);
    assert.equal(net.kept, 34);
    let seen: Step[] = [];
    const tune = (a: Ask) => tunePower(a, done => { seen = done; }, fast), tried = () => seen.map(s => s.power);
    net.lost = p => p > 44 ? 20 : 0;                         // на 13 дБм плата выпала из сети: дальше не идём
    assert.equal(await tune(web), 34);
    assert.deepEqual([tried(), net.kept, net.power, net.connected], [[20, 34, 44, 52], 34, 34, true]);
    net.lost = p => p < 60 ? 10 : 0;                         // плата далеко: нужна мощность побольше
    assert.equal(await tune(web), 60);
    assert.deepEqual([tried().at(-1), net.kept], [78, 60]);
    net.lost = () => 0;
    net.mute = true;                                         // роутер на проверку не отвечает, но сеть есть
    await assert.rejects(tune(web), /не ответил ни на одной/);
    assert.deepEqual([tried(), net.kept, net.power], [[20, 34, 44, 52], 60, 60]);
    net.mute = false;
    net.power = net.kept = 34;
    net.lost = p => p === 20 || p > 44 ? 20 : 0;             // на 5 дБм выпала из сети, а вернулась не сразу: остальные проверять после этого
    assert.equal(await tune(web), 34);
    assert.deepEqual([tried(), seen.map(s => !!s.check), net.kept, net.connected], [[20, 34, 44, 52], [false, true, true, false], 34, true]);
    await tune(web);
    net.trialMs = -1;                                        // проба кончилась раньше, чем её подтвердили
    net.lost = () => 0;
    await assert.rejects(tryPower(web, 44, fast), /уже закончилась/);
    assert.equal(net.kept, 34);
    net.trialMs = 30_000;
    let away = 0;                                            // на 11 дБм страница потеряла плату, та вернулась сама
    net.lost = () => 0;
    assert.equal(await tune(async c => {
      if (c === 'power 44') { away = 3; net.power = net.kept; }
      if (away && away--) throw new Lost('');
      return web(c);
    }), 34);
    assert.deepEqual([tried(), net.kept, net.power], [[20, 34, 44], 34, 34]);
    await assert.rejects(web('scan'), /Unknown/);
    await assert.rejects(web('wifi\nhome\npassword'), /Unknown/);
    await assert.rejects(web('power 84'), /No such/);
    fake.close();
    await assert.rejects(web('state'), /не отвечает/);
  } finally { fake.close(); }
});

/** Похоже на прошивку ESP32-C3: заголовок, одна часть, паспорт, номер сборки. full: как esp32c3-full.bin. */
function boardFile(build: number, full = false) {
  const body = 80_000, end = (24 + 8 + body + 16 & ~15) + 32, d = Buffer.alloc(end, 7);
  d.set([0xE9, 1]);
  d.writeUInt16LE(5, 12);
  d.writeUInt32LE(body, 28);
  d.writeUInt32BE(build, 176);
  d.write('dsoEsp320.5\0\0\0\0\0', 0x120, 'latin1');
  if (!full) return new Uint8Array(d);
  const all = Buffer.alloc(0x10000 + end, 0xFF);
  all.set([0xE9], 0);
  all.set([0xAA, 0x50], 0x8000);
  all.set(d, 0x10000);
  return new Uint8Array(all);
}

test('USB: порт после переподключения платы', () => {
  const [a, b, c] = [1, 2, 3].map(() => usbPort(''));
  assert.equal(again(a, [b, a]), a);
  assert.equal(again(a, [b]), b);
  assert.equal(again(a, [b, c]), a);                         // неясно, какой из них наш: скажет ошибка открытия
  assert.equal(again(a, []), a);
});

test('прошивка ESP32: какой файл годится', () => {
  const good = boardFile(0x12345678), next = parseBoard(good);
  assert.deepEqual([next.version, next.build, next.data.length], ['0.5', '12345678', good.length]);
  assert.deepEqual(parseBoard(boardFile(0x12345678, true)), next);
  assert.deepEqual(parseBoard(new Uint8Array([...good, 255, 255])), next);   // хвост лишний
  assert.throws(() => parseBoard(good.slice(0, -1)), /не целый/);
  assert.throws(() => parseBoard(firmwareFile(70_000, '0.4', 1)), /не прошивка ESP32/);   // перепутали с прошивкой осциллографа
  for (const at of [0, 12, 0x120]) { const d = good.slice(); d[at] ^= 1; assert.throws(() => parseBoard(d), /не прошивка ESP32/); }
  assert.throws(() => parseBoard(new Uint8Array(10)), /не прошивка ESP32/);
});

test('прошивка ESP32: обновление по Wi-Fi и USB, возврат прежней', async () => {
  const fake = await start(null, 0, true), { net } = fake, port = usbPort(`ws://127.0.0.1:${fake.port}/`, fake.store, net), at = `127.0.0.1:${fake.port}`;
  let share = 0, waits = 0, opened = 0;
  const how = { onShare: (s: number) => { share = s; }, onWait: () => { waits++; }, reopen: () => { opened++; return openUsb(port, 1000); }, every: 30, waitMs: 3000 };
  try {
    assert.equal((await renew(at, parseBoard(boardFile(1)), how)).build, '00000001');
    net.spoilt = true;
    assert.equal((await renew(at, parseBoard(boardFile(2)), how)).build, '00000001');   // вернулась прежняя
    net.spoilt = false;
    const dap = await Dap.open('127.0.0.1', fake.port);      // прибором управляют
    await assert.rejects(renew(at, parseBoard(boardFile(3)), how), /being controlled/);
    for (const origin of ['http://evil.com', 'null']) {      // и странице с диска
      const r = await fetch(`http://${at}/api/board`, { method: 'POST', body: boardFile(3), headers: { origin } });
      assert.deepEqual([r.status, net.build], [403, '00000001']);
    }
    dap.close();
    await sleep(100);
    for (const leaves of [false, true]) {                    // порт пережил перезапуск; пропал и появился
      port.leaves = leaves;
      const cable = await openUsb(port), next = usbPort(`ws://127.0.0.1:${fake.port}/`, fake.store, net), build = leaves ? 5 : 4;
      assert.equal((await renew(cable, parseBoard(boardFile(build)), { ...how, reopen: () => { opened++; return openUsb(again(port, [next]), 1000); } })).build, `0000000${build}`);
      assert.deepEqual([share, opened, cable.isOpen], [1, leaves ? 1 : 0, !leaves]);
      cable.close();
      await sleep(100);
    }
    fake.store.cut = 'POST';                                 // ответ потерялся, а файл дошёл
    net.mute = true;
    assert.equal((await renew(at, parseBoard(boardFile(7)), how)).build, '00000007');
    fake.store.cut = 'POST';                                 // файл дошёл не целиком
    net.mute = false;
    await sleep(2100);                                       // плата работает давно, а не только что запустилась
    await assert.rejects(renew(at, parseBoard(boardFile(8)), how), /не целиком/);
    assert.equal(net.build, '00000007');
    net.take = d => { net.build = 'ffffffff'; net.away = 1e6; return d.length ? null : ''; };
    await assert.rejects(renew(at, parseBoard(boardFile(6)), { ...how, waitMs: 300 }), /не отвечает/);
    assert.equal(waits, 7);
  } finally { fake.close(); }
});

test('Wi-Fi платы: когда стало хуже, а когда плохо', () => {
  const c = (got: number, ms = 4) => ({ running: false, sent: 20, got, ms, worst: ms });
  assert.ok(!worse(c(20), c(19)) && worse(c(20), c(18)) && !worse(c(20, 4), c(20, 10)) && worse(c(20, 6), c(20, 13)) && !worse(c(20, 40), c(20, 60)) && worse(c(20, 40), c(20, 61)));
  assert.ok(!worse(c(0, 0), c(0, 0)) && worse(c(20), c(0, 0)));   // роутер молчал и раньше; замолчал после смены
  assert.ok(!poor(c(20)) && !poor(c(18)) && poor(c(17)) && !poor(c(0)));
});

test('первая прошивка ESP32: какой файл годится', () => {
  assert.equal(parseWhole(boardFile(0x1234, true)).board.build, '00001234');
  assert.throws(() => parseWhole(boardFile(1)), /полный файл/);   // одна прошивка, с адреса 0 не запустится
  assert.throws(() => parseWhole(new Uint8Array(100_000)), /Это не прошивка/);
});

test('первая прошивка ESP32: чистая плата, не та плата, обрыв', { concurrency: true }, async t => {
  const whole = parseWhole(boardFile(5, true)), steps = { onErase() {}, onShare() {} };
  await t.test('записана целиком и стёрта перед записью', async () => {
    const port = romPort(), seen: number[] = [];
    await burn(port, whole, { onErase: () => seen.push(-1), onShare: s => seen.push(s) });
    assert.ok(port.flash.subarray(0, whole.data.length).equals(whole.data));
    assert.ok(port.flash.subarray(whole.data.length).every(b => b === 0xFF));
    assert.deepEqual(port.log, ['stub', 'erase', 'write 0', 'close']);
    assert.deepEqual([seen[0], seen.at(-1)], [-1, 1]);
  });
  for (const [name, change, why] of [['другая микросхема', { chip: 9 }, /не ESP32-C3/], ['мало памяти', { size: 21 }, /мало памяти/]] as const) await t.test(name, async () => {
    const port: RomPort = Object.assign(romPort(), change);
    await assert.rejects(burn(port, whole, steps), why);
    assert.ok(port.flash.every(b => b === 0x55));            // ничего не тронуто
    assert.equal(port.log.at(-1), 'close');
  });
  await t.test('не в режиме прошивки', async () => {
    const port = Object.assign(romPort(), { deaf: true });
    await assert.rejects(burn(port, whole, steps), NoBoot);
    assert.equal(port.readable, null);
  });
  await t.test('записалось не то', async () => { await assert.rejects(burn(Object.assign(romPort(), { spoil: true }), whole, steps), /прервалась.*MD5/); });
  await t.test('чистая плата на наше приветствие молчит, порт после этого свободен', async () => {
    const port = romPort();
    assert.equal(await probe(port, 500), null);
    await burn(port, whole, steps);
  });
});

test('первая прошивка ESP32: дождаться платы после переподключения', async () => {
  const fake = await start('sine', 0, true);
  try {
    const silent = romPort(), ready = usbPort(`ws://127.0.0.1:${fake.port}/`, fake.store, fake.net);
    let asked = 0, told = 0;
    const up = await arise(silent, () => told++, { silentMs: 100, greetMs: 200, every: 50, find: async () => ++asked < 4 ? silent : ready });
    assert.deepEqual([up.port === ready, up.net.build, told], [true, '00000000', 1]);
    assert.equal((await probe(ready))?.build, '00000000');
    await assert.rejects(arise(silent, () => {}, { waitMs: 300, greetMs: 100, every: 50, find: async p => p }), /не отвечает/);
  } finally { fake.close(); }
});

test('словари: одни ключи и подстановки, в разметке только известные ключи', async () => {
  const load = async (name: string) => readFile(new URL(`../src/${name}`, import.meta.url), 'utf8');
  const ru: Record<string, string> = JSON.parse(await load('locale/ru.json')), en: Record<string, string> = JSON.parse(await load('locale/en.json'));
  assert.deepEqual(Object.keys(en), Object.keys(ru));
  for (const l of ['ru', 'en']) {                            // повтор JSON.parse не заметит, а текст подменится
    const names = [...(await load(`locale/${l}.json`)).matchAll(/^ *"([^"]+)":/gm)].map(m => m[1]);
    assert.equal(new Set(names).size, names.length, l);
  }
  const slots = (s: string) => (s.match(/\{\w+\}/g) ?? []).sort();
  for (const key of Object.keys(ru)) assert.deepEqual(slots(en[key]), slots(ru[key]), key);
  for (const [, key] of (await load('index.html') + await load('install.html')).matchAll(/data-i18n(?:-label|-alt)?="([^"]*)"/g)) assert.ok(key in ru, key);
});
