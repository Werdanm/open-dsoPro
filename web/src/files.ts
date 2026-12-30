// Файлы, сохранённые на приборе: список, просмотр, скачивание, запись в таблицу, удаление.
import { Plot } from './plot.ts';
import { describe, type Recording, toCsv, unpackRecording } from './raw.ts';
import { type Scope, type StoredFile } from './scope.ts';
import { bind, decimal, locale, put, t } from './lang.ts';

const $ = <T extends HTMLElement>(id: string) => document.getElementById(id) as T;
const name = (f: StoredFile) => `dso${f.number}.${f.ext}`;    // как у scope.py get
const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));
const kb = (bytes: number) => `${decimal((bytes / 1000).toFixed(1))} ${t('unit.kilobyte')}`;
const what = (f: StoredFile) => f.ext === 'png' ? t('files.kindShot') : t('files.kindRecording');

type Group = { number: number; files: StoredFile[]; box: HTMLInputElement; row: HTMLLIElement };   // запись и снимок под одним номером

export function save(file: string, blob: Blob) {
  const a = document.createElement('a');
  a.href = URL.createObjectURL(blob);
  a.download = file;
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 60_000);
}

/** Переключатель из нескольких кнопок, нажата одна. */
function choice<T>(id: string, options: [T, () => string][], value: T, pick: (value: T) => void) {
  const buttons = options.map(([v, text]) => {
    const b = document.createElement('button');
    b.type = 'button';
    put(b, text);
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
    choice('spans', [[false, () => t('files.whole')], [true, () => t('files.visiblePart')]], this.windowOnly, v => { this.windowOnly = v; this.sample(); });
    choice('formats', [[true, () => t('files.formatExcel')], [false, () => t('files.formatPlain')]], this.excel, v => { this.excel = v; this.sample(); });
    this.plot.onchange = () => this.sample();
  }

  setScope(scope: Scope | null) {
    this.scope = scope;
    this.loaded = false;
    this.show([]);
    this.say(() => scope ? '' : t('files.connectFirst'));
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
  private say(text: () => string, bad = false) { put(this.status, text); this.status.classList.toggle('bad', bad); }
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
      if (scope === this.scope) this.say(() => (e as Error).message, true);
    } finally {
      this.busy = false;
      this.update();
      if (scope !== this.scope) this.refresh();              // уже новое подключение
    }
  }

  private async load(scope: Scope, first?: () => string, bad = false) {
    if (!first) this.say(() => t('files.readingList'));
    const { list, free } = await scope.files();
    if (scope !== this.scope) return;
    this.loaded = true;
    const open = this.group?.number;
    this.show(list);
    this.say(() => [first?.(), list.length ? t('files.count', { count: list.length }) : t('files.none'),
      free === null ? '' : t('files.free', { free })].filter(Boolean).join(', '), bad);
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
      bind(box, () => { box.ariaLabel = t('files.select', { number }); });
      box.onchange = () => this.update();
      button.type = 'button';
      const cells = [['b', () => `dso${number}`], ['small', () => files.map(f => kb(f.size)).join(' + ')], ['small', () => files.map(what).join(' + ')]] as const;
      for (const [tag, text] of cells) {
        const cell = document.createElement(tag);
        put(cell, text);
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
    choice('kinds', group.files.map(f => [f, () => f.ext === 'gz' ? t('files.recording') : t('files.screenshot')]), group.files[0], f => void this.view(f));
    void this.view(group.files[0]);
  }

  private async view(f: StoredFile) {
    const scope = this.scope, ticket = ++this.ticket, late = () => ticket !== this.ticket;
    this.shown = f;
    this.recording = null;
    $('record').hidden = $('shotBox').hidden = true;
    put(this.about, () => t('files.readingFile'));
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
        put(this.about, () => describe(recording));
        $('record').hidden = false;
        this.plot.show(recording);
      } else {
        URL.revokeObjectURL(this.picture.src);
        this.picture.src = URL.createObjectURL(new Blob([data], { type: 'image/png' }));
        put(this.about, () => t('files.shotAbout', { size: kb(f.size) }));
        $('shotBox').hidden = false;
      }
    } catch (e) {
      if (!late()) put(this.about, () => (e as Error).message);
    } finally { done(); }
  }

  private sample() {
    if (!this.recording) return;
    const recording = this.recording, excel = this.excel, [from, to] = this.span;
    put($('sample'), () => {
      const lines = toCsv(recording, from, Math.min(to, from + 1), excel).replace('\uFEFF', '').split('\r\n'), rows = (to - from).toLocaleString(locale());
      return t('files.sample', { rows, columns: lines[0], first: lines[1] });
    });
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
      this.say(() => t('files.downloading', { file: name(file), index: i + 1, count: files.length }));
      this.keep(file, await this.read(scope, file));
      if (i + 1 < files.length) await sleep(200);            // подряд без паузы браузер теряет загрузки
    }
    this.say(() => files.length === 1 ? t('files.downloaded', { file: name(files[0]) }) : t('files.downloadedCount', { count: files.length }));
  }

  private async erase(scope: Scope, files: StoredFile[]) {
    if (!files.length) return;
    const some = `${files.slice(0, 6).map(name).join(', ')}${files.length > 6 ? '…' : ''}`;
    const which = files.length === 1 ? t('files.one', { names: some }) : t('files.several', { count: files.length, names: some });
    if (!confirm(t('files.confirmDelete', { what: which }))) return;
    // Номер удалённого файла прибор выдаёт следующему: за старой строкой списка мог оказаться новый файл.
    const now = (await scope.files()).list;
    if (files.some(f => !now.some(n => n.number === f.number && n.ext === f.ext && n.size === f.size && n.crc === f.crc))) {
      await this.load(scope, () => t('files.changed'), true);
      return;
    }
    let gone = 0, trouble = '';
    try {
      for (const file of files) {
        const at = gone + 1;
        this.say(() => t('files.deleting', { file: name(file), index: at, count: files.length }));
        await scope.remove(file);
        gone++;
      }
    } catch (e) {
      if (scope !== this.scope) return;
      trouble = (e as Error).message;
    }
    if (!gone) { this.say(() => trouble, true); return; }
    await this.load(scope, () => [t('files.deleted', { count: gone }), trouble].filter(Boolean).join('. '), !!trouble);
  }
}
