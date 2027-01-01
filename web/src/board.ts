// Обновление прошивки самой ESP32: проверить файл, отдать плате, дождаться её после перезапуска. Вторая половина в esp32/src/ota.hpp.
// Плата держит старую прошивку, пока с новой кто-нибудь не свяжется. Здесь это делает первый же вопрос state.
import { t } from './lang.ts';
import { giveCable, NoAnswer } from './store.ts';
import { type Cable, kBoard } from './usb.ts';
import { asker, type Net } from './wifi.ts';

export interface BoardImage { data: Uint8Array<ArrayBuffer>; version: string; build: string }
const kFull = 0x10000, kPassport = 0x120, kSha = 176, kMost = 0x1C0000;   // в полном файле прошивка лежит с 64 КБ; kSha: номер сборки внутри неё

/** Файл esp32c3-full.bin из выпуска или одна прошивка из него (firmware.bin из сборки). */
export function parseBoard(file: Uint8Array): BoardImage {
  const full = file.length > kFull && file[0x8000] === 0xAA && file[0x8001] === 0x50;   // таблица разделов
  const d = new Uint8Array(full ? file.subarray(kFull) : file), view = new DataView(d.buffer);
  const text = (at: number) => new TextDecoder().decode(d.subarray(at, at + 8)).replace(/\0.*$/s, '');
  if (d.length < kPassport + 16 || d[0] !== 0xE9 || view.getUint16(12, true) !== 5 || text(kPassport) !== 'dsoEsp32') throw new Error(t('board.foreign'));
  // Длину считаем по заголовкам частей: обрезанный файл плата тоже не примет, но узнать об этом лучше сразу.
  let end = 24;
  for (let i = 0; i < d[1]; i++) {
    if (end + 8 > d.length) throw new Error(t('board.cut'));
    end += 8 + view.getUint32(end + 4, true);
  }
  end = (end + 16 & ~15) + 32;                               // сумма в конце строки из 16 байт и SHA-256
  if (end > d.length || end > kMost) throw new Error(t('board.cut'));
  return { data: d.slice(0, end), version: text(kPassport + 8), build: [...d.subarray(kSha, kSha + 4)].map(b => b.toString(16).padStart(2, '0')).join('') };
}

const sleep = (ms: number) => new Promise<void>(ok => setTimeout(ok, ms));

async function give(at: string | Cable, data: Uint8Array<ArrayBuffer>, onShare: (share: number) => void): Promise<string | null> {
  if (typeof at !== 'string') return giveCable(at, kBoard, data, onShare);
  let r: Response;
  try { r = await fetch(`http://${at}/api/board`, { method: 'POST', body: data, signal: AbortSignal.timeout(120_000) }); } catch { throw new NoAnswer(t('board.lost')); }
  return r.ok ? null : r.text().catch(() => String(r.status));
}

export interface Renewal {
  onShare(share: number): void;
  onWait(): void;                                            // файл отдан, плата перезапускается
  reopen(): Promise<Cable>;                                  // порт после перезапуска пропал: открыть снова
  waitMs?: number; every?: number;
}
/** Обновить плату. Возвращает её состояние после перезапуска; если сборка в нём старая, новая не заработала. */
export async function renew(at: string | Cable, next: BoardImage, how: Renewal): Promise<Net> {
  let why: string | null = null, sure = true;
  // Ответа нет, но файл мог дойти целиком. Тогда плата перезапустится, и узнать об этом можно только у неё.
  try { why = await give(at, next.data, how.onShare); } catch (e) { if (!(e instanceof NoAnswer)) throw e; sure = false; }
  const from = Date.now(), every = how.every ?? 1000;
  if (why !== null) throw new Error(t('board.refused', { error: why }));
  how.onWait();
  let own: Cable | null = null, last = at;
  try {
    while (Date.now() - from < (how.waitMs ?? 240_000)) {    // дольше, чем плата ждёт до возврата старой
      await sleep(every);
      try {
        if (typeof last !== 'string') {
          if (!last.isOpen) last = own = await how.reopen();
          else if (!await last.greet(every * 2)) continue;
        }
        const now = await asker(last)('state');
        if (now.up * 1000 < Date.now() - from + 1000 || !sure && now.build === next.build) return now;   // иначе это ещё прежняя, до перезапуска
        if (!sure && Date.now() - from > every * 10) break;  // работает и не перезапускается: файл дошёл не целиком
      } catch { continue; /* ещё не поднялась */ }
    }
    if (!sure && Date.now() - from < (how.waitMs ?? 240_000)) throw new Error(t('board.lost'));
  } finally { own?.close(); }
  throw new Error(t('board.silent'));
}
