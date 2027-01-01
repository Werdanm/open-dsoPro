// Две строки наверху страницы: что в приборе, из-за чего связи нет и что предлагает кнопка.
import assert from 'node:assert/strict';
import { test } from 'node:test';
import { type Dap, NoBoard, Taken, TransferError } from '../src/dap.ts';
import { recognize } from '../src/flash.ts';
import { t } from '../src/lang.ts';
import { blame, type ScopeKind, view } from '../src/state.ts';

const kFlash = 0x0800_0000, kSize = 256 * 1024, kObr = 0x4002_201C;

/** Прибор, у которого можно только прочитать flash. Под защитой она отвечает отказом с кодом 4, как настоящий сток. */
function scope(fill: (flash: Buffer) => void, locked = false) {
  const flash = Buffer.alloc(kSize, 0xFF);
  fill(flash);
  const reads: number[] = [];
  const read = async (at: number, count: number) => {
    reads.push(at);
    if (at === kObr) return Uint32Array.of(locked ? 0x03FF_FFFE : 0x03FF_FFFC);
    if (locked || at < kFlash || at + count * 4 > kFlash + kSize) throw new TransferError(4, 0);
    return Uint32Array.from({ length: count }, (_, i) => flash.readUInt32LE(at - kFlash + i * 4));
  };
  return { dap: { read } as unknown as Dap, reads };
}
const vectors = (f: Buffer) => { f.writeUInt32LE(0x2000_BFB0, 0); f.writeUInt32LE(0x0800_020D, 4); };

test('что в приборе: свежая и старая open-dsoPro, сток, чужая, недописанная', async () => {
  const locked = scope(vectors, true);
  assert.deepEqual(await recognize(locked.dap), { kind: 'stock' });
  assert.deepEqual(locked.reads, [kObr], 'защищённую flash не читаем: отказ похож на сбой связи');
  assert.deepEqual(await recognize(scope(f => { vectors(f); f.write('NOT FINAL !!!', 0x5731); }).dap), { kind: 'stock' });
  assert.deepEqual(await recognize(scope(vectors).dap), { kind: 'foreign' });
  assert.deepEqual(await recognize(scope(() => {}).dap), { kind: 'interrupted' });
  assert.deepEqual(await recognize(scope(f => { vectors(f); f.write('dopoimg1', 0x134); f.writeUInt32LE(kFlash + 4096, 0x13C); f.write('0.5\0\0\0\0\0', 0x140); }).dap),
    { kind: 'ours', version: '0.5' });
  assert.deepEqual(await recognize(scope(f => { vectors(f); f.writeUInt32LE(0x4F73_6444, 0x9000); f.writeUInt32LE(0x3178_6F42, 0x9004); }).dap), { kind: 'ours' });
});

test('из-за чего связи нет', () => {
  assert.equal(blame(new NoBoard('кабель')), 'none');
  assert.equal(blame(new Taken('занят')), 'taken');
  assert.equal(blame(new TransferError(7, 0)), 'silent');
  assert.equal(blame(new TransferError(4, 0)), 'failed');
  assert.equal(blame(new Error('другое')), 'failed');
});

test('кнопка осциллографа', () => {
  const kinds: ScopeKind[] = ['none', 'idle', 'looking', 'silent', 'stock', 'foreign', 'interrupted', 'on', 'taken', 'failed', 'work'];
  for (const k of kinds) {
    const v = view(k, 'screen');
    assert.equal(!v.button, !v.act, k);
    if (!['on', 'failed', 'work'].includes(k)) assert.ok(v.text && t(v.text), k);
  }
  assert.equal(view('stock', 'screen').act, 'stock');
  assert.equal(view('stock', 'stock').act, 'find', 'раздел уже открыт');
  assert.equal(view('interrupted', 'firmware').act, 'find');
  for (const [k, tab] of [['stock', 'stock'], ['foreign', 'stock'], ['interrupted', 'firmware']] as const) {
    const here = t(view(k, tab).text!);
    assert.notEqual(here, t(view(k, 'screen').text!), k);
    assert.doesNotMatch(here, /раздел/, `${k}: нужный раздел уже открыт`);
  }
  assert.equal(view('none', 'screen').act, undefined);
});
