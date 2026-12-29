// Страница: экран прибора и его кнопки.
import { Dap } from './dap.ts';
import { type Key, kHeight, kKeys, kWidth, Scope } from './scope.ts';

const $ = <T extends HTMLElement>(id: string) => document.getElementById(id) as T;
const form = $<HTMLFormElement>('form'), host = $<HTMLInputElement>('host'), connect = $<HTMLButtonElement>('connect');
const status = $('status'), speed = $('speed'), screen = $<HTMLCanvasElement>('screen'), pad = $<HTMLFieldSetElement>('keys');
const shot = $<HTMLButtonElement>('shot'), live = $<HTMLInputElement>('live'), save = $<HTMLButtonElement>('save');

const kLabels: Record<Key, string> = {
  acdc: 'AC/DC', up: '▲', menu: 'MENU', run: 'RUN/STOP', left: '◄', ok: 'MODE/OK', right: '►', auto: 'AUTO',
  probe: '1X/10X', down: '▼', trig: 'TRIG', half: '50%',
};
const kCodes: Record<string, Key> = {                        // место клавиши, а не буква: русская раскладка не мешает
  ArrowUp: 'up', ArrowDown: 'down', ArrowLeft: 'left', ArrowRight: 'right', Enter: 'ok', KeyM: 'menu', KeyR: 'run',
  KeyA: 'auto', KeyC: 'acdc', KeyX: 'probe', KeyT: 'trig', KeyH: 'half',
};
const kHostKey = 'open-dsopro-host';
const kRest = 100;                                           // мс между снимками, чтобы прибор успевал и мерить

let link: { dap: Dap; scope: Scope } | null = null;
let wanted = false;                                          // нужен свежий снимок
const held = new Map<string, Key>();                         // кто держит кнопку: клавиша или палец

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));
const say = (text: string, bad = false) => { status.textContent = text; status.classList.toggle('bad', bad); };

function draw(px: Uint16Array) {
  const image = new ImageData(kWidth, kHeight);
  px.forEach((p, i) => image.data.set([p >> 11 << 3 | p >> 13, (p >> 5 & 63) << 2 | p >> 9 & 3, (p & 31) << 3 | p >> 2 & 7, 255], i * 4));
  screen.getContext('2d')!.putImageData(image, 0, 0);
  save.disabled = false;
}

function setLink(next: typeof link) {
  link = next;
  pad.disabled = shot.disabled = !next;
  connect.textContent = next ? 'Отключить' : 'Подключить';
  host.disabled = !!next;
}

function drop(message: string, bad = false) {
  const old = link;
  releaseAll();
  setLink(null);
  say(message, bad);
  old?.dap.close();
}

async function open() {
  connect.disabled = true;
  say('Подключаюсь…');
  let dap: Dap | undefined;
  try {
    const address = host.value.trim();
    if (!/^[\w.-]+$/.test(address)) throw new Error('Это не имя и не IP-адрес');
    dap = await Dap.open(address);
    await dap.connect();
    say('Ищу прошивку в памяти прибора…');
    const scope = await Scope.find(dap);
    if (!dap.isOpen) throw new Error('Соединение с ESP32 оборвалось');
    try { localStorage.setItem(kHostKey, address); } catch { /* хранилище запрещено: адрес просто не запомнится */ }
    const mine = { dap, scope };
    scope.keys.onerror = e => { if (link === mine) drop(e.message, true); };
    dap.onclose = () => { if (link === mine) drop('Соединение с ESP32 оборвалось', true); };
    setLink(mine);
    say('Подключено');
    wanted = true;
    void watch(mine);
  } catch (e) {
    dap?.close();
    say((e as Error).message, true);
  } finally {
    connect.disabled = false;
  }
}

/** Снимает экран по просьбе, после нажатий и постоянно, если включено. */
async function watch(mine: NonNullable<typeof link>) {
  try {
    while (link === mine) {
      if (!(wanted || live.checked && !document.hidden) || !mine.scope.keys.quiet) { await sleep(20); continue; }
      wanted = false;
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
  if (!key || !link || e.ctrlKey || e.altKey || e.metaKey) return;
  if (on.closest('button, input') && e.code === 'Enter') return;   // Enter на кнопке страницы нажимает её
  e.preventDefault();
  if (!e.repeat) press(e.code, key);
});
addEventListener('keyup', e => release(e.code));
addEventListener('blur', releaseAll);
addEventListener('pagehide', () => link?.dap.close());

form.onsubmit = e => {
  e.preventDefault();
  if (link) drop('Отключено'); else void open();
};
shot.onclick = () => { wanted = true; shot.blur(); };
live.onchange = () => live.blur();
save.onclick = () => {
  save.blur();
  const name = `dso-${new Date().toISOString().slice(0, 19).replace(/[T:]/g, '-')}.png`;
  screen.toBlob(blob => {
    if (!blob) return;
    const a = document.createElement('a');
    a.href = URL.createObjectURL(blob);
    a.download = name;
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 10_000);
  });
};

let saved: string | null = null;
try { saved = localStorage.getItem(kHostKey); } catch { /* хранилище запрещено */ }
host.value = saved ?? 'dap.local';
