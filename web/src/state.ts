// Что написано в двух строках наверху страницы: «Плата ESP32» и «Осциллограф», и что делает кнопка осциллографа.
// Здесь только решения, без разметки: рисует main.ts.
import { NoBoard, Taken, TransferError } from './dap.ts';
import type { Key } from './lang.ts';

/** none: платы ещё нет, искать нечем. idle: не ищем, потому что не просили. work: прибор занят записью или копией. */
export type ScopeKind = 'none' | 'idle' | 'looking' | 'silent' | 'stock' | 'foreign' | 'interrupted' | 'on' | 'taken' | 'failed' | 'work';
export type Act = 'find' | 'stop' | 'stock' | 'firmware';    // последние два открывают раздел
export type Mark = 'off' | 'busy' | 'on' | 'note' | 'bad';   // цвет огонька
type View = { mark: Mark; text?: Key; button?: Key; act?: Act };   // text нет: его дают вместе с состоянием

const kScope: Record<ScopeKind, View> = {
  none: { mark: 'off', text: 'link.none' },
  idle: { mark: 'off', text: 'link.idle', button: 'link.find', act: 'find' },
  looking: { mark: 'busy', text: 'link.looking' },
  silent: { mark: 'bad', text: 'link.silent', button: 'link.again', act: 'find' },
  stock: { mark: 'note', text: 'link.stock', button: 'link.install', act: 'stock' },
  foreign: { mark: 'note', text: 'link.foreign', button: 'link.openStock', act: 'stock' },
  interrupted: { mark: 'bad', text: 'link.interrupted', button: 'link.finish', act: 'firmware' },
  on: { mark: 'on', button: 'link.stop', act: 'stop' },
  taken: { mark: 'note', text: 'link.taken', button: 'link.retake', act: 'find' },
  failed: { mark: 'bad', button: 'link.retake', act: 'find' },
  work: { mark: 'busy' },
};

/** Что сказать, когда нужный раздел уже открыт: звать в него поздно, дальше читать здесь же. */
const kHere: Partial<Record<ScopeKind, [tab: string, text: Key]>> = {
  stock: ['stock', 'link.stockHere'],
  foreign: ['stock', 'link.foreignHere'],
  interrupted: ['firmware', 'link.interruptedHere'],
};

/** tab: открытый раздел. Кнопка «открыть раздел» в нём самом бесполезна, вместо неё предлагаем поискать прибор снова. */
export function view(kind: ScopeKind, tab: string): View {
  const v = kScope[kind], here = kHere[kind];
  return here?.[0] === tab ? { ...v, text: here[1], button: 'link.again', act: 'find' } : v;
}

/** Из-за чего связи с прибором нет. none: дело в плате, а не в нём. */
export function blame(e: unknown): 'none' | 'taken' | 'silent' | 'failed' {
  return e instanceof NoBoard ? 'none' : e instanceof Taken ? 'taken' : e instanceof TransferError && e.silent ? 'silent' : 'failed';
}
