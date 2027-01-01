// Wi-Fi платы ESP32: сеть, качество связи с роутером, мощность передатчика. Команды описаны в esp32/src/net.hpp.
// По USB доступно всё, даже когда сети ещё нет, а прибор не подключён. По Wi-Fi сеть меняют на странице платы /wifi.
import { type Key, t } from './lang.ts';
import { type Cable, kNet } from './usb.ts';

export interface Check { running: boolean; sent: number; got: number; ms: number; worst: number }
export interface Net {
  version: string; build: string; up: number;                // прошивка платы и сколько секунд она работает
  ssid: string; connected: boolean; ip: string; why: string;
  rssi: number;                                              // как плата слышит роутер, дБм
  power: number; kept: number;                               // мощность сейчас и записанная, в четвертях дБм
  scan: 'running' | 'failed' | 'done'; nets: string[];
  ping: Check;
}
export type Ask = (command: string) => Promise<Net>;
export const kPowers = [8, 20, 34, 44, 52, 60, 68, 78], kUsualPower = 34;

const kWhy: Record<string, Key> = {                          // плата отвечает по-английски
  'network not found': 'net.notFound',
  'probably a wrong password': 'net.wrongPassword',
  'unsuitable network security, check whether it needs a password': 'net.security',
  'the router refused the connection': 'net.routerRefused',
  'The network name is missing or too long': 'net.badName',
  'A Wi-Fi password has 8 to 63 characters': 'net.badPassword',
  'The board is not connected to a network': 'net.offline',
  'The trial of the transmit power is over': 'net.trialOver',
};
export const reason = (s: string) => s in kWhy ? t(kWhy[s]) : s;
const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));

/** Плата с прошлой прошивкой этих команд не знает. */
export class NoNet extends Error {}
/** По Wi-Fi плата не ответила. На неудачной мощности так и бывает, через полминуты она вернёт прежнюю. */
export class Lost extends Error {}

export function asker(at: string | Cable): Ask {
  return async command => {
    if (typeof at !== 'string') {
      const r = await at.ask(kNet, new TextEncoder().encode(command)), text = new TextDecoder().decode(r.subarray(1));
      if (r[0]) throw new Error(reason(text));
      return JSON.parse(text);
    }
    let r: Response;
    try { r = await fetch(`http://${at}/api/net`, { method: 'POST', body: command, cache: 'no-store', signal: AbortSignal.timeout(5000) }); }
    catch { throw new Lost(t('net.lost')); }
    if (r.status === 400) throw new Error(reason(await r.text()));
    if (!r.ok || r.headers.get('content-type') !== 'application/json') throw new NoNet(t('net.old'));
    return r.json();
  };
}

export async function scan(ask: Ask, every = 500): Promise<Net> {
  let n = await ask('scan');
  for (let i = 0; n.scan === 'running' && i < 40; i++) { await sleep(every); n = await ask('state'); }
  if (n.scan !== 'done') throw new Error(t('net.scanFailed'));
  return n;
}

/** Подключить плату к сети и дождаться, чем кончится. */
export async function join(ask: Ask, name: string, password: string, every = 1000): Promise<Net> {
  await ask(`wifi\n${name}\n${password}`);
  let why = '';
  for (let i = 0; i < 40; i++) {
    await sleep(every);
    const n = await ask('state');
    if (n.connected && n.ssid === name.trim()) return n;
    why = n.why || why;
    if (why && i >= 14) break;                               // плата уже попробовала дважды, вторая попытка через 12 с
  }
  throw new Error(why ? reason(why) : t('net.timeout'));
}

export async function check(ask: Ask, every = 500): Promise<Check> {
  let n = await ask('ping');
  for (let i = 0; n.ping.running && i < 40; i++) { await sleep(every); n = await ask('state'); }
  return n.ping;
}

/**
 * Стало ли хуже. Время ответа прыгает и само. Замеры на плате 01.01.2027: 8,5 и 11 дБм 1–6 мс, 13 дБм 11–18 мс,
 * с 15 дБм роутер не слышит плату совсем, хотя сеть ещё числится подключённой.
 */
export const worse = (was: Check, now: Check) => was.got > 0 && (now.sent - now.got >= was.sent - was.got + 2 || now.ms > was.ms + Math.max(6, was.ms / 2));
/** Связь плохая: теряется больше одного ответа из десяти. Роутер, который не отвечает вовсе, ни о чём не говорит. */
export const poor = (c: Check) => c.got > 0 && (c.sent - c.got) * 10 > c.sent;

/** Дождаться, пока плата вернётся в сеть: ищет она раз в 12 с. false: не вернулась. */
async function online(ask: Ask, every: number): Promise<boolean> {
  for (let i = 0; i < 60; i++) {
    try { if ((await ask('state')).connected) return true; } catch (e) { if (!(e instanceof Lost)) throw e; }
    await sleep(every);
  }
  return false;
}

export interface Trial { was: Check | null; now: Check | null; stays: boolean }
/** Попробовать мощность. Хуже: вернуть прежнюю. Если связь с платой пропадёт, она через полминуты вернёт её сама. */
export async function tryPower(ask: Ask, power: number, every = 500): Promise<Trial> {
  const before = await ask('state'), was = before.connected ? await check(ask, every) : null;
  await ask(`power ${power}`);
  await sleep(every * 2);
  let now: Check | null = null, stays = true;
  if (was) {
    try { now = await check(ask, every); stays = !worse(was, now); } catch (e) {
      if ((await ask('state')).connected) throw e;
      stays = false;                                         // плата выпала из сети
    }
  }
  const last = stays ? power : before.kept;
  if (!stays) await ask(`power ${last}`);
  await ask(`keep ${last}`);
  if (was && !now) await online(ask, every);
  return { was, now, stays };
}

export interface Step { power: number; check: Check | null }  // null: плата пропала или выпала из сети
const kFirst = 20, kGiveUp = 52;                             // с 5 дБм; если до 13 дБм роутер молчит, дальше не поможет

/** Из почти одинаковых лучше ближайшая к обычной: у слишком малой нет запаса на расстояние. undefined: роутер ни разу не ответил. */
export function best(steps: Step[]): number | undefined {
  const heard = steps.filter((s): s is Step & { check: Check } => !!s.check?.got);
  const top = heard.toSorted((a, b) => (a.check.sent - a.check.got) - (b.check.sent - b.check.got) || a.check.ms - b.check.ms)[0];
  const far = (p: number) => Math.abs(p - kUsualPower);
  return heard.filter(s => !worse(top.check, s.check)).toSorted((a, b) => far(a.power) - far(b.power))[0]?.power;
}

/** Подобрать мощность: от малой к большой, пока не станет хуже. Не вышло: остаётся прежняя. Возвращает выбранную. */
export async function tunePower(ask: Ask, onStep: (steps: Step[], next: number) => void, every = 500): Promise<number> {
  const before = await ask('state'), steps: Step[] = [];
  if (!before.connected) throw new Error(reason('The board is not connected to a network'));
  const settle = async (power: number) => {                  // плата могла пропасть: дождаться, пока она вернёт прежнюю мощность сама
    for (let i = 0; ; i++) {
      try { await ask(`power ${power}`); await ask(`keep ${power}`); return; } catch (e) { if (!(e instanceof Lost) || i === 20) throw e; }
      await sleep(every * 4);
    }
  };
  let chosen: number | undefined;
  try {
    for (const power of kPowers.filter(p => p >= kFirst)) {
      onStep(steps, power);
      let now: Check | null = null;
      try {
        await ask(`power ${power}`);
        await sleep(every);
        now = await check(ask, every);
      } catch (e) { if (!(e instanceof Lost) && (await ask('state').catch(() => null))?.connected) throw e; }
      steps.push({ power, check: now });
      const top = steps.find(s => s.power === best(steps))?.check;
      if (top ? power > kUsualPower && (!now || worse(top, now)) : power >= kGiveUp) break;
      if (now) continue;
      await settle(before.kept);                             // выпала из сети: следующую мощность проверять, только когда вернётся
      if (!await online(ask, every)) break;
    }
    chosen = best(steps);
  } finally { await settle(chosen ?? before.kept); }
  await online(ask, every);
  if (chosen === undefined) throw new Error(t('net.cannotTune'));
  return chosen;
}
