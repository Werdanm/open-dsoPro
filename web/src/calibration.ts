// Раздел «Калибровка»: одно известное напряжение на каждую ступень усиления и ещё одно на щуп X10. Прибор меряет и хранит поправки,
// а считает их страница: в нём на ввод чисел нет ни места, ни кнопок. Команда описана в src/core/remote.hpp, Cmd::Calibrate.
import { type Calibration, type Scope } from './scope.ts';
import { decimal, type Key, put, t } from './lang.ts';

/** volts: сколько подать, около 80% шкалы ступени; digits: знаков после запятой. Щуп меряем на четвёртой ступени: там 30 В занимают 70 кодов. */
export const kSteps = [
  { gain: 0, volts: 18, digits: 2, ranges: [10, 5], probe: false },
  { gain: 1, volts: 9, digits: 2, ranges: [2], probe: false },
  { gain: 2, volts: 4, digits: 2, ranges: [1], probe: false },
  { gain: 3, volts: 1.8, digits: 3, ranges: [0.5, 0.2], probe: false },
  { gain: 4, volts: 0.4, digits: 3, ranges: [0.1, 0.05], probe: false },
  { gain: 3, volts: 30, digits: 1, ranges: [], probe: true },
] as const;
const kProbe = 5;                                            // место щупа в списке поправок
const kLimit = 200;                                          // kVoltsLimit прошивки, 0,1%
const kFewCodes = 40, kJumpy = 24, kFresh = 5;               // меньше кодов: шаг АЦП уже больше процента; размах записи; замеров на одну поправку

/** Микровольт на код с поправками trims. */
export function uvPerCode(c: Calibration, step: number, trims: readonly number[]) {
  const s = kSteps[step], uv = c.uv[s.gain] * (1 + trims[s.gain] / 1000);
  return s.probe ? uv * c.x10 * (1 + trims[kProbe] / 1000) : uv;
}

/** Число с мультиметра: с запятой или точкой. */
export function parseVolts(text: string) {
  const s = text.trim().replace(',', '.');
  return /^\d*\.?\d+$|^\d+\.$/.test(s) && Number(s) > 0 ? Number(s) : null;
}

export type Reading = { codes: number; min: number; max: number };
/** Поправка, с которой прибор показал бы volts, или почему её не взять. trims: поправки, которые действовали бы без этого замера. */
export function solve(c: Calibration, step: number, readings: readonly Reading[], volts: number, trims: readonly number[]): number | Key {
  const codes = readings.map(r => r.codes), mean = codes.reduce((a, b) => a + b, 0) / codes.length;
  if (readings.some(r => r.min === 0 || r.max === 255)) return 'cal.clipped';
  if (readings.some(r => r.max - r.min > kJumpy) || Math.max(...codes) - Math.min(...codes) > 2) return 'cal.unstable';
  if (mean < -5) return 'cal.reversed';
  if (mean < kFewCodes) return 'cal.tooLow';
  const bare = trims.slice();
  bare[kSteps[step].probe ? kProbe : kSteps[step].gain] = 0;
  const trim = Math.round((volts * 1e6 / (mean * uvPerCode(c, step, bare)) - 1) * 1000) + 0;                   // + 0: из «минус нуля» ноль
  return Math.abs(trim) > kLimit ? 'cal.tooFar' : trim;
}

const $ = <T extends HTMLElement>(id: string) => document.getElementById(id) as T;
const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));
const percent = (v: number) => `${v > 0 ? '+' : v < 0 ? '−' : ''}${decimal((Math.abs(v) / 10).toFixed(1))}%`;

type Row = { head: HTMLButtonElement; trim: HTMLElement; body: HTMLElement; live: HTMLElement; input: HTMLInputElement; take: HTMLButtonElement; error: HTMLElement;
  taken: number | null; saved: boolean };

export class CalibrationPanel {
  private scope: Scope | null = null;
  private now: Calibration | null = null;
  private visible = false;
  private open = -1;
  private busy = false;                                      // идёт замер, запись или подстройка нуля
  private turn = 0;                                          // растёт, когда начатый опрос больше не нужен
  private seen = 0;
  private fresh: Reading[] = [];
  // Поправка щупа посчитана поверх поправки его ступени. Здесь та, при которой его меряли: сейчас и в приборе.
  private probeOver = 0;
  private probeOverSaved = 0;
  private readonly rows: Row[];
  private readonly save = $<HTMLButtonElement>('calSave');
  private readonly undo = $<HTMLButtonElement>('calUndo');
  private readonly zero = $<HTMLButtonElement>('calZero');

  constructor() {
    this.rows = kSteps.map((s, i) => this.build(s, i));
    this.save.onclick = () => void this.write();
    this.undo.onclick = () => { this.discard(); this.say(() => t('cal.undone')); this.update(); };
    this.zero.onclick = () => { if (confirm(t('cal.zeroConfirm'))) void this.adjustZero(); };
    this.setScope(null);
  }

  private build(s: typeof kSteps[number], i: number): Row {
    const make = <K extends keyof HTMLElementTagNameMap>(tag: K, name = '', text?: () => string) => {
      const el = document.createElement(tag);
      el.className = name;
      if (text) put(el, text);
      return el;
    };
    const item = make('li'), head = make('button', 'calHead'), body = make('div', 'calBody stack'), trim = make('span');
    head.type = 'button';
    head.setAttribute('aria-controls', body.id = `calBody${i}`);
    head.append(make('span', 'hint', () => String(i + 1)), make('b', '', () => t('cal.about', { volts: decimal(String(s.volts)) })),
                make('span', 'hint', () => s.probe ? t('cal.probeRanges') : t('cal.perDiv', { ranges: s.ranges.map(v => decimal(String(v))).join(t('cal.and')) })), trim);
    head.onclick = () => this.choose(this.open === i ? -1 : i);
    const line = make('div', 'row calLine'), shows = make('div'), live = make('div', 'calLive'), form = make('form', 'row');
    shows.append(make('div', 'hint', () => t('cal.scopeShows')), live);
    const label = make('label', 'row'), input = make('input'), take = make('button', 'main', () => t('cal.take'));
    input.inputMode = 'decimal';
    input.size = 7;
    input.autocomplete = 'off';
    label.append(make('span', '', () => t('cal.meter')), input);
    form.append(label, take);
    line.append(shows, form);
    const error = make('p');
    error.role = 'status';
    input.setAttribute('aria-describedby', error.id = `calError${i}`);
    input.oninput = () => this.fail(i, () => '');
    form.onsubmit = e => { e.preventDefault(); void this.take(i); };
    body.append(make('p', '', () => t(s.probe ? 'cal.hintX10' : s.gain === 0 ? 'cal.hintX1High' : 'cal.hintX1')), line, error);
    item.append(head, body);
    $('calList').append(item);
    return { head, trim, body, live, input, take, error, taken: null, saved: false };
  }

  setScope(scope: Scope | null) {
    this.scope = scope;
    this.now = null;
    this.turn++;
    this.open = -1;
    this.busy = false;
    for (const r of this.rows) { r.taken = null; r.saved = false; }
    this.say(() => scope ? '' : t('cal.connectFirst'));
    this.update();
    if (this.visible && scope) void this.load();
  }

  /** Раздел открыли или закрыли. Закрытый отпускает прибор: он возвращается к своей работе. */
  setVisible(on: boolean) {
    if (on === this.visible) return;
    this.visible = on;
    if (on) { if (this.scope && !this.now) void this.load(); } else this.choose(-1);
  }

  private say(text: () => string, bad = false) { put($('calStatus'), text); $('calStatus').classList.toggle('bad', bad); }
  private fail(i: number, text: () => string) { put(this.rows[i].error, text); this.rows[i].error.classList.add('bad'); }
  /** Поправки вместе со снятыми, но ещё не записанными. */
  private get trims() {
    const all = this.now!.trims.slice();
    this.rows.forEach((r, i) => { if (r.taken !== null && !(i === kProbe && this.stale)) all[i] = r.taken; });
    return all;
  }
  /** Ступень щупа с тех пор подстроили иначе: его поправка теперь врала бы на столько же. */
  private get stale() {
    const step = kSteps[kProbe].gain, { taken } = this.rows[kProbe], c = this.now;
    return !!c && (taken !== null || c.trims[kProbe] !== 0) && Math.abs((this.rows[step].taken ?? c.trims[step]) - this.probeOver) > 2;
  }
  private waits(i: number) { const r = this.rows[i]; return r.taken !== null && !r.saved && !(i === kProbe && this.stale); }
  /** Забыть снятое, но не записанное. Возвращает, было ли что. */
  private discard() {
    const lost = this.rows.filter(r => r.taken !== null && !r.saved);
    for (const r of lost) r.taken = null;
    this.probeOver = this.probeOverSaved;
    return lost.length > 0;
  }

  private update() {
    const c = this.now, off = !this.scope || !c || this.busy, unsaved = this.rows.some(r => r.taken !== null && !r.saved);
    this.rows.forEach((r, i) => {
      r.head.disabled = off;
      r.take.disabled = off;
      r.head.ariaExpanded = String(i === this.open);
      r.body.hidden = i !== this.open;
      const { taken, saved } = r, stale = i === kProbe && this.stale, was = c?.trims[i];
      put(r.trim, () => was === undefined ? '' : stale ? t('cal.retake') : taken === null ? percent(was) : saved ? `${percent(taken)} ✓` : `${percent(was)} → ${percent(taken)}`);
      r.trim.className = stale ? 'bad' : taken !== null ? 'calTaken' : 'hint';
    });
    this.save.disabled = off || !this.rows.some((_, i) => this.waits(i));
    this.undo.disabled = off || !unsaved;
    this.zero.disabled = off;
  }

  /** Сделать дело с прибором; остальные кнопки в это время выключены. */
  private async run(work: (scope: Scope) => Promise<void>) {
    const scope = this.scope;
    if (!scope || this.busy) return;
    this.busy = true;
    this.update();
    try { await work(scope); } catch (e) { if (scope === this.scope) this.say(() => (e as Error).message, true); } finally {
      if (scope === this.scope) { this.busy = false; this.update(); }
    }
  }

  private load() {
    return this.run(async scope => {
      const c = await scope.calibration();
      if (scope !== this.scope) return;
      if (!c) { this.say(() => t('cal.old'), true); return; }
      this.now = c;
      this.probeOver = this.probeOverSaved = c.trims[kSteps[kProbe].gain];
      this.say(() => '');
    });
  }

  private choose(i: number) {
    const scope = this.scope, turn = ++this.turn;
    this.open = i;
    this.fresh = [];
    this.seen = 0;
    for (const r of this.rows) put(r.live, () => '…');
    this.update();
    if (!scope) return;
    if (i < 0) { if (this.now) void scope.calibration('end').catch(() => {}); return; }   // связи нет: об этом скажет сама страница
    this.rows[i].input.focus();
    void this.follow(scope, i, turn);
  }

  /** Показывать, что прибор меряет сейчас, пока строка открыта. */
  private async follow(scope: Scope, i: number, turn: number) {
    const mine = () => turn === this.turn && scope === this.scope, { gain, digits } = kSteps[i];
    try {
      let c = await scope.calibration({ gain });
      while (mine()) {
        const r = c?.reading;
        if (!r || r.gain !== gain) {                         // на приборе нажали кнопку, или страница слишком долго молчала
          this.choose(-1);
          this.say(() => t('cal.interrupted'), true);
          return;
        }
        if (r.seen && r.seen !== this.seen) {
          this.seen = r.seen;
          this.fresh.push(r);
          const volts = r.codes * uvPerCode(this.now!, i, this.trims) / 1e6, clipped = r.min === 0 || r.max === 255;
          put(this.rows[i].live, () => clipped ? 'CLIP' : `${decimal(volts.toFixed(digits)).replace('-', '−')} ${t('cal.volt')}`);
        }
        await sleep(120);
        if (mine()) c = await scope.calibration();
      }
    } catch (e) { if (mine()) this.say(() => (e as Error).message, true); }
  }

  private take(i: number) {
    if (i !== this.open) return;
    const volts = parseVolts(this.rows[i].input.value), row = this.rows[i];
    if (volts === null) { this.fail(i, () => t('cal.enter')); return; }
    return this.run(async () => {
      const turn = this.turn;
      this.say(() => t('cal.measuring'));
      this.fresh = [];                                       // прежние замеры могли быть до того, как напряжение подали
      for (const from = Date.now(); this.fresh.length < kFresh;) {
        if (turn !== this.turn) return;
        if (Date.now() - from > 8000) throw new Error(t('cal.noReadings'));
        await sleep(30);
      }
      const before = this.trims, got = solve(this.now!, i, this.fresh, volts, before), about = decimal(String(kSteps[i].volts));
      this.say(() => '');
      if (typeof got === 'string') { this.fail(i, () => t(got, { volts: about })); return; }
      const fine = !this.stale;
      Object.assign(row, { taken: got, saved: false });
      if (i === kProbe) this.probeOver = before[kSteps[kProbe].gain];
      const spoiled = fine && this.stale, next = spoiled ? kProbe : this.rows.findIndex((r, j) => j > i && (r.taken === null || j === kProbe && this.stale));
      this.say(() => t(spoiled ? 'cal.takenProbe' : 'cal.taken', { row: i + 1 }));
      this.choose(next);
    });
  }

  private write() {
    return this.run(async scope => {
      const ready = this.rows.filter((_, i) => this.waits(i)), want = this.trims;
      const c = await scope.calibration({ write: want });
      if (scope !== this.scope) return;
      if (!c) throw new Error(t('cal.old'));
      this.now = c;
      if (c.error || c.trims.some((v, i) => v !== want[i])) throw new Error(t(c.error === 'foreign' ? 'cal.foreign' : 'cal.notSaved'));
      for (const r of ready) r.saved = true;
      if (ready.includes(this.rows[kProbe])) this.probeOverSaved = this.probeOver;
      this.say(() => t('cal.saved', { count: ready.length }));
    });
  }

  private adjustZero() {
    this.choose(-1);
    return this.run(async scope => {
      this.say(() => t('cal.zeroing'));
      let c = await scope.calibration('zero');
      for (const from = Date.now(); c && !c.error && c.zero === 'busy';) {
        if (Date.now() - from > 20_000) throw new Error(t('cal.noReadings'));
        await sleep(200);
        c = await scope.calibration();
      }
      if (scope !== this.scope) return;
      if (!c) throw new Error(t('cal.old'));
      this.now = c;
      if (c.error === 'foreign') throw new Error(t('cal.foreign'));
      if (c.zero !== 'done') throw new Error(t(c.zero === 'signal' ? 'cal.zeroSignal' : c.zero === 'flash' ? 'cal.notSaved' : 'cal.interrupted'));
      const lost = this.discard();                           // снято при прежнем нуле
      this.say(() => t(lost ? 'cal.zeroDoneLost' : 'cal.zeroDone'));
    });
  }
}
