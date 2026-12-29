// Просмотр записи: вверху она вся с рамкой, ниже видимая часть крупно. Двигать мышью, пальцем и ползунком, масштаб колесом и кнопками.
import { type Recording, seconds, volts } from './raw.ts';

const $ = <T extends HTMLElement>(id: string) => document.getElementById(id) as T;
const kLeast = 20;                                           // меньше точек на экране не показываем
const kLeft = 62, kBottom = 24;                              // место под подписи осей, пикселей

/** Круглый шаг сетки, 1, 2 или 5 на степень десяти: не меньше span / count. */
export function niceStep(span: number, count: number): number {
  const least = span / count, ten = 10 ** Math.floor(Math.log10(least));
  return ten * ([1, 2, 5].find(k => k * ten >= least * .9999) ?? 10);
}

export class Plot {
  from = 0;                                                  // видимая часть, номера точек, дробные
  count = 1;
  onchange = () => {};
  private r: Recording | null = null;
  private low = 0;
  private high = 1;
  private readonly whole = $<HTMLCanvasElement>('whole');
  private readonly part = $<HTMLCanvasElement>('part');
  private readonly place = $<HTMLInputElement>('place');
  private readonly cursor = $('cursor');
  private readonly probe = document.createElement('i');      // через него узнаём цвета темы: сами переменные отдают формулу
  private queued = false;

  constructor() {
    this.probe.hidden = true;
    document.body.append(this.probe);
    new ResizeObserver(() => this.redraw()).observe(this.part);
    this.place.oninput = () => this.move(+this.place.value / 1000 * (this.total - this.count));
    $('fit').onclick = () => { this.from = 0; this.count = this.total; this.redraw(); };
    $('in').onclick = () => this.zoom(1 / 2, .5);
    $('out').onclick = () => this.zoom(2, .5);
    this.part.addEventListener('wheel', e => { e.preventDefault(); this.zoom(e.deltaY > 0 ? 1.25 : .8, this.share(e)); }, { passive: false });
    let last: number | null = null;
    this.part.onpointerdown = e => { if (!e.button) { last = e.clientX; this.part.setPointerCapture(e.pointerId); } };
    this.part.onpointermove = e => {
      if (last !== null) { this.move(this.from - (e.clientX - last) / (this.part.clientWidth - kLeft) * this.count); last = e.clientX; }
      this.point(this.share(e));
    };
    this.part.onpointerup = this.part.onpointercancel = this.part.onlostpointercapture = () => { last = null; };
    this.part.onpointerleave = () => { this.cursor.textContent = ''; };
    const jump = (e: PointerEvent) => this.move(e.offsetX / this.whole.clientWidth * this.total - this.count / 2);
    this.whole.onpointerdown = e => { this.whole.setPointerCapture(e.pointerId); jump(e); };
    this.whole.onpointermove = e => { if (e.buttons) jump(e); };
  }

  show(r: Recording) {
    this.r = r;
    this.low = r.lo.reduce((a, b) => Math.min(a, b), Infinity);
    this.high = r.hi.reduce((a, b) => Math.max(a, b), -Infinity);
    const pad = Math.max((this.high - this.low) * .06, 1e-3);
    this.low -= pad;
    this.high += pad;
    this.count = this.total;
    this.from = 0;
    this.redraw();
  }

  /** Целые точки, попавшие на экран: [от, до). */
  get visible(): [number, number] { return [Math.max(0, Math.ceil(this.from)), Math.min(this.total, Math.floor(this.from + this.count) + 1)]; }

  redraw() {
    if (this.queued || !this.r) return;
    this.queued = true;
    requestAnimationFrame(() => { this.queued = false; this.draw(); });
  }

  private get total() { return this.r?.lo.length ?? 1; }
  private share(e: MouseEvent) { return Math.min(1, Math.max(0, (e.offsetX - kLeft) / (this.part.clientWidth - kLeft))); }

  private move(from: number) {
    this.from = Math.min(Math.max(from, 0), this.total - this.count);
    this.redraw();
  }

  private zoom(k: number, at: number) {
    const count = Math.min(Math.max(this.count * k, Math.min(kLeast, this.total)), this.total), centre = this.from + this.count * at;
    this.count = count;
    this.move(centre - count * at);
  }

  private point(share: number) {
    if (!this.r) return;
    const i = Math.min(this.total - 1, Math.round(this.from + share * this.count)), { lo, hi, start, step } = this.r;
    this.cursor.textContent = `${seconds(start + i * step)}: ${lo[i] === hi[i] ? volts(lo[i]) : `${volts(lo[i])} … ${volts(hi[i])}`}`;
  }

  private color(name: string) {
    this.probe.style.color = `var(--${name})`;
    return getComputedStyle(this.probe).color;
  }

  private open(canvas: HTMLCanvasElement) {
    const k = devicePixelRatio, w = canvas.clientWidth, h = canvas.clientHeight, c = canvas.getContext('2d')!;
    canvas.width = Math.round(w * k);
    canvas.height = Math.round(h * k);
    c.scale(k, k);
    return { c, w, h };
  }

  private curve(c: CanvasRenderingContext2D, from: number, count: number, x0: number, w: number, y: (v: number) => number) {
    const { lo, hi } = this.r!, last = Math.min(this.total - 1, Math.ceil(from + count));
    c.beginPath();
    if (count <= w * 2) {                                    // точек мало: обычная ломаная
      const x = (i: number) => x0 + (i - from) / count * w;
      for (let i = Math.max(0, Math.floor(from)); i <= last; i++) {
        c.lineTo(x(i), y(lo[i]));
        if (hi !== lo) c.lineTo(x(i), y(hi[i]));
      }
    } else for (let px = 0; px < w; px++) {                  // много: в каждом столбце от наименьшего до наибольшего, иначе пики пропали бы
      let a = Infinity, b = -Infinity;
      for (let i = Math.floor(from + px * count / w), end = Math.min(last, Math.floor(from + (px + 1) * count / w)); i <= end; i++) {
        if (lo[i] < a) a = lo[i];
        if (hi[i] > b) b = hi[i];
      }
      if (a > b) continue;
      c.lineTo(x0 + px + .5, y(a));
      c.lineTo(x0 + px + .5, y(b) - .5);
    }
    c.lineJoin = 'round';
    c.stroke();
  }

  private draw() {
    if (!this.r || !this.part.clientWidth) return;           // раздел скрыт
    const { start, step } = this.r, top = this.open(this.whole), { c, w, h } = this.open(this.part);
    const y = (height: number) => (v: number) => (this.high - v) / (this.high - this.low) * height;
    top.c.strokeStyle = this.color('trace');
    this.curve(top.c, 0, this.total, 0, top.w, y(top.h));
    const x = this.from / this.total * top.w, wide = Math.max(3, this.count / this.total * top.w);
    top.c.fillStyle = top.c.strokeStyle = this.color('frame');
    top.c.globalAlpha = .25;
    top.c.fillRect(x, 0, wide, top.h);
    top.c.globalAlpha = 1;
    top.c.lineWidth = 2;
    top.c.strokeRect(x + 1, 1, wide - 2, top.h - 2);

    const inner = w - kLeft, height = h - kBottom, row = y(height), t0 = start + this.from * step, span = this.count * step;
    const col = (t: number) => kLeft + (t - t0) / span * inner;
    c.font = '13px "Segoe UI", system-ui, sans-serif';
    const grid = this.color('grid'), muted = this.color('muted');
    const line = (color: string, x0: number, y0: number, x1: number, y1: number) => { c.strokeStyle = color; c.beginPath(); c.moveTo(x0, y0); c.lineTo(x1, y1); c.stroke(); };
    c.fillStyle = muted;
    c.textAlign = 'right';
    c.textBaseline = 'middle';
    const dv = niceStep(this.high - this.low, 6), dt = niceStep(span, Math.max(2, inner / 110));
    for (let i = Math.ceil(this.low / dv); i * dv <= this.high; i++) {
      const at = Math.round(row(i * dv)) + .5;
      line(i ? grid : this.color('ground'), kLeft, at, w, at);
      if (at > 7 && at < height - 5) c.fillText(volts(i * dv), kLeft - 6, at);
    }
    c.textAlign = 'center';
    c.textBaseline = 'alphabetic';
    for (let i = Math.ceil(t0 / dt); i * dt <= t0 + span; i++) {
      const at = Math.round(col(i * dt)) + .5;
      line(i || !this.r.triggered ? grid : this.color('trigger'), at, 0, at, height);
      if (at > kLeft + 24 && at < w - 28) c.fillText(seconds(i * dt), at, h - 6);
    }
    c.save();
    c.beginPath();
    c.rect(kLeft, 0, inner, height);
    c.clip();
    c.strokeStyle = this.color('trace');
    c.lineWidth = 1.5;
    this.curve(c, this.from, this.count, kLeft, inner, row);
    c.restore();
    this.place.disabled = this.count >= this.total;
    this.place.value = String(this.count < this.total ? this.from / (this.total - this.count) * 1000 : 0);
    this.onchange();
  }
}
