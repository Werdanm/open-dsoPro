// Запись сигнала из файла dsoN.gz. Формат: docs/ru/raw-format.md, то же самое читает класс Raw в tools/scope.py.
import { decimal, locale, t } from './lang.ts';
export type Recording = {
  store: number;                                             // 0 и 1 обычные точки, 2 Peak, 3 HD
  triggered: boolean;
  x10: boolean;
  ac: boolean;
  lost: number;                                              // выборок потеряно: не 0, время неверно
  step: number;                                              // секунд на точку
  start: number;                                             // время первой точки от триггера, с
  lo: Float64Array;                                          // вольты; в Peak наименьшее и наибольшее, иначе одно и то же
  hi: Float64Array;
};
const kHead = 64, kPeak = 2, kHd = 3;

export async function unpackRecording(gz: Uint8Array<ArrayBuffer>): Promise<Recording> {
  let raw: ArrayBuffer;
  try {
    raw = await new Response(new Blob([gz]).stream().pipeThrough(new DecompressionStream('gzip'))).arrayBuffer();
  } catch { throw new Error(t('raw.cannotUnpack')); }
  return parseRecording(new Uint8Array(raw));
}

export function parseRecording(d: Uint8Array): Recording {
  if (d.length < kHead || String.fromCharCode(...d.subarray(0, 4)) !== 'DSOR') throw new Error(t('raw.notRecording'));
  if (d[4] !== 1) throw new Error(t('raw.unknownFormat', { format: d[4] }));
  const v = new DataView(d.buffer, d.byteOffset, d.length), store = d[5], n = v.getUint32(8, true), period = v.getUint32(12, true), clock = v.getUint32(20, true);
  const body = d.subarray(kHead), uv = v.getInt32(36, true), ground = v.getInt16(40, true);
  if (store > kHd || !n || !period || !clock || body.length !== n * (store >= kPeak ? 2 : 1)) throw new Error(t('raw.badLength'));
  const step = period / clock, trigger = Number(v.getBigInt64(24, true)) / 65536, volts = (code: number) => (code - ground) * uv / 1e6;
  const lo = new Float64Array(n), hi = store === kPeak ? new Float64Array(n) : lo;
  for (let i = 0, code = 0; i < n; i++) {
    code = store === kHd ? code + (body[i] | body[n + i] << 8) & 0xFFFF : code + body[i] & 255;
    lo[i] = volts(store === kHd ? code / 16 : code);
    if (store === kPeak) hi[i] = volts(code + body[n + i]);
  }
  return { store, triggered: !!(d[6] & 1), x10: !!(d[6] & 2), ac: !!(d[6] & 4), lost: v.getUint32(32, true), step, start: -trigger * step, lo, hi };
}

/** Точки [from, to) таблицей. excel: русский Excel открывает двойным щелчком, иначе обычный CSV для программ. */
export function toCsv(r: Recording, from: number, to: number, excel: boolean): string {
  const number = (v: number, digits: number) => { const s = v.toFixed(digits); return excel ? s.replace('.', ',') : s; };
  const peak = r.store === kPeak, sep = excel ? ';' : ',';
  const names = excel ? [t('raw.columnTime'), ...peak ? [t('raw.columnMin'), t('raw.columnMax')] : [t('raw.columnVolts')]] : ['time_s', ...peak ? ['min_v', 'max_v'] : ['volts']];
  const lines = [names.join(sep)];
  for (let i = from; i < to; i++) {
    const row = [number(r.start + i * r.step, 10), number(r.lo[i], 4)];
    if (peak) row.push(number(r.hi[i], 4));
    lines.push(row.join(sep));
  }
  return (excel ? '\uFEFF' : '') + lines.join('\r\n') + '\r\n';  // по метке в начале Excel узнаёт UTF-8
}

const comma = (s: string) => decimal(s).replace('-', '−');
function scaled(v: number, units: [number, string][], digits: number) {
  const [k, unit] = units.find(([k]) => Math.abs(v) >= k * .9995) ?? units[units.length - 1];
  return `${comma(String(+(v / k).toPrecision(digits)))} ${unit}`;
}
export const seconds = (v: number, digits = 4) => v ? scaled(v, [[1, t('unit.second')], [1e-3, t('unit.millisecond')], [1e-6, t('unit.microsecond')], [1e-9, t('unit.nanosecond')]], digits) : '0';
export const volts = (v: number, digits = 3) => v ? scaled(v, [[1, t('unit.volt')], [1e-3, t('unit.millivolt')]], digits) : '0';

export function describe(r: Recording): string {
  const kind = r.store === kPeak ? 'Peak' : r.store === kHd ? 'HD' : '';
  return [t('raw.points', { count: r.lo.length.toLocaleString(locale()) }), t('raw.total', { time: seconds(r.lo.length * r.step) }),
    t('raw.step', { time: seconds(r.step) }), kind, r.ac ? 'AC' : 'DC', r.x10 ? t('raw.probeX10') : t('raw.probeX1'),
    r.triggered ? t('raw.triggered') : t('raw.untriggered'), r.lost ? t('raw.lost', { count: r.lost }) : ''].filter(Boolean).join(', ');
}
