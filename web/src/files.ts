// Файлы, сохранённые на приборе: список, просмотр, скачивание, запись в таблицу, удаление.
import { Plot } from './plot.ts';
import { describe, type Recording, toCsv, unpackRecording } from './raw.ts';
import { type Scope, type StoredFile } from './scope.ts';

const $ = <T extends HTMLElement>(id: string) => document.getElementById(id) as T;
const name = (f: StoredFile) => `dso${f.number}.${f.ext}`;    // как у scope.py get
const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));
const kb = (bytes: number) => `${(bytes / 1000).toFixed(1).replace('.', ',')} КБ`;
const kWhat = { png: 'снимок', gz: 'запись' };

type Group = { number: number; files: StoredFile[]; box: HTMLInputElement; row: HTMLLIElement };   // запись и снимок под одним номером

export function save(file: string, blob: Blob) {
  const a = document.createElement('a');
  a.href = URL.createObjectURL(blob);
  a.download = file;
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 60_000);
}

/** Переключатель из нескольких кнопок, нажата одна. */
function choice<T>(id: string, options: [T, string][], value: T, pick: (value: T) => void) {
  const buttons = options.map(([v, text]) => {
    const b = document.createElement('button');
    b.type = 'button';
    b.textContent = text;
    b.ariaPressed = String(v === value);
    b.onclick = () => { for (const other of buttons) other.ariaPressed = String(other === b); pick(v); };
    return b;
  });
  $(id).replaceChildren(...buttons);
}

export class FilePanel {
  private readonly status = $('fileStatus');
  private readonly reload = $<HTMLButtonElement>('reload');
  private readonly all = $<HTMLButtonElement>('all');
  private readonly download = $<HTMLButtonElement>('download');
  private readonly remove = $<HTMLButtonElement>('remove');
  private readonly removeOne = $<HTMLButtonElement>('removeOne');
  private readonly viewer = $('viewer');
  private readonly about = $('about');
  private readonly picture = $<HTMLImageElement>('picture');
  private readonly plot = new Plot();
  private scope: Scope | null = null;
  private visible = false;
  private loaded = false;
  private busy = false;
  private groups: Group[] = [];
  private group: Group | null = null;                        // открытый номер
  private recording: Recording | null = null;
  private readonly data = new Map<StoredFile, Uint8Array<ArrayBuffer>>();   // уже скачанное, до следующего чтения списка
  private opening: Promise<unknown> = Promise.resolve();
  private ticket = 0;                                        // растёт с каждым открытием: опоздавшее не показываем
  private windowOnly = false;
  private excel = true;

  constructor() {
    this.reload.onclick = () => void this.run(s => this.load(s));
    this.all.onclick = () => {
      const on = this.groups.some(g => !g.box.checked);
      for (const g of this.groups) g.box.checked = on;
      this.update();
    };
    this.download.onclick = () => void this.run(s => this.fetch(s, this.chosen));
    this.remove.onclick = () => void this.run(s => this.erase(s, this.chosen));
    this.removeOne.onclick = () => void this.run(s => this.erase(s, this.group?.files ?? []));
    $('gz').onclick = $('png').onclick = () => { const f = this.shown; if (f && this.data.has(f)) this.keep(f, this.data.get(f)!); };
    $('csv').onclick = () => {
      if (!this.recording || !this.group) return;
      const [from, to] = this.span;
      save(`dso${this.group.number}.csv`, new Blob([toCsv(this.recording, from, to, this.excel)], { type: 'text/csv' }));
    };
    choice('spans', [[false, 'Вся запись'], [true, 'Видимая часть']], this.windowOnly, v => { this.windowOnly = v; this.sample(); });
    choice('formats', [[true, 'Для Excel: 0,5'], [false, 'Обычный CSV: 0.5']], this.excel, v => { this.excel = v; this.sample(); });
    this.plot.onchange = () => this.sample();
  }

  setScope(scope: Scope | null) {
    this.scope = scope;
    this.loaded = false;
    this.show([]);
    this.say(scope ? '' : 'Сначала подключитесь к прибору');
    this.refresh();
  }

  /** Раздел открыли или закрыли. */
  setVisible(on: boolean) {
    this.visible = on;
    if (on) this.plot.redraw();
    this.refresh();
  }

  /** Тема страницы сменилась. */
  repaint() { this.plot.redraw(); }

  private refresh() { if (this.visible && this.scope && !this.loaded) void this.run(s => this.load(s)); }
  private say(text: string, bad = false) { this.status.textContent = text; this.status.classList.toggle('bad', bad); }
  private get chosen() { return this.groups.filter(g => g.box.checked).flatMap(g => g.files); }
  private get span(): [number, number] { return this.windowOnly ? this.plot.visible : [0, this.recording?.lo.length ?? 0]; }

  private update() {
    const off = !this.scope || this.busy;
    this.reload.disabled = this.removeOne.disabled = off;
    this.all.disabled = off || !this.groups.length;
    this.download.disabled = this.remove.disabled = off || !this.chosen.length;
    for (const g of this.groups) g.box.disabled = off;
  }

  /** Одно действие за раз. Прибор могли отключить посреди него: тогда об ошибке уже сказано выше. */
  private async run(work: (scope: Scope) => Promise<void>) {
    const scope = this.scope;
    if (!scope || this.busy) return;
    this.busy = true;
    this.update();
    try {
      while (!scope.keys.quiet) await sleep(20);             // посреди короткого нажатия прибор занимать нельзя
      await work(scope);
    } catch (e) {
      if (scope === this.scope) this.say((e as Error).message, true);
    } finally {
      this.busy = false;
      this.update();
      if (scope !== this.scope) this.refresh();              // уже новое подключение
    }
  }

  private async load(scope: Scope, first = '', bad = false) {
    if (!first) this.say('Читаю список…');
    const { list, free } = await scope.files();
    if (scope !== this.scope) return;
    this.loaded = true;
    const open = this.group?.number;
    this.show(list);
    this.say([first, list.length ? `Файлов: ${list.length}` : 'Файлов нет', free === null ? '' : `свободно ${free} КБ`].filter(Boolean).join(', '), bad);
    const next = this.groups.find(g => g.number === open) ?? this.groups[0];
    if (next) this.open(next);
  }

  private show(list: StoredFile[]) {
    this.ticket++;
    this.data.clear();                                       // номер удалённого файла прибор может отдать новому
    this.group = this.recording = null;
    this.viewer.hidden = true;
    const numbers = [...new Set(list.map(f => f.number))];
    this.groups = numbers.map(number => {
      const files = list.filter(f => f.number === number).sort((a, b) => a.ext < b.ext ? -1 : 1);   // сначала запись
      const row = document.createElement('li'), box = document.createElement('input'), button = document.createElement('button');
      box.type = 'checkbox';
      box.ariaLabel = `Отметить dso${number}`;
      box.onchange = () => this.update();
      button.type = 'button';
      for (const [tag, text] of [['b', `dso${number}`], ['small', files.map(f => kb(f.size)).join(' + ')], ['small', files.map(f => kWhat[f.ext]).join(' + ')]]) {
        const cell = document.createElement(tag);
        cell.textContent = text;
        button.append(cell);
      }
      const group = { number, files, box, row };
      button.onclick = () => {
        this.open(group);
        if (this.viewer.offsetTop > row.offsetTop + row.offsetHeight) this.viewer.scrollIntoView({ block: 'start' });   // узкий экран: просмотр ниже списка
      };
      row.append(box, button);
      return group;
    });
    $('list').replaceChildren(...this.groups.map(g => g.row));
    this.update();
  }

  // ---------------------------------------------------------------- просмотр

  private shown: StoredFile | null = null;

  private open(group: Group) {
    this.group = group;
    for (const g of this.groups) g.row.classList.toggle('on', g === group);
    $('name').textContent = `dso${group.number}`;
    this.viewer.hidden = false;
    $('kinds').hidden = group.files.length < 2;
    choice('kinds', group.files.map(f => [f, f.ext === 'gz' ? 'Запись' : 'Снимок']), group.files[0], f => void this.view(f));
    void this.view(group.files[0]);
  }

  private async view(f: StoredFile) {
    const scope = this.scope, ticket = ++this.ticket, late = () => ticket !== this.ticket;
    this.shown = f;
    this.recording = null;
    $('record').hidden = $('shotBox').hidden = true;
    this.about.textContent = 'Читаю файл…';
    const before = this.opening;
    let done = () => {};
    this.opening = new Promise<void>(ok => { done = ok; });
    try {
      await before;                                          // быстро щёлкая по списку, скачиваем только последний
      if (late() || !scope) return;
      const data = await this.read(scope, f);
      if (late()) return;
      if (f.ext === 'gz') {
        const recording = await unpackRecording(data);
        if (late()) return;
        this.recording = recording;
        this.about.textContent = describe(recording);
        $('record').hidden = false;
        this.plot.show(recording);
      } else {
        URL.revokeObjectURL(this.picture.src);
        this.picture.src = URL.createObjectURL(new Blob([data], { type: 'image/png' }));
        this.about.textContent = `Снимок экрана, ${kb(f.size)}`;
        $('shotBox').hidden = false;
      }
    } catch (e) {
      if (!late()) this.about.textContent = (e as Error).message;
    } finally { done(); }
  }

  private sample() {
    if (!this.recording) return;
    const [from, to] = this.span, lines = toCsv(this.recording, from, Math.min(to, from + 1), this.excel).replace('\uFEFF', '').split('\r\n');
    $('sample').textContent = `Строк: ${(to - from).toLocaleString('ru-RU')}. Столбцы: ${lines[0]}. Первая строка: ${lines[1]}`;
  }

  // ---------------------------------------------------------------- скачивание и удаление

  private async read(scope: Scope, f: StoredFile) {
    let data = this.data.get(f);
    if (!data) {
      while (!scope.keys.quiet) await sleep(20);
      data = await scope.file(f);
      if (this.groups.some(g => g.files.includes(f))) this.data.set(f, data);
    }
    return data;
  }

  private keep(f: StoredFile, data: Uint8Array<ArrayBuffer>) { save(name(f), new Blob([data], { type: f.ext === 'png' ? 'image/png' : 'application/gzip' })); }

  private async fetch(scope: Scope, files: StoredFile[]) {
    for (const [i, file] of files.entries()) {
      this.say(`Скачиваю ${name(file)}, ${i + 1} из ${files.length}…`);
      this.keep(file, await this.read(scope, file));
      if (i + 1 < files.length) await sleep(200);            // подряд без паузы браузер теряет загрузки
    }
    this.say(files.length === 1 ? `Скачан ${name(files[0])}` : `Скачано файлов: ${files.length}`);
  }

  private async erase(scope: Scope, files: StoredFile[]) {
    if (!files.length) return;
    const what = files.length === 1 ? `файл ${name(files[0])}` : `файлы, всего ${files.length}: ${files.slice(0, 6).map(name).join(', ')}${files.length > 6 ? '…' : ''}`;
    if (!confirm(`Удалить с прибора ${what}? Вернуть их будет нельзя.`)) return;
    // Номер удалённого файла прибор выдаёт следующему: за старой строкой списка мог оказаться новый файл.
    const now = (await scope.files()).list;
    if (files.some(f => !now.some(n => n.number === f.number && n.ext === f.ext && n.size === f.size && n.crc === f.crc))) {
      await this.load(scope, 'Файлы на приборе изменились, ничего не удалено. Проверьте список и повторите', true);
      return;
    }
    let gone = 0, trouble = '';
    try {
      for (const file of files) {
        this.say(`Удаляю ${name(file)}, ${gone + 1} из ${files.length}…`);
        await scope.remove(file);
        gone++;
      }
    } catch (e) {
      if (scope !== this.scope) return;
      trouble = (e as Error).message;
    }
    if (!gone) { this.say(trouble, true); return; }
    await this.load(scope, [`Удалено: ${gone}`, trouble].filter(Boolean).join('. '), !!trouble);
  }
}
