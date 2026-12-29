// Экран прибора, нарисованный здесь по описанию из прошивки (App::reportScreen в src/core/app.cpp и Cmd::Curve в src/core/remote.hpp).
// Размеры и расположение повторяют src/core/view.cpp и app.cpp, поэтому картинка похожа на прибор, но чётче.
import { kHeight, kWidth } from './scope.ts';

export const kColumns = 300;
export type Frame = {
  fields: Map<string, string>;
  texts: { x: number; y: number; font: number; color: number; text: string }[];
  beam: Uint16Array;                                         // наименьший и наибольший код × 16 каждого столбца; первый больше = пусто
  ref: Uint16Array | null;
};

const kFieldX = 10, kFieldY = 20, kFieldH = 200, kDivX = 25, kDivY = 25;
const kColors = ['bg', 'grid', 'axis', 'frame', 'trace', 'traceDim', 'text', 'muted', 'bar', 'plaque', 'plaqueText', 'focus', 'focusText',
  'time', 'volt', 'trigger', 'ground', 'cursor', 'run', 'stop', 'wait', 'bad', 'ref'] as const;   // порядок полей Theme в paint.hpp
type Theme = Record<typeof kColors[number], string>;
const Focus = { Scale: 0, Position: 1, Level: 2 } as const;

/** Буквы прибора: 1...9 значки, с 128 кириллица (core/lang.hpp). Значки фронтов и глаз рисует icon(). */
export function decode(bytes: Uint8Array): string {
  let s = '';
  for (const b of bytes)
    s += b === 5 ? 'Δ' : b === 6 ? '›' : b === 7 ? '✓' : b === 127 ? 'µ' : b < 128 ? String.fromCharCode(b)
      : b < 192 ? String.fromCharCode(0x410 + b - 128) : b === 192 ? 'Ё' : b === 193 ? 'ё' : '?';
  return s;
}

export function parse(text: Uint8Array, beam: Uint16Array, ref: Uint16Array | null): Frame {
  const fields = new Map<string, string>(), texts: Frame['texts'] = [];
  for (const line of decode(text).split('\n')) {
    const at = line.indexOf('=');
    if (at < 0) continue;
    const name = line.slice(0, at), value = line.slice(at + 1);
    if (name !== 'text') { fields.set(name, value); continue; }
    const [, x, y, font, color, s] = /^(-?\d+),(-?\d+),(\d+),(\d+),(.*)$/.exec(value) ?? [];
    if (s) texts.push({ x: +x, y: +y, font: +font, color: +color, text: s });
  }
  return { fields, texts, beam, ref };
}

export const css = (c: number) => `rgb(${(c >> 11) * 255 / 31 | 0} ${(c >> 5 & 63) * 255 / 63 | 0} ${(c & 31) * 255 / 31 | 0})`;

function theme(hex: string): Theme {
  return Object.fromEntries(kColors.map((name, i) => [name, css(parseInt(hex.slice(i * 4, i * 4 + 4), 16) || 0)])) as Theme;
}

export class Painter {
  private readonly c: CanvasRenderingContext2D;
  private readonly k: number;                                // точек холста на пиксель прибора
  private readonly held: CanvasRenderingContext2D;           // негаснущее послесвечение
  private trail: { at: number; path: Beam }[] = [];        // гаснущее: прошлые кривые
  private place = '';                                        // масштаб, при котором они накоплены
  private last: Beam | null = null;
  private lastBeam: Uint16Array | null = null;

  constructor(canvas: HTMLCanvasElement) {
    this.c = canvas.getContext('2d')!;
    this.k = canvas.width / kWidth;
    const layer = document.createElement('canvas');
    layer.width = canvas.width;
    layer.height = canvas.height;
    this.held = layer.getContext('2d')!;
  }

  draw(f: Frame) {
    const c = this.c, num = (name: string) => Number(f.fields.get(name) ?? 0), str = (name: string) => f.fields.get(name) ?? '';
    const t = theme(str('theme')), focus = num('focus');
    c.setTransform(this.k, 0, 0, this.k, 0, 0);
    c.globalAlpha = 1;
    c.fillStyle = t.bar;
    c.fillRect(0, 0, kWidth, kHeight);
    this.field(f, t, num, focus);
    for (const i of f.texts) {
      const w = i.text.length * (7 + i.font);
      c.globalAlpha = 17 / 32;                               // показания читаются и поверх луча
      c.fillStyle = t.bg;
      c.fillRect(i.x - 1, i.y, w + 2, 2 * (7 + i.font));
      c.globalAlpha = 1;
      this.text(i.text, i.x, i.y, 7 + i.font, css(i.color));
    }
    if (f.fields.has('pop_value')) this.popup(str('pop_name'), str('pop_value'), css(num('pop_color')), num('pop_small') === 1, t);

    const top = (x: number, w: number, s: string, color: string, on: boolean) =>
      this.plaque(x, 0, w, 17, s, on ? t.focus : t.bar, on ? t.focusText : color, on ? t.focus : color);
    const low = (x: number, w: number, s: string, on = false) => this.plaque(x, 222, w, 18, s, on ? t.focus : t.plaque, on ? t.focusText : t.plaqueText);
    this.plaque(0, 0, 52, 17, str('state'), css(num('state_color')), '#fff');
    top(54, 74, str('time'), t.time, focus === Focus.Scale);
    top(206, 74, str('volt'), t.volt, focus === Focus.Scale);
    this.memory(num, t, focus);
    this.battery(num('battery'), t);
    low(0, 62, str('mode'));
    low(64, 35, num('x10') ? 'X10' : 'X1');
    low(101, 26, num('ac') ? 'AC' : 'DC');
    low(129, 80, str('trigger'), focus === Focus.Level);
    low(211, 36, str('points'));
    low(249, 71, str('rate'));
  }

  private field(f: Frame, t: Theme, num: (name: string) => number, focus: number) {
    const c = this.c, line = (x: number, y: number, w: number, h: number) => c.fillRect(x, y, w, h);
    const ground = num('ground_y'), level = num('level_y'), trig = num('trig_x');
    c.save();
    c.translate(kFieldX, kFieldY);
    c.fillStyle = t.frame;
    line(-1, -1, kColumns + 2, kFieldH + 2);
    c.fillStyle = t.bg;
    line(0, 0, kColumns, kFieldH);
    // Метки: слева ноль вольт, справа уровень триггера.
    const mark = (x: number, dir: number, y: number, color: string) => {
      const row = Math.min(Math.max(y, 0), kFieldH - 1) + .5;
      c.fillStyle = color;
      c.beginPath();
      c.moveTo(x, row); c.lineTo(x + dir * 6, row - 5.5); c.lineTo(x + dir * 8, row - 5.5); c.lineTo(x + dir * 8, row + 5.5); c.lineTo(x + dir * 6, row + 5.5);
      c.fill();
    };
    mark(-1.5, -1, ground, focus === Focus.Position ? t.focus : t.ground);
    mark(kColumns + 1.5, 1, level, focus === Focus.Level ? t.focus : t.trigger);
    c.beginPath();
    c.rect(0, 0, kColumns, kFieldH);
    c.clip();

    const grid = num('grid');
    if (grid < 2) {
      if (!grid) {
        c.fillStyle = t.grid;
        for (let x = 0; x < kColumns; x += kDivX) for (let y = 5; y < kFieldH; y += 5) line(x, y, 1, 1);
        for (let x = 0; x < kColumns; x += 6) for (let y = kDivY; y < kFieldH; y += kDivY) line(x, y, 1, 1);
      }
      c.fillStyle = t.axis;
      line(kColumns / 2, 0, 1, kFieldH);
      line(0, kFieldH / 2, kColumns, 1);
      for (let y = 5; y < kFieldH; y += 5) line(kColumns / 2 - 2, y, 5, 1);
      for (let x = 0; x < kColumns; x += 6) line(x, kFieldH / 2 - 2, 1, 5);
    }
    c.globalAlpha = .3;                                      // чего АЦП не видит
    c.fillStyle = t.muted;
    line(0, 0, kColumns, num('seen_top'));
    line(0, num('seen_bottom'), kColumns, kFieldH - num('seen_bottom'));
    c.globalAlpha = focus === Focus.Level ? 1 : .56;
    c.fillStyle = t.trigger;
    for (let x = 0; x < kColumns; x += 6) line(x, level, 3, 1);
    if (trig >= 0 && trig < kColumns) {
      c.globalAlpha = .44;
      for (let y = 0; y < kFieldH; y += 2) line(trig, y, 1, 1);
      c.globalAlpha = 1;
      c.fillStyle = focus === Focus.Position ? t.focus : t.trigger;
      c.beginPath();
      c.moveTo(trig - 6.5, 0); c.lineTo(trig + 7.5, 0); c.lineTo(trig + .5, 7);
      c.fill();
    }
    c.globalAlpha = 1;
    if (f.ref) this.stroke(c, trace(f.ref, num('ref_px_q12'), num('ref_ground'), ground, 0, false), t.ref, 0);
    this.beam(f, num, num('dim') ? t.traceDim : t.trace);
    if (f.fields.has('cur_on')) {
      const on = num('cur_on');
      c.fillStyle = t.cursor;
      for (let i = 0; i < 2; i++) {
        const x = num(`cur_x${i}`), y = num(`cur_y${i}`);
        for (let r = 0; r < kFieldH; r += 4) line(x, r, 1, on === i ? 4 : 2);
        for (let r = 0; r < kColumns; r += 4) line(r, y, on === i + 2 ? 4 : 2, 1);
      }
    }
    c.restore();
  }

  /** Послесвечение копится здесь, а не в приборе: видно только те кривые, что дошли до страницы. */
  private beam(f: Frame, num: (name: string) => number, color: string) {
    const c = this.c, dot = num('dot'), fade = num('fade_ms'), now = performance.now();
    const place = ['time', 'volt', 'px_q12', 'ground_y', 'trig_x', 'fade_ms', 'dot', 'phosphor', 'theme'].map(n => f.fields.get(n)).join();
    const same = place === this.place && !!this.lastBeam && f.beam.every((v, i) => v === this.lastBeam![i]);
    if (place !== this.place) {
      this.place = place;
      this.trail = [];
      this.last = null;
      this.held.setTransform(1, 0, 0, 1, 0, 0);
      this.held.clearRect(0, 0, this.held.canvas.width, this.held.canvas.height);
    }
    const path = same ? this.last! : trace(f.beam, num('px_q12'), num('ground'), num('ground_y'), dot, !!num('phosphor'));
    if (fade >= 0 && !same && this.last) {                   // прошлая кривая уходит в послесвечение
      if (fade) this.trail.push({ at: now, path: this.last });
      else {
        this.held.setTransform(this.k, 0, 0, this.k, kFieldX * this.k, kFieldY * this.k);
        this.held.globalAlpha = .25;
        this.stroke(this.held, this.last, color, dot);
      }
    }
    this.last = path;
    this.lastBeam = f.beam;
    if (fade > 0) {
      this.trail = this.trail.filter(p => now - p.at < fade).slice(-300);
      for (const p of this.trail) {
        c.globalAlpha = .35 * (1 - (now - p.at) / fade);
        this.stroke(c, p.path, color, dot);
      }
    } else if (!fade) {
      c.globalAlpha = .7;
      c.drawImage(this.held.canvas, -kFieldX, -kFieldY, kWidth, kHeight);
    }
    c.globalAlpha = 1;
    this.stroke(c, path, color, dot);
  }

  private stroke(c: CanvasRenderingContext2D, path: Beam, color: string, dot: number) {
    const alpha = c.globalAlpha;
    c.strokeStyle = color;
    c.lineWidth = dot > 1 ? 3 : 1.6;
    c.lineJoin = c.lineCap = 'round';
    path.forEach((p, i) => { c.globalAlpha = alpha * kPale[i]; c.stroke(p); });
    c.globalAlpha = alpha;
  }

  private memory(num: (name: string) => number, t: Theme, focus: number) {
    const c = this.c, x = 130, trig = num('mem_trig');
    c.strokeStyle = focus === Focus.Position ? t.focus : t.frame;
    c.lineWidth = 1;
    c.beginPath();
    c.roundRect(x + .5, .5, 73, 16, 2);
    c.stroke();
    c.fillStyle = t.muted;
    c.fillRect(x + 6, 8, 62, 1);
    c.fillStyle = t.trace;
    c.fillRect(x + 6 + num('mem_from'), 6, num('mem_to') - num('mem_from'), 5);
    c.fillStyle = t.trigger;
    if (trig >= 0) c.fillRect(x + 6 + trig, 3, 1, 11);
  }

  private battery(percent: number, t: Theme) {
    const c = this.c, x = 287, color = percent === -2 ? t.time : percent < 0 ? t.muted : percent <= 15 ? t.bad : t.text;
    c.strokeStyle = c.fillStyle = color;
    c.lineWidth = 1;
    c.strokeRect(x + .5, 2.5, 27, 12);
    c.fillRect(x + 28, 6, 2, 5);
    if (percent === -2) {
      c.beginPath();
      for (const [px, py] of [[16, 4], [10, 9], [13.5, 9], [11, 13], [18, 7.5], [14, 7.5]]) c.lineTo(x + px, py);
      c.fill();
    } else if (percent >= 0) {
      c.globalAlpha = .34;
      c.fillRect(x + 2, 4, 24 * percent / 100, 9);
      c.globalAlpha = 1;
      this.text(String(percent), x + 14 - String(percent).length * 3.5, 1, 7, color);
    }
  }

  private popup(name: string, value: string, color: string, small: boolean, t: Theme) {
    const c = this.c;
    if (small) {
      const s = name ? `${name}: ${value}` : value, w = s.length * 9 + 16, x = kFieldX + (kColumns - w) / 2;
      this.plaque(x, kFieldY - 1 + 14, w, 24, s, color, t.focusText);
      return;
    }
    const w = Math.max(value.length * 23, name.length * 12) + 24, h = 80, x = kFieldX + (kColumns - w) / 2, y = kFieldY - 1 + (kFieldH + 2 - h) / 2;
    c.beginPath();
    c.roundRect(x, y, w, h, 4);
    c.fillStyle = t.bg;
    c.fill();
    c.globalAlpha = .6;
    c.fillStyle = t.plaque;
    c.fill();
    c.globalAlpha = 1;
    c.strokeStyle = color;
    c.stroke();
    this.text(name, x + (w - name.length * 12) / 2, y + 5, 12, t.plaqueText);
    this.text(value, x + (w - value.length * 23) / 2, y + 28, 23, color);
  }

  private plaque(x: number, y: number, w: number, h: number, s: string, fill: string, color: string, border = fill) {
    const c = this.c;
    c.beginPath();
    c.roundRect(x + 1.5, y + .5, w - 3, h - 1, 3);
    c.fillStyle = fill;
    c.fill();
    c.strokeStyle = border;
    c.lineWidth = 1;
    c.stroke();
    const cell = [9, 8, 7].find(n => s.length * n <= w - 4) ?? 7;
    this.text(s, x + (w - s.length * cell) / 2, y + h / 2 - cell, cell, color);
  }

  /** Каждая буква в своей клетке cell × 2cell, как на приборе: ширина шрифта браузера ни на что не влияет. */
  private text(s: string, x: number, y: number, cell: number, color: string) {
    const c = this.c;
    c.fillStyle = c.strokeStyle = color;
    c.font = `600 ${cell * 1.62}px ui-monospace, Consolas, "Roboto Mono", monospace`;
    c.textAlign = 'center';
    c.textBaseline = 'alphabetic';
    for (let i = 0; i < s.length; i++, x += cell) {
      const code = s.charCodeAt(i);
      if (code < 32) this.icon(code, x, y, cell);
      else c.fillText(s[i], x + cell / 2, y + cell * 1.53, cell * 1.05);
    }
  }

  /** 1 фронт, 2 спад, 3 импульс, 4 провал, 8 и 9 половины глаза. */
  private icon(code: number, x: number, y: number, w: number) {
    const c = this.c, top = y + w * .48, bot = y + w * 1.52, m = x + w / 2;
    const line = (...p: number[]) => { c.beginPath(); for (let i = 0; i < p.length; i += 2) c.lineTo(p[i], p[i + 1]); c.stroke(); };
    const tip = (a: number, b: number) => { c.beginPath(); c.moveTo(m - 2.4, y + w * a); c.lineTo(m + 2.4, y + w * a); c.lineTo(m, y + w * b); c.fill(); };
    c.lineWidth = 1.35;
    c.lineJoin = 'round';
    c.lineCap = 'butt';
    if (code === 1) { line(x + .4, bot, m, bot, m, top, x + w - .4, top); tip(1.12, .72); }
    if (code === 2) { line(x + .4, top, m, top, m, bot, x + w - .4, bot); tip(.88, 1.28); }
    if (code === 3) line(x + .2, bot, x + 1.8, bot, x + 1.8, top, x + w - 1.8, top, x + w - 1.8, bot, x + w - .2, bot);
    if (code === 4) line(x + .2, top, x + 1.8, top, x + 1.8, bot, x + w - 1.8, bot, x + w - 1.8, top, x + w - .2, top);
    if (code === 8) {                                        // глаз шириной в две буквы целиком, 9 пропускаем
      const cy = y + w * .96;
      c.beginPath();
      c.moveTo(x + 1, cy);
      c.quadraticCurveTo(x + w, y - w * .1, x + 2 * w - 1, cy);
      c.quadraticCurveTo(x + w, y + w * 2.02, x + 1, cy);
      c.stroke();
      c.beginPath();
      c.arc(x + w, cy, w * .26, 0, 7);
      c.fill();
    }
  }
}

type Beam = Path2D[];                                        // по одному пути на каждую яркость из kPale
const kPale = [1, .7, .45, .25, .14], kLong = [4, 7, 14, 30];   // штрих длиннее kLong[i] рисуется яркостью kPale[i + 1]

/**
 * Столбцы в линию: внутри столбца от одного края к другому, к соседнему по ближнему краю. dot: отдельные точки.
 * phosphor: яркость оцениваем по высоте. Чем длиннее штрих, тем меньше времени луч был в каждой его точке, а у краёв он
 * обычно задерживается. Прибор считает её точно, по записи, но записи здесь нет.
 */
function trace(col: Uint16Array, pxQ12: number, ground: number, groundY: number, dot: number, phosphor: boolean): Beam {
  const paths = kPale.map(() => new Path2D()), row = (code: number) => groundY + .5 - (code / 16 - ground) * pxQ12 / 4096;
  const line = (x0: number, y0: number, x1: number, y1: number, ends: boolean) => {
    const long = Math.abs(y1 - y0), pale = phosphor && !dot ? kLong.filter(n => long > n).length : 0, p = paths[pale];
    p.moveTo(x0, y0);
    p.lineTo(x1, y0 === y1 ? y1 + .01 : y1);                 // отрезок нулевой длины не рисуется
    if (!pale || !ends) return;
    for (const [y, d] of [[y0, y1 - y0], [y1, y0 - y1]]) { paths[0].moveTo(x0, y); paths[0].lineTo(x0, y + Math.sign(d)); }
  };
  let y = NaN;                                               // где остановились, NaN = соединять не с чем
  for (let i = 0; i < kColumns; i++) {
    const lo = col[i * 2], hi = col[i * 2 + 1], x = i + .5;
    if (lo > hi) { y = NaN; continue; }
    let a = row(lo), b = row(hi);
    if (Math.abs(b - y) < Math.abs(a - y)) [a, b] = [b, a];
    if (!dot && !Number.isNaN(y)) line(x - 1, y, x, a, false);
    line(x, a, x, b, true);
    y = b;
  }
  return paths;
}
