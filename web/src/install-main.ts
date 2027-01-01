// Страница первой прошивки: install.html. Сама прошивка в install.ts, обновление платы с нашей прошивкой в board.ts.
import { renew } from './board.ts';
import { type Lang, put, setLang, t } from './lang.ts';
import { arise, burn, NoBoot, parseWhole, probe, type Whole } from './install.ts';
import { choosePort, openUsb, type Port, samePort, usbWorks } from './usb.ts';
import { type Net } from './wifi.ts';

const $ = <T extends HTMLElement = HTMLElement>(id: string) => document.getElementById(id) as T;
const kLangKey = 'open-dsopro-lang';                         // общий со страницей прибора
const start = $<HTMLButtonElement>('start'), update = $<HTMLButtonElement>('update'), wipe = $<HTMLButtonElement>('wipe'), bar = $<HTMLProgressElement>('progress');
const pick = $<HTMLSelectElement>('version');
const line = (el: HTMLElement) => (text: () => string, bad = false) => { put(el, text); el.classList.toggle('bad', bad); };
const tellFile = line($('file')), say = line($('state'));
const title = (v: { version: string; build: string }) => t('firmware.build', { version: v.version, id: v.build });

let whole: Whole | null = null, port: Port | null = null, busy = false;

function lock() {
  start.disabled = update.disabled = wipe.disabled = busy || !whole;
  pick.disabled = busy;
}
function ask(known: boolean) { $('known').hidden = !known; start.hidden = known; }

/** Одна операция с платой: кнопки закрыты, ошибка на странице. */
async function run(work: () => Promise<void>) {
  if (busy || !whole) return;
  busy = true;
  lock();
  $('boot').hidden = $('replug').hidden = $('next').hidden = true;
  try { await work(); } catch (e) {
    say(() => (e as Error).message, true);
    $('boot').hidden = !(e instanceof NoBoot);
  } finally {
    busy = false;
    bar.hidden = true;
    lock();
  }
}
function done(net: Net) {
  ask(false);
  $('replug').hidden = true;
  say(() => t('blank.done', { version: title(net) }));
  $('next').hidden = false;
  $('next').scrollIntoView({ behavior: 'smooth', block: 'nearest' });
}

async function write() {
  if (!confirm(t('blank.confirm', { version: title(whole!.board) }))) { say(() => ''); return; }
  say(() => t('blank.connecting'));
  await burn(port!, whole!, {
    onErase: () => { bar.hidden = false; bar.removeAttribute('value'); say(() => t('blank.erasing')); },
    onShare: share => { bar.value = share; say(() => t('blank.writing', { percent: Math.floor(share * 100) })); },
  });
  bar.removeAttribute('value');
  say(() => t('blank.starting'));
  const up = await arise(port!, () => { $('replug').hidden = false; say(() => t('blank.written')); });
  port = up.port;
  done(up.net);
}

start.onclick = () => void run(async () => {
  port = await choosePort();
  if (!port) return;
  say(() => t('blank.looking'));
  const now = await probe(port);
  if (!now) return write();
  const same = now.build === whole!.board.build;
  ask(true);
  update.hidden = same;
  $('next').hidden = !same;                                  // обновлять нечего: сразу показать, что делать дальше
  say(() => t(same ? 'blank.same' : 'blank.ours', { now: title(now), next: title(whole!.board) }));
});
wipe.onclick = () => void run(async () => { port = await samePort(port!); ask(false); await write(); });
update.onclick = () => void run(async () => {
  port = await samePort(port!);
  const cable = await openUsb(port);
  let now: Net;
  try {
    bar.hidden = false;
    say(() => t('blank.updating'));
    now = await renew(cable, whole!.board, {
      onShare: share => { bar.value = share; },
      onWait: () => { bar.removeAttribute('value'); say(() => t('board.restarting')); },
      reopen: async () => openUsb(port = await samePort(port!), 3000),
    });
  } finally { cable.close(); }
  if (now.build !== whole!.board.build) throw new Error(t('board.back', { version: title(now) }));
  done(now);
});
addEventListener('beforeunload', e => { if (busy) e.preventDefault(); });

const languages = $('lang').querySelectorAll('button');
function chooseLang(next: Lang) {
  setLang(next);
  document.title = t('blank.title');
  for (const b of languages) b.ariaPressed = String(b.lang === next);
  $<HTMLAnchorElement>('guide').href = `https://github.com/Werdanm/open-dsoPro/blob/master/docs/${next === 'ru' ? 'ru/' : ''}quick-start.md`;
}
for (const b of languages) b.onclick = () => {
  chooseLang(b.lang as Lang);
  try { localStorage.setItem(kLangKey, b.lang); } catch { /* хранилище запрещено: язык просто не запомнится */ }
};
let saved: string | null = null;
try { saved = localStorage.getItem(kLangKey); } catch { /* хранилище запрещено */ }
chooseLang((saved ?? navigator.language).startsWith('ru') ? 'ru' : 'en');

$('noUsb').hidden = usbWorks;
start.hidden = !usbWorks;
lock();

let wanted = '';                                             // пока файл грузился, могли выбрать другой
async function load(file: string) {
  wanted = file;
  whole = null;
  lock();
  tellFile(() => t('blank.loading'));
  try {
    const r = await fetch(file);
    if (!r.ok) throw new Error(String(r.status));
    const next = parseWhole(new Uint8Array(await r.arrayBuffer()));
    if (wanted !== file) return;
    whole = next;
    tellFile(() => t('blank.file', { version: title(next.board) }));
  } catch (e) { if (wanted === file) tellFile(() => t('blank.noFile', { error: (e as Error).message }), true); }
  lock();
}
pick.onchange = () => {
  ask(false);                                                // что стоит на плате, сравнивали с прежним выбором
  start.hidden = !usbWorks;
  $('boot').hidden = $('replug').hidden = $('next').hidden = true;
  say(() => '');
  void load(pick.value);
};
/** Список выпусков кладёт на сайт web/releases.ts, новые первыми. Без него, при сборке у себя, файл один. */
void (async () => {
  tellFile(() => t('blank.loading'));
  let list: { version: string; date: string; file: string }[] = [];
  try {
    const r = await fetch('releases.json', { cache: 'no-cache' });
    if (r.ok) list = await r.json();
  } catch { /* списка нет */ }
  for (const [i, { version, date, file }] of list.entries()) {
    const option = new Option('', file), day = date.split('-').reverse().join('.');
    put(option, () => t(i ? 'blank.release' : 'blank.latest', { version, date: day }));
    pick.add(option);
  }
  $('versions').hidden = list.length < 2;
  await load(list[0]?.file ?? 'esp32c3-full.bin');
})();
