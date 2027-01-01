// Страница: экран прибора и его кнопки.
import { Dap, NoBoard, Taken } from './dap.ts';
import { type Key, kHeight, kKeys, kWidth, Scope } from './scope.ts';
import { copySpi, haltAtStart, keyEmpty, letRun, restoreSpi, sameDevice, type SpiCopy, StillHeld } from './stock.ts';
import { crc32, type Image, inspect, installed, installOverStock, moreRam, parseImage, parseStock, recognize, restoreFlash, update } from './flash.ts';
import { NoAnswer, NoStore, putStored, stored } from './store.ts';
import { parseBoard, renew } from './board.ts';
import { CalibrationPanel } from './calibration.ts';
import { FilePanel, save as saveFile } from './files.ts';
import { Painter } from './screen.ts';
import { blame, type ScopeKind, view } from './state.ts';
import { bind, decimal, type Lang, put, setLang, t } from './lang.ts';
import { type Cable, choosePort, knownPort, openUsb, type Port, samePort, usbWorks, watchPorts } from './usb.ts';
import { asker, type Ask, type Check, check, join, kPowers, kUsualPower, type Net, NoNet, poor, reason, scan, type Step, tryPower, tunePower } from './wifi.ts';
import { readVariant2 } from './transfer/image.ts';

const $ = <T extends HTMLElement>(id: string) => document.getElementById(id) as T;
const form = $<HTMLFormElement>('form'), host = $<HTMLInputElement>('host'), byUsb = $<HTMLButtonElement>('usb');
const boardGo = $<HTMLButtonElement>('boardGo'), scopeGo = $<HTMLButtonElement>('scopeGo');
const speed = $('speed'), screen = $<HTMLCanvasElement>('screen'), pad = $<HTMLFieldSetElement>('keys');
const shot = $<HTMLButtonElement>('shot'), live = $<HTMLInputElement>('live'), save = $<HTMLButtonElement>('save');

const files = new FilePanel(), calibration = new CalibrationPanel();
const kTabs = ['screen', 'files', 'calibration', 'firmware', 'stock', 'settings'] as const;
let tab: typeof kTabs[number] = 'screen';
const theme = $<HTMLSelectElement>('theme');

const kLabels: Record<Key, string> = {
  acdc: 'AC/DC', up: '↑', menu: 'MENU', run: 'RUN/STOP', left: '←', ok: 'MODE/OK', right: '→', auto: 'AUTO',
  probe: '1X/10X', down: '↓', trig: 'TRIG', half: '50%',
};
const kCodes: Record<string, Key> = {                        // место клавиши, а не буква: русская раскладка не мешает
  ArrowUp: 'up', ArrowDown: 'down', ArrowLeft: 'left', ArrowRight: 'right', Enter: 'ok', KeyM: 'menu', KeyR: 'run',
  KeyA: 'auto', KeyC: 'acdc', KeyX: 'probe', KeyT: 'trig', KeyH: 'half',
};
const wifiWorks = location.protocol !== 'https:';             // со страницы на сайте браузер на плату не пустит: остаётся USB
const kHostKey = 'open-dsopro-host', kThemeKey = 'open-dsopro-theme', kSlimKey = 'open-dsopro-slim', kLangKey = 'open-dsopro-lang';
const kRest = 100, kCurveRest = 25;                          // мс между снимками и между кривыми, чтобы прибор успевал и мерить, и рисовать у себя

let image: Image | null = null;                              // что записать в прибор
let opening = false, flashing = false;                       // идёт подключение; идёт обновление прошивки
let link: { dap: Dap; scope: Scope } | null = null;
let port: Port | null = null;                                // подключаемся по USB через этот порт; null: по Wi-Fi
let cable: Cable | null = null;                              // последняя связь по USB, может быть уже закрыта
let wanted = false;                                          // нужна свежая картинка
let asked = false;                                           // и именно снимок
const held = new Map<string, Key>();                         // кто держит кнопку: клавиша или палец

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));
/** Строка на странице. Текст функцией: при смене языка он строится заново. */
const line = (el: HTMLElement) => (text: () => string, bad = false) => { put(el, text); el.classList.toggle('bad', bad); };

const painter = new Painter(screen);
const small = document.createElement('canvas');              // снимок точка в точку, его и сохраняем
small.width = kWidth;
small.height = kHeight;
let shown = screen;                                          // что сейчас на экране страницы

function draw(px: Uint16Array) {
  const image = new ImageData(kWidth, kHeight);
  px.forEach((p, i) => image.data.set([p >> 11 << 3 | p >> 13, (p >> 5 & 63) << 2 | p >> 9 & 3, (p & 31) << 3 | p >> 2 & 7, 255], i * 4));
  small.getContext('2d')!.putImageData(image, 0, 0);
  const c = screen.getContext('2d')!;
  c.resetTransform();
  c.globalAlpha = 1;
  c.imageSmoothingEnabled = false;
  c.drawImage(small, 0, 0, screen.width, screen.height);
  shown = small;
  save.disabled = false;
}

// ---------------------------------------------------------------- две строки наверху: плата и осциллограф

const served = location.protocol === 'http:';                // страницу отдала сама плата
let board: 'off' | 'busy' | 'on' = 'off';
let scopeKind: ScopeKind = 'none';
let pictured = false;                                        // на экране страницы уже была картинка с прибора: она там и остаётся
const noBoardYet = () => t(served ? 'link.boardOffHere' : wifiWorks ? usbWorks ? 'link.boardOffAny' : 'link.boardOffWifi' : usbWorks ? 'link.boardOff' : 'link.noUsb');
let boardText = noBoardYet, boardBad = false, scopeText: (() => string) | null = null;

function setBoard(next: typeof board, text?: () => string) {
  board = next;
  boardBad = next === 'off' && !!text;
  boardText = text ?? (next === 'off' ? noBoardYet : () => t(next === 'busy' ? 'link.boardSearch' : port ? 'link.boardUsb' : 'link.boardWifi'));
  if (next === 'on' && scopeKind === 'none') scopeKind = 'idle';
  if (next === 'off' && !link && scopeKind !== 'work') scopeKind = 'none';
  showLinks();
}
function setScope(kind: ScopeKind, text: typeof scopeText = null) {
  scopeKind = kind === 'idle' && board !== 'on' ? 'none' : kind;
  scopeText = text;
  showLinks();
  lockButtons();
}
/** Связи с прибором нет, и вот почему. */
function setTrouble(e: Error) {
  const kind = blame(e);
  if (kind === 'none') { setScope('none'); setBoard('off', () => e.message); } else setScope(kind, kind === 'failed' ? () => e.message : null);
}

function showLinks() {
  const on = board === 'on', v = view(scopeKind, tab), text = scopeText ?? (() => v.text ? t(v.text) : '');
  $('boardRow').dataset.mark = boardBad ? 'bad' : board;
  put($('boardText'), boardText);
  // Страница с самой платы по Wi-Fi: отключаться незачем, другого пути к плате у неё нет.
  boardGo.hidden = board === 'busy' || (on ? served && !port && !usbWorks : !wifiWorks);
  put(boardGo, () => t(on ? 'link.stop' : 'link.goWifi'));
  boardGo.classList.toggle('main', !on && (served || !usbWorks));
  byUsb.hidden = board !== 'off' || !usbWorks;
  byUsb.classList.toggle('main', !served);
  $('scopeRow').dataset.mark = v.mark;
  put($('scopeText'), text);
  scopeGo.hidden = !v.button;
  put(scopeGo, () => v.button ? t(v.button) : '');
  scopeGo.classList.toggle('main', v.act !== 'stop');

  const mirror = on ? scopeGo : byUsb.hidden || served ? boardGo : byUsb;   // на пустом экране то же самое, крупно
  $('idle').hidden = !!link || pictured && !['stock', 'foreign', 'interrupted'].includes(scopeKind);
  put($('idleWho'), () => t(on ? 'link.scope' : 'link.board'));
  put($('idleText'), on ? text : boardText);
  put($('idleGo'), () => mirror.textContent ?? '');
  $('idleGo').hidden = mirror.hidden;
  $('idleGo').onclick = () => mirror.click();
}

function setLink(next: typeof link) {
  link = next;
  pad.disabled = shot.disabled = !next;
  if (next) pictured = true;
  lockButtons();
  files.setScope(next?.scope ?? null);
  calibration.setScope(next?.scope ?? null);
}

/** why нет: попросил пользователь. */
function drop(why?: Error) {
  const old = link;
  releaseAll();
  setLink(null);
  if (why) setTrouble(why); else setScope('idle');
  old?.dap.close();
}

async function dial(attach = (dap: Dap) => dap.connect()) {
  const address = host.value.trim(), usb = port;
  if (usb) await loading;                                    // порт могли открыть, чтобы прочитать прошивку из ESP32
  if (board !== 'on') setBoard('busy');
  let dap: Dap;
  try {
    if (!usb && !/^[\w.-]+$/.test(address)) throw new NoBoard(t('error.badAddress'));
    dap = await (usb ? Dap.over(async () => cable = await openUsb(port = await samePort(usb))) : Dap.open(address));
  } catch (e) {
    if (e instanceof Taken) setBoard('on'); else setBoard('off', () => (e as Error).message);
    throw e;
  }
  setBoard('on');
  if (scopeKind === 'idle') setScope('looking');
  try { await attach(dap); } catch (e) {
    dap.close();
    if (e instanceof NoBoard) setBoard('off', () => e.message);
    throw e;
  }
  if (usb) return dap;
  try { localStorage.setItem(kHostKey, address); } catch { /* хранилище запрещено: адрес просто не запомнится */ }
  return dap;
}

/** ready: связь уже есть, прибор только что прошит или скопирован. again: ищем сами ещё раз, строка при этом не мигает. */
async function open(ready?: Dap, again = false): Promise<boolean> {
  opening = true;
  lockButtons();
  if (!again) setScope(board === 'on' ? 'looking' : 'none');
  let dap = ready;
  try {
    dap ??= await dial();
    const { kind, version } = await recognize(dap);
    if (kind !== 'ours') {
      dap.close();
      setScope(kind);
      return false;
    }
    const scope = await Scope.find(dap);
    if (!dap.isOpen) throw dap.why;
    const mine = { dap, scope };
    scope.keys.onerror = e => { if (link === mine) drop(e); };
    dap.onclose = () => { if (link === mine) drop(mine.dap.why); };
    setLink(mine);
    setScope('on', () => version ? t('link.on', { version }) : t('link.onOld'));
    wanted = true;
    void watch(mine);
    return true;
  } catch (e) {
    dap?.close();
    setTrouble(e as Error);
    return false;
  } finally {
    opening = false;
    lockButtons();
    if (board === 'on' && !(again && scopeKind === 'silent')) setTimeout(() => { void showFirmware(); void showNet(); });   // прибор мог и не ответить: плату спросить всё равно можно
  }
}

/** Постоянно, если включено, рисует кривую, а в меню снимает экран. По просьбе и после нажатий снимок делается и без этого. */
async function watch(mine: NonNullable<typeof link>) {
  let curves = true, frames = 0, since = performance.now();
  try {
    while (link === mine) {
      const alive = live.checked && !document.hidden && tab === 'screen';
      if (!(wanted && tab === 'screen' || alive) || !mine.scope.keys.quiet) { await sleep(20); frames = 0; since = performance.now(); continue; }
      if (alive && curves && !asked) {
        const frame = await mine.scope.curve();
        if (link !== mine) return;
        if (typeof frame === 'object') {
          painter.draw(frame);
          shown = screen;
          save.disabled = false;
          wanted = asked;                                    // «Снимок» могли нажать, пока шла кривая
          frames++;
          const ms = performance.now() - since;
          if (ms > 1000) {
            const rate = (frames * 1000 / ms).toFixed(0);
            put(speed, () => t('speed.curve', { rate }));
            frames = 0;
            since = performance.now();
          }
          await sleep(kCurveRest);
          continue;
        }
        if (frame === 'old') {
          curves = false;
          setScope('on', () => t('status.oldFirmware'));
        }
      }
      wanted = asked = false;
      const from = performance.now(), before = mine.dap.exchanges;
      const px = await mine.scope.shot();
      if (link !== mine) return;
      const ms = performance.now() - from;
      draw(px);
      const count = mine.dap.exchanges - before, seconds = (ms / 1000).toFixed(2);
      put(speed, () => t('speed.shot', { seconds: decimal(seconds), count }));
      await sleep(kRest);
    }
  } catch (e) {
    if (link === mine) drop(e as Error);
  }
}

function press(who: string, key: Key) {
  if (!link || held.has(who)) return;
  const already = [...held.values()].includes(key);
  held.set(who, key);
  if (!already) link.scope.keys.down(key);
  buttons.get(key)!.classList.add('on');
}

function release(who: string) {
  const key = held.get(who);
  if (!key) return;
  held.delete(who);
  if ([...held.values()].includes(key)) return;
  buttons.get(key)!.classList.remove('on');
  link?.scope.keys.up(key);
  wanted = true;
}

function releaseAll() { for (const who of [...held.keys()]) release(who); }

const buttons = new Map(kKeys.map(key => {
  const b = document.createElement('button');
  b.type = 'button';
  b.tabIndex = -1;                                           // Enter это MODE/OK, а не кнопка под фокусом
  b.textContent = kLabels[key];
  b.classList.toggle('arrow', kLabels[key].length === 1);
  b.onpointerdown = e => {
    if (e.button) return;
    e.preventDefault();
    b.setPointerCapture(e.pointerId);
    press(`p${e.pointerId}`, key);
  };
  b.onpointerup = b.onpointercancel = b.onlostpointercapture = e => release(`p${e.pointerId}`);
  b.oncontextmenu = e => e.preventDefault();
  pad.append(b);
  return [key, b] as const;
}));

addEventListener('keydown', e => {
  const key = kCodes[e.code], on = e.target as HTMLElement;
  if (!key || !link || tab !== 'screen' || e.ctrlKey || e.altKey || e.metaKey) return;
  if (on.closest('select') || on.closest('button, input') && e.code === 'Enter') return;   // Enter на кнопке страницы нажимает её
  e.preventDefault();
  if (!e.repeat) press(e.code, key);
});

function openTab(next: typeof tab) {
  releaseAll();
  tab = next;
  for (const t of kTabs) {
    $(`tab-${t}`).ariaSelected = String(t === tab);
    $(`page-${t}`).hidden = t !== tab;
  }
  $('tabs').style.setProperty('--i', String(kTabs.indexOf(tab)));
  setMenu(false);
  showLinks();
  files.setVisible(tab === 'files');
  calibration.setVisible(tab === 'calibration');
  void showFirmware();
  void showNet();
}
for (const t of kTabs) $(`tab-${t}`).onclick = e => { openTab(t); (e.currentTarget as HTMLElement).blur(); };

// Бургер: на широком экране сворачивает панель до значков и помнит это, на узком открывает список разделов.
const burger = $<HTMLButtonElement>('burger'), narrow = matchMedia('(max-width: 700px)'), look = document.body.classList;

function showBurger() {
  burger.ariaExpanded = String(narrow.matches ? look.contains('open') : !look.contains('slim'));
  for (const t of kTabs) $(`tab-${t}`).title = !narrow.matches && look.contains('slim') ? $(`tab-${t}`).textContent! : '';
}
function setMenu(open: boolean) { look.toggle('open', open); showBurger(); }
function setSlim(slim: boolean) { look.toggle('slim', slim); showBurger(); }

burger.onclick = () => {
  if (narrow.matches) { setMenu(!look.contains('open')); return; }
  setSlim(!look.contains('slim'));
  burger.blur();
  try { localStorage.setItem(kSlimKey, look.contains('slim') ? '1' : ''); } catch { /* хранилище запрещено */ }
};
narrow.onchange = () => setMenu(false);
document.body.addEventListener('transitionend', e => { if (e.propertyName === 'grid-template-columns') files.repaint(); });   // ширина графиков изменилась
addEventListener('keydown', e => { if (e.key === 'Escape') setMenu(false); });

addEventListener('pointerdown', e => {
  const on = e.target as Element, b = on.closest<HTMLButtonElement>('button');
  if (!on.closest('aside')) setMenu(false);
  if (!b || b.disabled || b.closest('fieldset:disabled') || matchMedia('(prefers-reduced-motion: reduce)').matches) return;
  const box = b.getBoundingClientRect();
  b.style.setProperty('--x', `${e.clientX - box.left}px`);
  b.style.setProperty('--y', `${e.clientY - box.top}px`);
  b.animate([{ transform: 'scale(0)', opacity: 0.3 }, { transform: 'scale(1.6)', opacity: 0 }], { duration: 450, easing: 'ease-out', pseudoElement: '::after' });
});

// ---------------------------------------------------------------- прошивка

const updateButton = $<HTMLButtonElement>('update'), pick = $<HTMLButtonElement>('pick'), file = $<HTMLInputElement>('file');
const progress = $<HTMLProgressElement>('progress'), flashStatus = $('flashStatus');
const tell = line(flashStatus);
const spiButton = $<HTMLButtonElement>('spiCopy'), spiCheck = $<HTMLButtonElement>('spiCheck'), spiFile = $<HTMLInputElement>('spiFile');
const var2 = $<HTMLButtonElement>('var2'), varBar = $<HTMLProgressElement>('varProgress');
const var2Check = $<HTMLButtonElement>('var2Check'), var2File = $<HTMLInputElement>('var2File');
const installButton = $<HTMLButtonElement>('install'), installBar = $<HTMLProgressElement>('installProgress');
let spi: SpiCopy | null = null;                              // последняя снятая копия, с ней сверяется выбранный файл
let spiSaved = false;                                        // файл этой копии проверен и ключ в ней есть: по нему узнаём прибор
let flashCopy: Uint8Array | null = null, flashSaved = false; // то же про копию внутренней flash
const title = (b: { version: string; id: string }) => t('firmware.build', { version: b.version, id: b.id });

/** Прибор или плату сейчас занимает другая операция. netBusy здесь потому, что подбор мощности может оборвать связь посреди записи. */
const busy = () => opening || flashing || netBusy;
let missed = false;                                          // раздел открыли, пока было занято: показать его, когда освободится

function lockButtons() {
  boardGo.disabled = scopeGo.disabled = opening || flashing;
  host.disabled = opening || flashing || !!link || !wifiWorks;
  byUsb.disabled = opening || flashing;
  pick.disabled = flashing || opening;
  replace.disabled = busy();
  updateButton.disabled = busy() || !image || scopeKind === 'stock' || scopeKind === 'foreign';   // первая прошивка ставится в разделе «Сток»
  spiButton.disabled = busy();
  spiCheck.disabled = flashing || !spi;
  var2.disabled = busy();
  var2Check.disabled = flashing || !flashCopy;
  $<HTMLButtonElement>('spiBack').disabled = $<HTMLButtonElement>('flashBack').disabled = busy();
  installButton.disabled = busy() || !image;
  lockNet();
  if (missed && !busy()) { missed = false; setTimeout(() => { void showFirmware(); void showNet(); }); }
}

const replace = $<HTMLButtonElement>('replace'), replaceFile = $<HTMLInputElement>('replaceFile');
const tellStored = line($('stored')), tellChoice = line($('choice')), tellStore = line($('storeStatus')), tellStock = line($('stockChoice'));
let asked32 = '', holder = '';                               // у какой ESP32 прошивку уже узнали; какая её точно хранит, даже если сейчас молчит
let byHand = false;                                          // image выбрали файлом: прошивкой из ESP32 его не подменять
let stopLoading = new AbortController();
let loading: Promise<void> = Promise.resolve();

/** Где лежит прошивка. Страницу отдала эта же плата: вместе с портом, у симулятора он не 80. */
const storeAt = (address: string) => address === location.hostname ? location.host : address;
const kCable = ' usb';                                       // вместо адреса, когда связь по USB. С пробелом: адресом такое быть не может
/** Спросить саму плату: про прошивку, которую она хранит, и про Wi-Fi. По USB осциллограф не нужен: он может быть стёрт или выключен, тогда порт открываем на время. */
async function withBoard<T>(address: string, work: (at: string | Cable) => Promise<T>): Promise<T> {
  if (!port) return work(storeAt(address));
  if (cable?.isOpen) return work(cable);
  let own: Cable;
  try { own = await openUsb(port = await samePort(port)); } catch (e) {
    if (e instanceof NoBoard) setBoard('off', () => e.message);
    throw new NoAnswer((e as Error).message);
  }
  setBoard('on');
  try { return await work(own); } finally { own.close(); }
}
const sentence = (s: string) => /[.!?…]$/.test(s) ? s : `${s}.`;

function chosen32(next: Image) {
  byHand = false;
  choose(next, () => t('store.source'));
}
/** Писать пока нечего. Объяснение нужно в обоих разделах, откуда пишут: «Прошивка» и «Сток». */
function noImage(why: () => string, bad = false, whyStock = why) {
  if (image) return;
  tellChoice(why, bad);
  tellStock(whyStock, bad);
}

/** Узнать, какая прошивка лежит в ESP32: её и пишут кнопки «Обновить» и «Стереть сток и поставить». */
function loadStored() {
  return loading = loading.then(async () => {
    const address = port ? kCable : host.value.trim(), { signal } = stopLoading;
    if (flashing || address === asked32 || !port && !/^[\w.-]+$/.test(address)) return;
    if (port && opening) return;                             // порт сейчас занимает подключение, после него спросят снова
    noImage(() => t('store.reading'));
    try {
      const next = await withBoard(address, at => stored(at, signal));
      if (flashing || signal.aborted) return;                // после операции её finally спросит снова
      asked32 = holder = address;
      $('storeCard').hidden = false;
      pick.hidden = !byHand;
      tellStored(() => t('store.version', { version: title(next) }));
      if (!byHand) chosen32(next);
    } catch (e) {
      if (flashing || signal.aborted) return;
      const why = sentence((e as Error).message), away = e instanceof NoStore || e instanceof NoAnswer;
      if (!away) asked32 = address;
      if (!away || e instanceof NoAnswer && e.holds) holder = address;
      const holds = holder === address;
      $('storeCard').hidden = !holds;
      pick.hidden = holds && !byHand;
      if (!away) {                                           // файл в ESP32 негодный
        tellStored(() => why, true);
        noImage(() => t('store.damaged', { error: why }), true);
      } else if (holds) {
        const text = () => e instanceof NoAnswer && e.holds ? why : t('store.lost');
        tellStored(text, true);
        noImage(text, true);
      } else noImage(() => `${why} ${t('page.chooseTheFirmwareBin')}`, true, () => `${why} ${t('page.chooseInFirmware')}`);
    }
  });
}
async function showFirmware() {
  if (tab !== 'firmware' && tab !== 'stock') return;
  await loadStored();
  if (tab !== 'firmware') return;
  await showBoard();
  void showCurrent();
}

replace.onclick = () => { replace.blur(); replaceFile.click(); };
replaceFile.onchange = async () => {
  const picked = replaceFile.files?.[0];
  replaceFile.value = '';
  if (!picked || busy()) return;
  const address = host.value.trim(), bar = $<HTMLProgressElement>('storeProgress');
  flashing = true;
  lockButtons();
  try {
    const next = parseImage(new Uint8Array(await picked.arrayBuffer()));
    bar.hidden = false;
    tellStore(() => t('store.writing'));
    asked32 = '';                                            // при сбое там может оказаться другое: спросить снова
    if (port) await loading;                                 // чтение могло открыть порт
    try { chosen32(await withBoard(address, at => putStored(at, next))); } catch (e) { if (!byHand) image = null; throw e; }
    tellStore(() => t('store.done', { version: title(next) }));
  } catch (e) {
    tellStore(() => (e as Error).message, true);
  } finally {
    flashing = false;
    bar.hidden = true;
    lockButtons();
    void showFirmware();
  }
};
// Адрес сменили: прошивка прежней платы не в счёт, и ждать её ответа незачем.
host.onchange = () => { byHand = false; forgetStored(); };
/** Прошивка из ESP32 больше не в счёт. Выбранная файлом остаётся. */
function forgetStored() {
  stopLoading.abort();
  stopLoading = new AbortController();
  asked32 = holder = '';
  if (!byHand) image = null;
  $('storeCard').hidden = true;
  pick.hidden = true;
  tellStore(() => '');
  noImage(() => t('store.reading'));
  lockButtons();
  void showFirmware();
}
/** Сменить способ связи: по USB или, если next нет, по Wi-Fi. */
function through(next: Port | null) {
  const same = next === port;                                // другой порт это, возможно, другая плата
  port = next;
  $('ground').hidden = !next;                                // до подключения: кабель уже вставлен
  if (!same) { net = null; forgetStored(); }
}

function choose(next: Image, from: () => string) {
  image = next;
  tellChoice(() => t('firmware.willWrite', { version: title(next), source: from() }));
  tellStock(() => t('firmware.willWriteInstall', { version: title(next) }));
  lockButtons();
}

let ticket = 0;                                              // растёт с каждым чтением версии, прошлое чтение тогда бросает работу
let reading: Promise<void> = Promise.resolve();

function showCurrent() { const mine = ++ticket; reading = reading.then(() => readCurrent(mine)); return reading; }

async function readCurrent(mine: number) {
  const now = link, current = $('current'), go = () => mine === ticket && link === now && !flashing;
  if (!go()) return;
  if (!now) {
    const text = ['stock', 'foreign', 'interrupted'].includes(scopeKind) ? view(scopeKind, '').text! : 'firmware.connectToSee';
    put(current, () => t(text));
    return;
  }
  put(current, () => t('firmware.reading'));
  try {
    const build = await installed(now.dap, go);
    if (go()) put(current, () => !build ? t('firmware.tooOld')
      : !build.whole ? t('firmware.damaged', { version: title(build) })
      : t('firmware.installed', { version: title(build) }) + (build.id === image?.id ? t('firmware.sameBuild') : ''));
  } catch (e) { if (go()) put(current, () => (e as Error).message); }
}

/** Остановить всё, что страница делает с прибором. null: он не отвечает, соединение закрыто. */
async function quiet(old: NonNullable<typeof link>): Promise<Dap | null> {
  releaseAll();
  setLink(null);
  old.dap.onclose = null;
  const done = await Promise.race([Promise.all([old.scope.stop(), reading]).then(() => true, () => false), sleep(6000).then(() => false)]);
  if (done && old.dap.isOpen) return old.dap;
  old.dap.close();
  await sleep(1000);                                         // ESP32 работает только с одной программой, дать ей это заметить
  return null;
}

async function flash(next: Image) {
  if (busy()) return;
  flashing = true;                                           // до первого ожидания: второе нажатие запустило бы второе обновление
  lockButtons();
  updateButton.blur();
  const old = link;
  let dap: Dap | null = null;
  try {
    tellStore(() => '');                                     // «ещё не обновлён» больше не верно
    tell(() => t('update.checking'));
    const info = old && await Promise.race([old.scope.info().catch(() => null), sleep(2000).then(() => null)]);
    const battery = Number(info?.get('battery') ?? -1);
    dap = old && await quiet(old) || await dial();
    const state = await inspect(dap);
    const notes = [
      t('update.confirm', { version: title(next) }),
      state === 'empty' ? t('update.empty') : '',
      battery >= 0 && battery < 20 ? t('update.lowBattery', { battery }) : '',
      t('update.keepPower'),
    ];
    if (!confirm(notes.filter(Boolean).join(' '))) {
      tell(() => '');
      if (old) await open(dap); else { dap.close(); setScope('idle'); }
      return;
    }
    setScope('work', () => t('update.running'));
    progress.hidden = false;
    const from = performance.now();
    await update(dap, next, state, share => {
      progress.value = share;
      tell(() => share < 1 ? t('update.writing', { percent: Math.floor(share * 100) }) : t('update.starting'));
    });
    const took = ((performance.now() - from) / 1000).toFixed(0);
    const ok = await open(dap);
    tell(() => ok ? t('update.done', { seconds: took, version: title(next) })
      : t('update.noAnswer'), !link);
  } catch (e) {
    dap?.close();
    tell(() => (e as Error).message, true);
    setScope('idle');
  } finally {
    flashing = false;
    progress.hidden = true;
    lockButtons();
    void showFirmware();
  }
}

const tellSpi = line($('spiStatus'));

async function saveSpi() {
  if (busy()) return;
  flashing = true;
  spi = null;
  spiSaved = false;
  lockButtons();
  spiButton.blur();
  const bar = $<HTMLProgressElement>('spiProgress'), old = link;
  let dap: Dap | null = null, touched = false, halted = false;
  const halt = (d: Dap) => { touched = true; return haltAtStart(d); };
  try {
    tellSpi(() => t('status.connecting'));
    setScope('work', () => t('spi.copying'));
    dap = old && await quiet(old);
    if (dap) await halt(dap); else dap = await dial(halt);
    halted = true;
    bar.hidden = false;
    const copy = await copySpi(dap, share => { bar.value = share; tellSpi(() => t('spi.reading', { percent: Math.floor(share * 100) })); });
    // Под защитой номер чипа не прочитать, поэтому копии различаются датой и суммой. Такую же CRC32 печатает scope.py.
    const day = new Date(), two = (v: number) => String(v).padStart(2, '0'), sum = crc32(copy.data).toString(16).padStart(8, '0');
    const file = `dsopro-spi-${day.getFullYear()}-${two(day.getMonth() + 1)}-${two(day.getDate())}-${sum}.bin`;
    saveFile(file, new Blob([copy.data]));
    spi = copy;
    const runs = await letRun(dap).catch(() => null);         // null: неясно
    await open(dap);                                         // остановленный прибор тоже отвечает: видно, что в нём
    tellSpi(() => [t('spi.taken', { file }),
      `CRC32 ${sum}.`,
      copy.chip ? t('spi.chip', { chip: copy.chip }) : t('spi.noChip'),
      keyEmpty(copy.data) ? t('spi.noKey') : '',
      runs ? '' : runs === null ? t('letRun.ifDark')
        : t('letRun.powerCycle')].filter(Boolean).join(' '), keyEmpty(copy.data));
  } catch (e) {
    const runs = halted && dap?.isOpen && await letRun(dap).catch(() => false);
    dap?.close();
    tellSpi(() => t('spi.failed', { error: (e as Error).message })
      + (runs || !touched || e instanceof StillHeld ? '' : t('letRun.ifFrozen')), true);
    setScope('idle');
  } finally {
    flashing = false;
    bar.hidden = true;
    lockButtons();
    void showFirmware();
  }
}
spiButton.onclick = () => void saveSpi();
spiCheck.onclick = () => { spiCheck.blur(); spiFile.click(); };
spiFile.onchange = async () => {
  const chosen = spiFile.files?.[0], copy = spi;
  spiFile.value = '';
  if (!chosen || !copy) return;
  // Сохранил ли браузер файл, странице не видно. Поэтому сверяем сам файл, целиком.
  const d = chosen.size === copy.data.length ? new Uint8Array(await chosen.arrayBuffer().catch(() => new ArrayBuffer(0))) : null;
  const good = d?.length === copy.data.length && d.every((v, i) => v === copy.data[i]);
  if (copy !== spi) return;                                  // пока читался файл, начали снимать другую копию
  spiSaved = good && !keyEmpty(copy.data);
  lockButtons();
  tellSpi(() => good ? t('spi.fileMatches', { file: chosen.name })
      + (keyEmpty(copy.data) ? t('spi.fileNoKey')
        : t('spi.fileHasKey'))
    : t('file.mismatch', { file: chosen.name }), !good || keyEmpty(copy.data));
};

// ---- копия внутренней flash, Вариант 2
const tellVar = line($('varStatus'));

async function grab2() {
  if (busy()) return;
  flashing = true;
  flashCopy = null;
  flashSaved = false;
  lockButtons();
  var2.blur();
  const old = link;
  let dap: Dap | null = null, running = false;
  try {
    tellVar(() => t('flash.connecting'));
    setScope('work', () => t('flash.copying'));
    dap = old && await quiet(old) || await dial();
    running = true;
    varBar.hidden = false;
    const copy = await readVariant2(dap, share => { varBar.value = share; tellVar(() => t('flash.reading', { percent: Math.floor(share * 100) })); });
    const day = new Date(), two = (v: number) => String(v).padStart(2, '0'), sum = copy.crc.toString(16).padStart(8, '0');
    const file = `dsopro-flash-${day.getFullYear()}-${two(day.getMonth() + 1)}-${two(day.getDate())}-${sum}.bin`;
    saveFile(file, new Blob([copy.data]));
    flashCopy = copy.data;
    await open(dap);
    tellVar(() => t('flash.taken', { file, crc: sum }));
  } catch (e) {
    dap?.close();
    tellVar(() => t('flash.failed', { error: (e as Error).message })
      + (running ? t('flash.ifFrozen') : ''), true);
    setScope('idle');
  } finally {
    flashing = false;
    varBar.hidden = true;
    lockButtons();
    void showFirmware();
  }
}
var2.onclick = () => void grab2();
var2Check.onclick = () => { var2Check.blur(); var2File.click(); };
var2File.onchange = async () => {
  const chosen = var2File.files?.[0], copy = flashCopy;
  var2File.value = '';
  if (!chosen || !copy) return;
  const d = chosen.size === copy.length ? new Uint8Array(await chosen.arrayBuffer().catch(() => new ArrayBuffer(0))) : null;
  if (copy !== flashCopy) return;
  flashSaved = d?.length === copy.length && d.every((v, i) => v === copy[i]);
  const good = flashSaved;
  tellVar(() => good ? t('flash.fileMatches', { file: chosen.name })
    : t('file.mismatch', { file: chosen.name }), !good);
};

// ---- возврат на сток
const backBar = $<HTMLProgressElement>('backProgress');
const tellBack = line($('backStatus'));

/** Остановить прибор, записать в него, отпустить. Что получилось, говорит write. */
async function restore(what: () => string, write: (dap: Dap, progress: (share: number) => void) => Promise<() => string>) {
  if (busy()) return;
  flashing = true;
  lockButtons();
  const old = link;
  let dap: Dap | null = null;
  try {
    tellBack(() => t('status.connecting'));
    setScope('work', () => t('restore.status', { what: what() }));
    dap = old && await quiet(old);
    if (dap) await haltAtStart(dap); else dap = await dial(haltAtStart);
    backBar.hidden = false;
    backBar.value = 0;
    tellBack(await write(dap, share => { backBar.value = share; tellBack(() => t('restore.progress', { what: what(), percent: Math.floor(share * 100) })); }));
  } catch (e) {
    tellBack(() => t('restore.failed', { error: (e as Error).message }), true);
  } finally {
    dap?.close();
    setScope('idle');
    flashing = false;
    backBar.hidden = true;
    lockButtons();
    void showFirmware();
  }
}

/** Кнопка и выбор файла под ней. check бросает ошибку на чужом файле, до того как трогать прибор. */
function fromFile(button: string, input: string, check: (d: Uint8Array) => void, start: (d: Uint8Array) => void) {
  const open = $<HTMLButtonElement>(button), choose = $<HTMLInputElement>(input);
  open.onclick = () => { open.blur(); choose.click(); };
  choose.onchange = async () => {
    const chosen = choose.files?.[0];
    choose.value = '';
    if (!chosen) return;
    try {
      const d = new Uint8Array(await chosen.arrayBuffer());
      check(d);
      start(d);
    } catch (e) { tellBack(() => `${chosen.name}: ${(e as Error).message}`, true); }
  };
}

fromFile('spiBack', 'spiBackFile', d => { if (d.length < 1 << 21 || keyEmpty(d)) throw new Error(t('restore.badSpiFile')); }, d => {
  if (!confirm(t('restore.confirmSpi'))) return;
  void restore(() => t('restore.spi'), async (dap, progress) => {
    const n = await restoreSpi(dap, d, progress);
    await letRun(dap).catch(() => false);
    return () => t('restore.spiDone', { count: n });
  });
});

fromFile('flashBack', 'flashBackFile', parseStock, d => {
  if (!confirm(t('restore.confirmFirmware'))) return;
  void restore(() => t('restore.firmware'), async (dap, progress) => {
    await restoreFlash(dap, d, progress);
    return () => t('restore.firmwareDone');
  });
});

// ---- Wi-Fi платы: wifi.ts
const netCard = $('netCard'), ssid = $<HTMLInputElement>('ssid'), power = $<HTMLSelectElement>('power');
const tellNet = line($('netState')), tellJoin = line($('netStatus')), tellTune = line($('tuneStatus'));
let netBusy = false;
let net: Net | null = null;
const dbm = (quarters: number) => decimal(String(quarters / 4));
for (const p of kPowers) {
  const o = new Option('', String(p));
  bind(o, () => { o.textContent = t(p === kUsualPower ? 'net.usualDbm' : 'net.dbm', { dbm: dbm(p) }); });
  power.append(o);
}

function lockNet() {
  const no = busy();
  for (const id of ['boardUsb', 'boardPick', 'netUsb', 'netJoin', 'netScan', 'netCheck', 'powerTry']) $<HTMLButtonElement>(id).disabled = no;
  $<HTMLButtonElement>('boardPick').disabled ||= !net?.build;
  $<HTMLButtonElement>('netCheck').disabled ||= !net?.connected;
  $<HTMLButtonElement>('powerAuto').disabled = no || !net?.connected;
  power.disabled = no;
}

/** Поговорить с платой о сети. Ошибку получает say. */
async function withNet(say: typeof tellNet, work: (ask: Ask) => Promise<void>) {
  if (busy()) return;
  const alone = port && !cable?.isOpen;                      // порт открываем сами: подключение в это время начинать нельзя
  netBusy = true;
  if (alone) opening = true;
  lockButtons();
  try {
    if (alone) await loading;
    await withBoard(host.value.trim(), at => work(asker(at)));
  } catch (e) { say(() => (e as Error).message, true); if (e instanceof NoNet) hideNet(); } finally {
    netBusy = false;
    if (alone) opening = false;
    lockButtons();
  }
}
function hideNet() { $('netForm').hidden = $('netElsewhere').hidden = $('netTune').hidden = true; }

function takeNet(next: Net) {
  if (!net || net.kept !== next.kept) power.value = String(next.kept);
  net = next;
  $('nets').replaceChildren(...[...new Set(next.nets)].map(n => new Option(n)));
  if (next.ssid && !ssid.value) ssid.value = next.ssid;
  tellNet(() => !next.ssid ? t('net.none')
    : !next.connected ? t('net.away', { name: next.ssid, why: next.why ? `: ${reason(next.why)}.` : '.' })
    : t('net.online', { name: next.ssid, ip: next.ip, rssi: next.rssi })
      + ' ' + t(next.rssi >= -67 ? 'net.strong' : next.rssi >= -75 ? 'net.fair' : 'net.weak'), next.connected && next.rssi < -75);
  $('netForm').hidden = !port;
  $('netElsewhere').hidden = !!port;
  $('netTune').hidden = false;
  lockNet();
}

async function showNet() {
  if (tab !== 'settings') return;
  netCard.hidden = !port && !served && !usbWorks;
  $('netNeedsUsb').hidden = !!port || served;
  if (netCard.hidden) return;
  if (!port && !served) { hideNet(); tellNet(() => t('net.needsUsb')); return; }
  if (!net) tellNet(() => t('net.reading'));
  if (busy()) { missed = true; return; }
  await withNet(tellNet, async ask => {
    const now = await ask('state');
    takeNet(now);
    if (!port || now.ssid || now.nets.length) return;
    tellJoin(() => t('net.scanning'));                       // новая плата: список сетей сразу пригодится
    takeNet(await scan(ask));
    tellJoin(() => '');
  });
}
$('netUsb').onclick = async () => { if (!opening && !flashing && await pickPort()) void showNet(); };
$('netScan').onclick = () => void withNet(tellJoin, async ask => {
  tellJoin(() => t('net.scanning'));
  const found = await scan(ask);
  takeNet(found);
  tellJoin(() => t(found.nets.length ? 'net.found' : 'net.nothing', { count: found.nets.length }));
});
$<HTMLFormElement>('netForm').onsubmit = e => {
  e.preventDefault();
  void withNet(tellJoin, async ask => {
    tellJoin(() => t('net.joining'));
    let now: Net;
    try { now = await join(ask, ssid.value, $<HTMLInputElement>('wifiPassword').value); } catch (e) {
      await ask('state').then(takeNet, () => {});
      throw e;
    }
    takeNet(now);
    $<HTMLInputElement>('wifiPassword').value = '';
    tellJoin(() => t('net.joined', { ip: now.ip }));
  });
};
const result = (c: Check) => c.got ? t('net.result', { lost: c.sent - c.got, sent: c.sent, ms: c.ms, worst: c.worst }) : t('net.noPing');
$('netCheck').onclick = () => void withNet(tellTune, async ask => {
  tellTune(() => t('net.checking'));
  const c = await check(ask);
  tellTune(() => `${result(c)} ${c.got ? t(poor(c) ? 'net.poor' : 'net.good') : ''}`, poor(c));
});
$('powerAuto').onclick = () => {
  if (!port && link && !confirm(t('net.confirmAuto'))) return;
  void withNet(tellTune, async ask => {
    let steps: Step[] = [];
    const list = () => steps.map(({ power: p, check: c }) => t('net.step', { dbm: dbm(p), result: c?.got ? t('net.short', { lost: c.sent - c.got, sent: c.sent, ms: c.ms }) : t('net.noReply') })).join('; ');
    const chosen = await tunePower(ask, (done, next) => {
      steps = done;
      tellTune(() => [t('net.tuning', { dbm: dbm(next) }), list()].filter(Boolean).join(' '));
    });
    takeNet(await ask('state'));
    power.value = String(chosen);
    tellTune(() => `${t('net.tuned', { dbm: dbm(chosen) })} ${list()}.`);
  });
};
$('powerTry').onclick = () => {
  const next = Number(power.value);
  if (next > kUsualPower && next !== net?.kept && !confirm(t('net.confirmPower'))) return;
  void withNet(tellTune, async ask => {
    tellTune(() => t('net.trying'));
    const { was, now, stays } = await tryPower(ask, next);
    const old = net!.kept;
    takeNet(await ask('state'));
    if (!stays) power.value = String(old);
    tellTune(() => [t(stays ? 'net.powerKept' : 'net.powerBack', { dbm: dbm(stays ? next : old) }),
      was && t('net.before', { result: result(was) }), now ? t('net.after', { result: was?.got && !now.got ? t('net.silence') : result(now) }) : was ? t('net.dropped') : t('net.notMeasured')].filter(Boolean).join(' '), !stays);
  });
};

// ---- прошивка самой платы: board.ts
const tellBoard = line($('boardNow')), tellRenew = line($('boardStatus')), boardFile = $<HTMLInputElement>('boardFile');

async function showBoard() {
  const reach = !!port || served;
  $('boardCard').hidden = !reach && !usbWorks;
  $('boardUsb').hidden = reach;
  $('boardPick').hidden = !reach;
  if (!reach) { tellBoard(() => t('board.needsUsb')); return; }
  if (!net) {
    tellBoard(() => t('net.reading'));
    if (busy()) { missed = true; return; }
    await withNet(tellBoard, async ask => takeNet(await ask('state')));
  }
  const now = net;
  if (now) tellBoard(() => now.build ? t('board.now', { version: title({ version: now.version, id: now.build }) }) : t('board.old'), !now.build);
  lockNet();
}
$('boardUsb').onclick = async () => { if (!opening && !flashing && await pickPort()) void showFirmware(); };
$('boardPick').onclick = () => { $('boardPick').blur(); boardFile.click(); };
boardFile.onchange = async () => {
  const picked = boardFile.files?.[0], was = net;
  boardFile.value = '';
  if (!picked || !was || busy()) return;
  const bar = $<HTMLProgressElement>('boardProgress');
  flashing = true;
  lockButtons();
  try {
    const next = parseBoard(new Uint8Array(await picked.arrayBuffer())), name = title({ version: next.version, id: next.build });
    if (!confirm(t(next.build === was.build ? 'board.confirmSame' : 'board.confirm', { version: name }))) return;
    await loading;                                           // чтение могло открыть порт
    const old = link;
    if (old) {                                               // прибор отпустить: плата перезапустится
      const dap = await quiet(old);
      if (!port) dap?.close();
      setScope('idle');
    }
    bar.hidden = false;
    bar.removeAttribute('value');                            // по Wi-Fi браузер не говорит, сколько отправлено
    tellRenew(() => t('board.sending'));
    asked32 = '';                                            // вместе с платой сменится и вложенная прошивка осциллографа, даже если ответ потеряется
    if (!byHand) image = null;
    noImage(() => t('store.reading'));
    const now = await withBoard(host.value.trim(), at => renew(at, next, {
      onShare: share => { bar.value = share; },
      onWait: () => { bar.removeAttribute('value'); tellRenew(() => t('board.restarting')); },
      reopen: async () => openUsb(port = await samePort(port!), 3000),
    }));
    takeNet(now);
    const fine = now.build === next.build;
    tellRenew(() => fine ? t('board.done', { version: name }) + (served ? ` ${t('board.reload')}` : '') : t('board.back', { version: title({ version: now.version, id: now.build }) }), !fine);
  } catch (e) {
    net = null;
    tellRenew(() => (e as Error).message, true);
  } finally {
    if (!link) cable?.close();
    flashing = false;
    bar.hidden = true;
    lockButtons();
    void showFirmware();
  }
};

// ---- установка поверх стока
const tellInstall = line($('installStatus'));

/** copy: проверенная копия SPI-флеш этого прибора, если её сняли до установки. */
async function install(next: Image, copy: SpiCopy | null) {
  if (busy()) return;
  installButton.blur();
  if (!flashSaved && !confirm(t('install.noCopy'))) return;
  if (!confirm(t('install.confirm', { version: title(next) }))) return;
  flashing = true;
  lockButtons();
  const old = link;
  let dap: Dap | null = null, halted = false, writing = false;
  try {
    tellStore(() => '');
    tellInstall(() => t('install.connecting'));
    setScope('work', () => t('install.running'));
    dap = old && await quiet(old);
    if (dap) await haltAtStart(dap); else dap = await dial(haltAtStart);
    halted = true;
    if (copy && !await sameDevice(dap, copy.data)) throw new Error(t('install.otherDevice'));
    if (await moreRam(dap) && !confirm(t('install.moreRam')))
      throw new Error(t('install.cancelled'));
    installBar.hidden = false;
    installBar.removeAttribute('value');                     // сколько займёт снятие защиты, неизвестно
    tellInstall(() => t('install.unprotecting'));
    writing = true;
    await installOverStock(dap, next, share => {
      installBar.value = share;
      tellInstall(() => share < 1 ? t('update.writing', { percent: Math.floor(share * 100) }) : t('update.starting'));
    });
    const ok = await open(dap);
    tellInstall(() => ok ? t('install.done', { version: title(next) })
        + (copy ? '' : t('install.copySpiNext'))
      : t('update.noAnswer'), !link);
  } catch (e) {
    const runs = !writing && halted && dap?.isOpen && await letRun(dap).catch(() => false);
    dap?.close();
    tellInstall(() => `${writing ? '' : t('install.notStarted')}${(e as Error).message}.`
      + (writing || runs || e instanceof StillHeld ? '' : t('letRun.alsoIfDark')), true);
    setScope('idle');
  } finally {
    flashing = false;
    installBar.hidden = true;
    lockButtons();
    void showFirmware();
  }
}
installButton.onclick = () => { if (image) void install(image, spiSaved ? spi : null); };

updateButton.onclick = () => { if (image) void flash(image); };
pick.onclick = () => { pick.blur(); file.click(); };
file.onchange = async () => {
  const chosen = file.files?.[0];
  file.value = '';
  if (!chosen) return;
  try { choose(parseImage(new Uint8Array(await chosen.arrayBuffer())), () => t('firmware.fromFile', { file: chosen.name })); byHand = true; tell(() => ''); } catch (e) { tell(() => (e as Error).message, true); }
  void showCurrent();
};
addEventListener('beforeunload', e => { if (flashing) e.preventDefault(); });

function setTheme(value: string) {
  theme.value = value;
  if (value) document.documentElement.dataset.theme = value; else delete document.documentElement.dataset.theme;
  files.repaint();
}
theme.onchange = () => {
  setTheme(theme.value);
  theme.blur();
  try { localStorage.setItem(kThemeKey, theme.value); } catch { /* хранилище запрещено: тема просто не запомнится */ }
};
matchMedia('(prefers-color-scheme: dark)').addEventListener('change', () => files.repaint());

const languages = $('lang').querySelectorAll('button');
function chooseLang(next: Lang) {
  setLang(next);
  for (const b of languages) b.ariaPressed = String(b.lang === next);
  showBurger();                                              // подсказки свёрнутой панели
  $('cursor').textContent = '';                             // отсчёт под мышью написан в старых единицах
  files.repaint();
}
for (const b of languages) b.onclick = () => {
  chooseLang(b.lang as Lang);
  b.blur();
  try { localStorage.setItem(kLangKey, b.lang); } catch { /* хранилище запрещено: язык просто не запомнится */ }
};

addEventListener('keyup', e => release(e.code));
addEventListener('blur', releaseAll);
addEventListener('pagehide', () => link?.dap.close());

form.onsubmit = e => {
  e.preventDefault();
  if (flashing || opening) return;
  if (link || !wifiWorks) return;                            // Enter в поле адреса
  through(null);
  setBoard('off');
  void open();
};
boardGo.onclick = () => {
  boardGo.blur();
  if (flashing || opening) return;
  if (board !== 'on') { form.requestSubmit(); return; }
  drop();
  cable?.close();
  through(null);
  setBoard('off');
};
scopeGo.onclick = () => {
  scopeGo.blur();
  if (flashing || opening) return;
  const { act } = view(scopeKind, tab);
  if (act === 'find') void open(); else if (act === 'stop') drop(); else if (act) openTab(act);
};
/** Спросить у браузера порт и дальше работать через него. false: порта нет. */
async function pickPort(): Promise<boolean> {
  opening = true;                                            // пока открыто окно выбора порта
  lockButtons();
  let next: Port | null = null;
  try { next = await choosePort(); } catch (e) { setBoard('off', () => (e as Error).message); }
  opening = false;
  lockButtons();
  if (next) through(next);
  return !!next;
}
byUsb.onclick = async () => {
  byUsb.blur();
  if (flashing || opening || link) return;
  if (await pickPort()) void open();
};
shot.onclick = () => { live.checked = false; wanted = asked = true; shot.blur(); };   // иначе кривая тут же закрыла бы его
live.onchange = () => live.blur();
save.onclick = () => {
  save.blur();
  const name = `dso-${new Date().toISOString().slice(0, 19).replace(/[T:]/g, '-')}.png`;
  shown.toBlob(blob => {
    if (blob) saveFile(name, blob);
  });
};

let saved: string | null = null, savedLang: string | null = null;
try { saved = localStorage.getItem(kHostKey); savedLang = localStorage.getItem(kLangKey); setTheme(localStorage.getItem(kThemeKey) ?? ''); setSlim(!!localStorage.getItem(kSlimKey)); } catch { /* хранилище запрещено */ }
chooseLang(savedLang === 'en' ? 'en' : 'ru');                 // всегда: тексты разметки берутся из словаря
// Страницу отдала сама ESP32: тогда и прибор там же.
host.value = location.protocol === 'http:' ? location.hostname : saved ?? 'dap.local';
lockButtons();
showLinks();
/** Подключиться самим, если для этого ничего не нужно спрашивать. */
async function begin() {
  const known = await knownPort();
  if (opening || flashing || board !== 'off') return;        // пользователь успел раньше
  if (known) through(known);
  // Со страницы прошивки (install.html) приходят настроить Wi-Fi: порт там уже выбран, а осциллограф ещё не нужен.
  if (location.hash === '#wifi') openTab('settings'); else if (known || served) void open();
}
void begin();
// Прибор включили или вставили шнурок: страница об этом не узнает, поэтому ищет сама. Сток при запуске молчит несколько секунд.
setInterval(() => { if (scopeKind === 'silent' && board === 'on' && !busy() && !document.hidden) void open(undefined, true); }, 3000);
watchPorts(() => { if (!busy() && board === 'off') void begin(); }, gone => {
  if (gone !== port || flashing || opening) return;          // во время работы о пропаже скажет она сама
  const why = new NoBoard(t('link.unplugged'));
  if (link) drop(why); else setTrouble(why);
});
