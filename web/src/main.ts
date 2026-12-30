// Страница: экран прибора и его кнопки.
import { Dap } from './dap.ts';
import { type Key, kHeight, kKeys, kWidth, Scope } from './scope.ts';
import { copySpi, haltForCopy, haltUnderReset, keyEmpty, letRun, restoreSpi, sameDevice, type SpiCopy, StillHeld } from './stock.ts';
import { crc32, type Image, inspect, installed, installOverStock, interrupted, moreRam, parseImage, parseStock, restoreFlash, update } from './flash.ts';
import { FilePanel, save as saveFile } from './files.ts';
import { Painter } from './screen.ts';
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
const kHostKey = 'open-dsopro-host', kThemeKey = 'open-dsopro-theme', kSlimKey = 'open-dsopro-slim';
const kRest = 100, kCurveRest = 25;                          // мс между снимками и между кривыми, чтобы прибор успевал и мерить, и рисовать у себя

let image: Image | null = null;                              // что записать в прибор
let opening = false, flashing = false;                       // идёт подключение; идёт обновление прошивки
let link: { dap: Dap; scope: Scope } | null = null;
let wanted = false;                                          // нужна свежая картинка
let asked = false;                                           // и именно снимок
const held = new Map<string, Key>();                         // кто держит кнопку: клавиша или палец

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));
const say = (text: string, bad = false) => { status.textContent = text; status.classList.toggle('bad', bad); };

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
  $('connectText').textContent = next ? 'Отключить' : 'Подключить';
  connect.classList.toggle('main', !next);
  if (next) $('idle').hidden = true;                         // дальше на экране остаётся последняя картинка
  lockButtons();
  files.setScope(next?.scope ?? null);
}

function drop(message: string, bad = false) {
  const old = link;
  releaseAll();
  setLink(null);
  say(message, bad);
  old?.dap.close();
}

async function dial(attach = (dap: Dap) => dap.connect()) {
  const address = host.value.trim();
  if (!/^[\w.-]+$/.test(address)) throw new Error('Это не имя и не IP-адрес');
  const dap = await Dap.open(address);
  try { await attach(dap); } catch (e) { dap.close(); throw e; }
  try { localStorage.setItem(kHostKey, address); } catch { /* хранилище запрещено: адрес просто не запомнится */ }
  return dap;
}

/** ready: связь уже есть, прибор только что прошит. */
async function open(ready?: Dap): Promise<boolean> {
  opening = true;
  lockButtons();
  say('Подключаюсь…');
  let dap = ready;
  try {
    dap ??= await dial();
    if (await interrupted(dap)) throw new Error('В приборе нет рабочей прошивки, скорее всего прервано обновление. Откройте раздел «Прошивка» и нажмите «Обновить»');
    say('Ищу прошивку в памяти прибора…');
    const scope = await Scope.find(dap);
    if (!dap.isOpen) throw new Error('Соединение с ESP32 оборвалось');
    const mine = { dap, scope };
    scope.keys.onerror = e => { if (link === mine) drop(e.message, true); };
    dap.onclose = () => { if (link === mine) drop('Соединение с ESP32 оборвалось', true); };
    setLink(mine);
    say('Подключено');
    wanted = true;
    void watch(mine);
    if (tab === 'firmware') void showCurrent();
    return true;
  } catch (e) {
    dap?.close();
    say((e as Error).message, true);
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
            speed.textContent = `кривая, кадров в секунду: ${(frames * 1000 / ms).toFixed(0)}`;
            frames = 0;
            since = performance.now();
          }
          await sleep(kCurveRest);
          continue;
        }
        if (frame === 'old') {
          curves = false;
          say('Подключено. Прошивка в приборе старая и отдаёт только снимки: они медленнее и перезапускают захват');
        }
      }
      wanted = asked = false;
      const from = performance.now(), before = mine.dap.exchanges;
      const px = await mine.scope.shot();
      if (link !== mine) return;
      const ms = performance.now() - from;
      draw(px);
      speed.textContent = `снимок ${(ms / 1000).toFixed(2).replace('.', ',')} с, обменов ${mine.dap.exchanges - before}`;
      await sleep(kRest);
    }
  } catch (e) {
    if (link === mine) drop((e as Error).message, true);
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
  if (tab === 'firmware') void showCurrent();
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
const tell = (text: string, bad = false) => { flashStatus.textContent = text; flashStatus.classList.toggle('bad', bad); };
const spiButton = $<HTMLButtonElement>('spiCopy'), spiCheck = $<HTMLButtonElement>('spiCheck'), spiFile = $<HTMLInputElement>('spiFile');
const var2 = $<HTMLButtonElement>('var2'), varBar = $<HTMLProgressElement>('varProgress');
const var2Check = $<HTMLButtonElement>('var2Check'), var2File = $<HTMLInputElement>('var2File');
const installButton = $<HTMLButtonElement>('install'), installBar = $<HTMLProgressElement>('installProgress');
let spi: SpiCopy | null = null;                              // последняя снятая копия, с ней сверяется выбранный файл
let spiSaved = false;                                        // файл этой копии проверен и ключ в ней есть: по нему узнаём прибор
let flashCopy: Uint8Array | null = null, flashSaved = false; // то же про копию внутренней flash
const title = (b: { version: string; id: string }) => `${b.version}, сборка ${b.id}`;

function lockButtons() {
  connect.disabled = opening || flashing;
  host.disabled = opening || flashing || !!link;
  document.body.dataset.link = opening || flashing ? 'busy' : link ? 'on' : 'off';
  pick.disabled = flashing;
  updateButton.disabled = opening || flashing || !image;
  spiButton.disabled = opening || flashing;
  spiCheck.disabled = flashing || !spi;
  var2.disabled = opening || flashing;
  var2Check.disabled = flashing || !flashCopy;
  $<HTMLButtonElement>('spiBack').disabled = $<HTMLButtonElement>('flashBack').disabled = opening || flashing;
  installButton.disabled = opening || flashing || !image;
}

function choose(next: Image, from: string) {
  image = next;
  $('choice').textContent = `Будет записана версия ${title(next)}, ${from}.`;
  $('stockChoice').textContent = `Запишется версия ${title(next)}, выбранная в разделе «Прошивка».`;
  lockButtons();
}

let ticket = 0;                                              // растёт с каждым чтением версии, прошлое чтение тогда бросает работу
let reading: Promise<void> = Promise.resolve();

function showCurrent() { const mine = ++ticket; reading = reading.then(() => readCurrent(mine)); return reading; }

async function readCurrent(mine: number) {
  const now = link, current = $('current'), go = () => mine === ticket && link === now && !flashing;
  if (!go()) return;
  if (!now) { current.textContent = 'Чтобы узнать версию в приборе, подключитесь к нему.'; return; }
  current.textContent = 'Читаю версию в приборе…';
  try {
    const build = await installed(now.dap, go);
    if (go()) current.textContent = !build ? 'В приборе версия старше 0.3, её номер страница узнать не может.'
      : !build.whole ? `Прошивка в приборе повреждена, версия ${title(build)}. Обновите её.`
      : `В приборе версия ${title(build)}.${build.id === image?.id ? ' Это та же самая сборка.' : ''}`;
  } catch (e) { if (go()) current.textContent = (e as Error).message; }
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
    tell('Проверяю прибор…');
    const info = old && await Promise.race([old.scope.info().catch(() => null), sleep(2000).then(() => null)]);
    const battery = Number(info?.get('battery') ?? -1);
    dap = old && await quiet(old) || await dial();
    const state = await inspect(dap);
    const notes = [
      `Записать в прибор версию ${title(next)}?`,
      state === 'empty' ? 'Внутренняя flash прибора пуста. Вернуть сток потом получится, только если сохранены его прошивка и копия SPI-флеш' : '',
      battery >= 0 && battery < 20 ? `Заряд всего ${battery} %, лучше сначала зарядить прибор.` : '',
      'Не выключайте прибор, пока запись не закончится.',
    ];
    if (!confirm(notes.filter(Boolean).join(' '))) {
      tell('');
      if (old) await open(dap); else dap.close();
      return;
    }
    say('Идёт обновление прошивки');
    progress.hidden = false;
    const from = performance.now();
    await update(dap, next, state, share => { progress.value = share; tell(share < 1 ? `Записываю и сверяю: ${Math.floor(share * 100)} %` : 'Записано, прибор запускается…'); });
    const took = ((performance.now() - from) / 1000).toFixed(0);
    tell(await open(dap) ? `Готово за ${took} с: записано, сверено, прибор запустился с версией ${title(next)}.` : 'Прошивка записана и сверена, но прибор не ответил. Выключите и включите его, затем подключитесь.', !link);
  } catch (e) {
    dap?.close();
    tell((e as Error).message, true);
    say('Не подключено');
  } finally {
    flashing = false;
    progress.hidden = true;
    lockButtons();
    void showCurrent();
  }
}

function tellSpi(text: string, bad = false) { $('spiStatus').textContent = text; $('spiStatus').classList.toggle('bad', bad); }

async function saveSpi() {
  if (flashing || opening) return;
  flashing = true;
  spi = null;
  spiSaved = false;
  lockButtons();
  spiButton.blur();
  const bar = $<HTMLProgressElement>('spiProgress'), old = link;
  let dap: Dap | null = null, touched = false, halted = false;
  const halt = (d: Dap) => { touched = true; return haltForCopy(d); };
  try {
    tellSpi('Подключаюсь…');
    say('Идёт копирование SPI-флеш');
    dap = old && await quiet(old);
    if (dap) await halt(dap); else dap = await dial(halt);
    halted = true;
    bar.hidden = false;
    const copy = await copySpi(dap, share => { bar.value = share; tellSpi(`Читаю дважды и сравниваю: ${Math.floor(share * 100)} %`); });
    // Под защитой номер чипа не прочитать, поэтому копии различаются датой и суммой. Такую же CRC32 печатает scope.py.
    const day = new Date(), two = (v: number) => String(v).padStart(2, '0'), sum = crc32(copy.data).toString(16).padStart(8, '0');
    const file = `dsopro-spi-${day.getFullYear()}-${two(day.getMonth() + 1)}-${two(day.getDate())}-${sum}.bin`;
    saveFile(file, new Blob([copy.data]));
    spi = copy;
    const runs = await letRun(dap).catch(() => null);         // null: неясно
    if (!runs || !await open(dap)) { dap.close(); say('Не подключено'); }
    tellSpi([`Копия снята, браузер сохраняет ${file}. Теперь нажмите «Проверить сохранённый файл» и выберите его.`,
      `CRC32 ${sum}.`,
      copy.chip ? `Номер чипа ${copy.chip}, запишите его.` : 'Номер чипа не прочитался',
      keyEmpty(copy.data) ? 'Внимание: ключа активации в приборе нет, на сток с этой копией не вернуться.' : '',
      runs ? '' : runs === null ? 'Если экран прибора не загорелся, выключите и включите его.' : 'Выключите и включите прибор: сам он после копирования не запустится.'].filter(Boolean).join(' '), keyEmpty(copy.data));
  } catch (e) {
    const runs = halted && dap?.isOpen && await letRun(dap).catch(() => false);
    dap?.close();
    tellSpi(`Копия не снята: ${(e as Error).message}. ${runs || !touched || e instanceof StillHeld ? '' : 'Если экран прибора погас или застыл, выключите и включите его.'}`, true);
    say('Не подключено');
  } finally {
    flashing = false;
    bar.hidden = true;
    lockButtons();
    void showCurrent();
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
  tellSpi(good ? `Файл ${chosen.name} совпадает с памятью прибора. Храните его: он подходит только к этому прибору. ${keyEmpty(copy.data) ? 'Нужных данных в нём нет, на сток с ним не вернуться.'
      : 'Здесь калибровка, но не сама стоковая прошивка. Подходит ли ключ, страница не проверяет.'}`
    : `${chosen.name}: это не та копия или она записалась не целиком. Выберите другой файл или снимите копию снова.`, !good || keyEmpty(copy.data));
};

// ---- копия внутренней flash, Вариант 2
const tellVar = (text: string, bad = false) => { $('varStatus').textContent = text; $('varStatus').classList.toggle('bad', bad); };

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
    tellVar('Подключаюсь, прибор должен быть включён и работать…');
    say('Идёт копирование внутренней flash');
    dap = old && await quiet(old) || await dial();
    running = true;
    varBar.hidden = false;
    const copy = await readVariant2(dap, share => { varBar.value = share; tellVar(`Читаю дважды: ${Math.floor(share * 100)} %`); });
    const day = new Date(), two = (v: number) => String(v).padStart(2, '0'), sum = copy.crc.toString(16).padStart(8, '0');
    const file = `dsopro-flash-${day.getFullYear()}-${two(day.getMonth() + 1)}-${two(day.getDate())}-${sum}.bin`;
    saveFile(file, new Blob([copy.data]));
    flashCopy = copy.data;
    dap.close();
    say('Не подключено');
    tellVar(`Копия внутренней flash снята, браузер сохраняет ${file}. CRC32 ${sum}. Выключите и включите прибор. `
      + 'Для возврата на сток нужна ещё копия SPI-флеш, ее проще снять после перепрошивки');
  } catch (e) {
    dap?.close();
    tellVar(`Копия не снята: ${(e as Error).message}.${running ? ' Если экран прибора замер, выключите и включите его.' : ''}`, true);
    say('Не подключено');
  } finally {
    flashing = false;
    varBar.hidden = true;
    lockButtons();
    void showCurrent();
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
  tellVar(flashSaved ? `Файл ${chosen.name} совпадает с памятью прибора. Храните его вместе с копией SPI-флеш.`
    : `${chosen.name}: это не та копия или она записалась не целиком. Выберите другой файл или снимите копию снова.`, !flashSaved);
};

// ---- возврат на сток
const backBar = $<HTMLProgressElement>('backProgress');
const tellBack = (text: string, bad = false) => { $('backStatus').textContent = text; $('backStatus').classList.toggle('bad', bad); };

/** Остановить прибор, записать в него, отпустить. Что получилось, говорит write. */
async function restore(what: string, write: (dap: Dap, progress: (share: number) => void) => Promise<string>) {
  if (flashing || opening) return;
  flashing = true;
  lockButtons();
  const old = link;
  let dap: Dap | null = null;
  try {
    tellBack('Подключаюсь…');
    say(`Идёт восстановление ${what}`);
    dap = old && await quiet(old);
    if (dap) await haltForCopy(dap); else dap = await dial(haltForCopy);
    backBar.hidden = false;
    backBar.value = 0;
    tellBack(await write(dap, share => { backBar.value = share; tellBack(`Восстанавливаю ${what}: ${Math.floor(share * 100)} %`); }));
  } catch (e) {
    tellBack(`${(e as Error).message}. Выключите и включите прибор. Восстановление можно повторить.`, true);
  } finally {
    dap?.close();
    say('Не подключено');
    flashing = false;
    backBar.hidden = true;
    lockButtons();
    void showCurrent();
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
    } catch (e) { tellBack(`${chosen.name}: ${(e as Error).message}`, true); }
  };
}

fromFile('spiBack', 'spiBackFile', d => { if (d.length < 1 << 21 || keyEmpty(d)) throw new Error('это не полная копия SPI-флеш'); }, d => {
  if (!confirm('Файлы, настройки и калибровка в SPI-флеш станут такими, как в копии. Восстановить?')) return;
  void restore('SPI-флеш', async (dap, progress) => {
    const n = await restoreSpi(dap, d, progress);
    await letRun(dap).catch(() => false);
    return `SPI-флеш совпадает с копией там, где пишет open-dsoPro. Переписано секторов: ${n}. Если экран прибора не загорелся, выключите и включите его.`;
  });
});

fromFile('flashBack', 'flashBackFile', parseStock, d => {
  if (!confirm('open-dsoPro сотрётся, вместо неё запишется прошивка из файла. Берите копию только с этого прибора. SPI-флеш восстановите до этого. Записать?')) return;
  void restore('прошивки', async (dap, progress) => {
    await restoreFlash(dap, d, progress);
    return 'Прошивка из файла записана и сверена. Выключите и включите прибор.';
  });
});

// ---- установка поверх стока
const tellInstall = (text: string, bad = false) => { $('installStatus').textContent = text; $('installStatus').classList.toggle('bad', bad); };

/** copy: проверенная копия SPI-флеш этого прибора, если её сняли до установки. */
async function install(next: Image, copy: SpiCopy | null) {
  if (flashing || opening) return;
  installButton.blur();
  if (!flashSaved && !confirm('Проверенной копии внутренней flash нет. Вернуться на сток после установки НЕ получится. Всё равно продолжить?')) return;
  if (!confirm(`Стоковая прошивка будет стёрта безвозвратно, вместо неё запишется версия ${title(next)}. Зарядите прибор и не выключайте его, `
    + 'пока запись не закончится. Поставить?')) return;
  flashing = true;
  lockButtons();
  const old = link;
  let dap: Dap | null = null, halted = false, writing = false;
  try {
    tellInstall('Подключаюсь под сбросом…');
    say('Идёт установка прошивки');
    dap = old && await quiet(old);
    if (dap) await haltUnderReset(dap); else dap = await dial(haltUnderReset);
    halted = true;
    if (copy && !await sameDevice(dap, copy.data)) throw new Error('Копия SPI-флеш снята с другого прибора. Подключите тот прибор или обновите страницу');
    if (await moreRam(dap) && !confirm('У этого чипа памяти больше, чем у DSO Pro: возможно, это другое устройство. Его прошивка сотрётся безвозвратно. Всё равно продолжить?'))
      throw new Error('Отменено');
    installBar.hidden = false;
    installBar.removeAttribute('value');                     // сколько займёт снятие защиты, неизвестно
    tellInstall('Снимаю read only, сток стирается…');
    writing = true;
    await installOverStock(dap, next, share => { installBar.value = share; tellInstall(share < 1 ? `Записываю и сверяю: ${Math.floor(share * 100)} %` : 'Записано, прибор запускается…'); });
    tellInstall(await open(dap) ? `Готово: прибор запустился с версией ${title(next)}.${copy ? '' : ' Теперь снимите копию SPI-флеш, шаг 3.'}` : 'Прошивка записана и сверена, но прибор не ответил. Выключите и включите его, затем подключитесь.', !link);
  } catch (e) {
    const runs = !writing && halted && dap?.isOpen && await letRun(dap).catch(() => false);
    dap?.close();
    tellInstall(`${writing ? '' : 'Установка не началась, прошивка не тронута: '}${(e as Error).message}.`
      + (writing || runs || e instanceof StillHeld ? '' : ' Если экран прибора погас или застыл, выключите и включите его.'), true);
    say('Не подключено');
  } finally {
    flashing = false;
    installBar.hidden = true;
    lockButtons();
    void showCurrent();
  }
}
installButton.onclick = () => { if (image) void install(image, spiSaved ? spi : null); };

updateButton.onclick = () => { if (image) void flash(image); };
pick.onclick = () => { pick.blur(); file.click(); };
file.onchange = async () => {
  const chosen = file.files?.[0];
  file.value = '';
  if (!chosen) return;
  try { choose(parseImage(new Uint8Array(await chosen.arrayBuffer())), `файл ${chosen.name}`); tell(''); } catch (e) { tell((e as Error).message, true); }
  void showCurrent();
};
addEventListener('beforeunload', e => { if (flashing) e.preventDefault(); });

// build.mjs кладёт в страницу собранную рядом прошивку: сжатую, в base64.
const packed = document.getElementById('image')?.textContent;
if (packed) void (async () => {
  const gz = Uint8Array.from(atob(packed.trim()), c => c.charCodeAt(0));
  choose(parseImage(new Uint8Array(await new Response(new Blob([gz]).stream().pipeThrough(new DecompressionStream('gzip'))).arrayBuffer())), 'она вложена в эту страницу');
})().catch(e => tell((e as Error).message, true));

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

addEventListener('keyup', e => release(e.code));
addEventListener('blur', releaseAll);
addEventListener('pagehide', () => link?.dap.close());

form.onsubmit = e => {
  e.preventDefault();
  if (flashing || opening) return;
  if (link) drop('Отключено'); else void open();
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

let saved: string | null = null;
try { saved = localStorage.getItem(kHostKey); setTheme(localStorage.getItem(kThemeKey) ?? ''); setSlim(!!localStorage.getItem(kSlimKey)); } catch { /* хранилище запрещено */ }
// Страницу отдала сама ESP32: тогда и прибор там же.
host.value = location.protocol === 'http:' ? location.hostname : saved ?? 'dap.local';
