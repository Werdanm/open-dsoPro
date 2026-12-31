// Страница: экран прибора и его кнопки.
import { Dap } from './dap.ts';
import { type Key, kHeight, kKeys, kWidth, Scope } from './scope.ts';
import { copySpi, haltAtStart, keyEmpty, letRun, restoreSpi, sameDevice, type SpiCopy, StillHeld } from './stock.ts';
import { crc32, type Image, inspect, installed, installOverStock, interrupted, moreRam, parseImage, parseStock, restoreFlash, update } from './flash.ts';
import { NoAnswer, NoStore, putStored, stored } from './store.ts';
import { FilePanel, save as saveFile } from './files.ts';
import { Painter } from './screen.ts';
import { decimal, type Lang, put, setLang, t } from './lang.ts';
import { readVariant2 } from './transfer/image.ts';

const $ = <T extends HTMLElement>(id: string) => document.getElementById(id) as T;
const form = $<HTMLFormElement>('form'), host = $<HTMLInputElement>('host'), connect = $<HTMLButtonElement>('connect');
const status = $('status'), speed = $('speed'), screen = $<HTMLCanvasElement>('screen'), pad = $<HTMLFieldSetElement>('keys');
const shot = $<HTMLButtonElement>('shot'), live = $<HTMLInputElement>('live'), save = $<HTMLButtonElement>('save');

const files = new FilePanel();
const kTabs = ['screen', 'files', 'firmware', 'stock', 'settings'] as const;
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
const kHostKey = 'open-dsopro-host', kThemeKey = 'open-dsopro-theme', kSlimKey = 'open-dsopro-slim', kLangKey = 'open-dsopro-lang';
const kRest = 100, kCurveRest = 25;                          // мс между снимками и между кривыми, чтобы прибор успевал и мерить, и рисовать у себя

let image: Image | null = null;                              // что записать в прибор
let opening = false, flashing = false;                       // идёт подключение; идёт обновление прошивки
let link: { dap: Dap; scope: Scope } | null = null;
let wanted = false;                                          // нужна свежая картинка
let asked = false;                                           // и именно снимок
const held = new Map<string, Key>();                         // кто держит кнопку: клавиша или палец

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));
/** Строка на странице. Текст функцией: при смене языка он строится заново. */
const line = (el: HTMLElement) => (text: () => string, bad = false) => { put(el, text); el.classList.toggle('bad', bad); };
const say = line(status);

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

function setLink(next: typeof link) {
  link = next;
  pad.disabled = shot.disabled = !next;
  put($('connectText'), () => next ? t('connect.disconnect') : t('connect.connect'));
  connect.classList.toggle('main', !next);
  if (next) $('idle').hidden = true;                         // дальше на экране остаётся последняя картинка
  lockButtons();
  files.setScope(next?.scope ?? null);
}

function drop(message: () => string, bad = false) {
  const old = link;
  releaseAll();
  setLink(null);
  say(message, bad);
  old?.dap.close();
}

async function dial(attach = (dap: Dap) => dap.connect()) {
  const address = host.value.trim();
  if (!/^[\w.-]+$/.test(address)) throw new Error(t('error.badAddress'));
  const dap = await Dap.open(address);
  try { await attach(dap); } catch (e) { dap.close(); throw e; }
  try { localStorage.setItem(kHostKey, address); } catch { /* хранилище запрещено: адрес просто не запомнится */ }
  return dap;
}

/** ready: связь уже есть, прибор только что прошит. */
async function open(ready?: Dap): Promise<boolean> {
  opening = true;
  lockButtons();
  say(() => t('status.connecting'));
  let dap = ready;
  try {
    dap ??= await dial();
    if (await interrupted(dap)) throw new Error(t('error.noFirmware'));
    say(() => t('status.searching'));
    const scope = await Scope.find(dap);
    if (!dap.isOpen) throw new Error(t('error.linkLost'));
    const mine = { dap, scope };
    scope.keys.onerror = e => { if (link === mine) drop(() => e.message, true); };
    dap.onclose = () => { if (link === mine) drop(() => t('error.linkLost'), true); };
    setLink(mine);
    say(() => t('status.connected'));
    wanted = true;
    void watch(mine);
    void showFirmware();
    return true;
  } catch (e) {
    dap?.close();
    say(() => (e as Error).message, true);
    return false;
  } finally {
    opening = false;
    lockButtons();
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
          say(() => t('status.oldFirmware'));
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
    if (link === mine) drop(() => (e as Error).message, true);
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
  files.setVisible(tab === 'files');
  void showFirmware();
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

function lockButtons() {
  connect.disabled = opening || flashing;
  host.disabled = opening || flashing || !!link;
  document.body.dataset.link = opening || flashing ? 'busy' : link ? 'on' : 'off';
  pick.disabled = replace.disabled = flashing || opening;
  updateButton.disabled = opening || flashing || !image;
  spiButton.disabled = opening || flashing;
  spiCheck.disabled = flashing || !spi;
  var2.disabled = opening || flashing;
  var2Check.disabled = flashing || !flashCopy;
  $<HTMLButtonElement>('spiBack').disabled = $<HTMLButtonElement>('flashBack').disabled = opening || flashing;
  installButton.disabled = opening || flashing || !image;
}

const replace = $<HTMLButtonElement>('replace'), replaceFile = $<HTMLInputElement>('replaceFile');
const tellStored = line($('stored')), tellChoice = line($('choice')), tellStore = line($('storeStatus')), tellStock = line($('stockChoice'));
let asked32 = '', holder = '';                               // у какой ESP32 прошивку уже узнали; какая её точно хранит, даже если сейчас молчит
let byHand = false;                                          // image выбрали файлом: прошивкой из ESP32 его не подменять
let stopLoading = new AbortController();
let loading: Promise<void> = Promise.resolve();

/** Где лежит прошивка. Страницу отдала эта же плата: вместе с портом, у симулятора он не 80. */
const storeAt = (address: string) => address === location.hostname ? location.host : address;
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
    const address = host.value.trim(), { signal } = stopLoading;
    if (flashing || address === asked32 || !/^[\w.-]+$/.test(address)) return;
    noImage(() => t('store.reading'));
    try {
      const next = await stored(storeAt(address), signal);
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
  if (tab === 'firmware') void showCurrent();
}

replace.onclick = () => { replace.blur(); replaceFile.click(); };
replaceFile.onchange = async () => {
  const picked = replaceFile.files?.[0];
  replaceFile.value = '';
  if (!picked || flashing || opening) return;
  const address = host.value.trim(), bar = $<HTMLProgressElement>('storeProgress');
  flashing = true;
  lockButtons();
  try {
    const next = parseImage(new Uint8Array(await picked.arrayBuffer()));
    bar.hidden = false;
    tellStore(() => t('store.writing'));
    asked32 = '';                                            // при сбое там может оказаться другое: спросить снова
    try { chosen32(await putStored(storeAt(address), next)); } catch (e) { if (!byHand) image = null; throw e; }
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
host.onchange = () => {
  stopLoading.abort();
  stopLoading = new AbortController();
  asked32 = holder = '';
  byHand = false;
  image = null;
  $('storeCard').hidden = true;
  pick.hidden = true;
  tellStore(() => '');
  noImage(() => t('store.reading'));
  lockButtons();
  void showFirmware();
};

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
  if (!now) { put(current, () => t('firmware.connectToSee')); return; }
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
  if (flashing || opening) return;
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
      if (old) await open(dap); else dap.close();
      return;
    }
    say(() => t('update.running'));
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
    say(() => t('status.notConnected'));
  } finally {
    flashing = false;
    progress.hidden = true;
    lockButtons();
    void showFirmware();
  }
}

const tellSpi = line($('spiStatus'));

async function saveSpi() {
  if (flashing || opening) return;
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
    say(() => t('spi.copying'));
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
    if (!runs || !await open(dap)) { dap.close(); say(() => t('status.notConnected')); }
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
    say(() => t('status.notConnected'));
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
  if (flashing || opening) return;
  flashing = true;
  flashCopy = null;
  flashSaved = false;
  lockButtons();
  var2.blur();
  const old = link;
  let dap: Dap | null = null, running = false;
  try {
    tellVar(() => t('flash.connecting'));
    say(() => t('flash.copying'));
    dap = old && await quiet(old) || await dial();
    running = true;
    varBar.hidden = false;
    const copy = await readVariant2(dap, share => { varBar.value = share; tellVar(() => t('flash.reading', { percent: Math.floor(share * 100) })); });
    const day = new Date(), two = (v: number) => String(v).padStart(2, '0'), sum = copy.crc.toString(16).padStart(8, '0');
    const file = `dsopro-flash-${day.getFullYear()}-${two(day.getMonth() + 1)}-${two(day.getDate())}-${sum}.bin`;
    saveFile(file, new Blob([copy.data]));
    flashCopy = copy.data;
    dap.close();
    say(() => t('status.notConnected'));
    tellVar(() => t('flash.taken', { file, crc: sum }));
  } catch (e) {
    dap?.close();
    tellVar(() => t('flash.failed', { error: (e as Error).message })
      + (running ? t('flash.ifFrozen') : ''), true);
    say(() => t('status.notConnected'));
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
  if (flashing || opening) return;
  flashing = true;
  lockButtons();
  const old = link;
  let dap: Dap | null = null;
  try {
    tellBack(() => t('status.connecting'));
    say(() => t('restore.status', { what: what() }));
    dap = old && await quiet(old);
    if (dap) await haltAtStart(dap); else dap = await dial(haltAtStart);
    backBar.hidden = false;
    backBar.value = 0;
    tellBack(await write(dap, share => { backBar.value = share; tellBack(() => t('restore.progress', { what: what(), percent: Math.floor(share * 100) })); }));
  } catch (e) {
    tellBack(() => t('restore.failed', { error: (e as Error).message }), true);
  } finally {
    dap?.close();
    say(() => t('status.notConnected'));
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

// ---- установка поверх стока
const tellInstall = line($('installStatus'));

/** copy: проверенная копия SPI-флеш этого прибора, если её сняли до установки. */
async function install(next: Image, copy: SpiCopy | null) {
  if (flashing || opening) return;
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
    say(() => t('install.running'));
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
    say(() => t('status.notConnected'));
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
  if (link) drop(() => t('status.disconnected')); else void open();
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
