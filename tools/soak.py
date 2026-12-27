#!/usr/bin/env python3
"""Долгая проверка прибора на случайных сигналах и настройках. Провода, питание и генератор те же, что у bench.py.

  python tools/soak.py --gen COM7 --esp32 dap.local --minutes 120      на приборе, пишет в .pio/soak
  python tools/soak.py --gen COM7 --esp32 dap.local --only meter boot  только эти этапы
  python tools/soak.py --sim --minutes 1 --only meter                  без железа: проверить сам скрипт
  python tools/soak.py --report .pio/soak                              сводка уже записанного

Идёт кругами, в каждом все этапы и новые случайные числа, поэтому обрыв посередине прежнего не портит. Каждый случай сразу
дописывается в log.jsonl. Упавший случай повторяется с теми же числами: видно, постоянная это ошибка или редкая.
Круги можно запускать порознь: --turns 1 --part 1, потом --part 2 и так далее. Журнал общий, сводка тоже.
Ошибка в самом скрипте портит один случай. После третьей этап до конца запуска пропускается.
Связь с отладчиком пропала: ждёт её и продолжает. Прибор завис: записывает место, перезапускает его и продолжает.
СБРАСЫВАЕТ НАСТРОЙКИ прибора. Сохраняет на нём по файлу за круг и удаляет его: чужие файлы не трогает, а если они есть, этап пропускает.
Нужна четвёртая версия генератора: pio run -d tools/generator -t upload --upload-port COM7
"""
import argparse, collections, contextlib, io, json, math, os, random, re, statistics, subprocess, sys, time, traceback

import bench
import scope as dso
from bench import DISPLAY, MS, TRIGGER, US
from scope import Error

ROOT = bench.ROOT
ACQUIRE, FAST20 = bench.ACQUIRE, bench.FAST20
TIMEBASES = [100, 250, 500, 1 * US, 2 * US, 5 * US, 10 * US, 20 * US, 50 * US, 100 * US, 200 * US, 500 * US, 1 * MS, 2 * MS, 5 * MS,
             10 * MS, 20 * MS, 50 * MS]
TRACES = ['обычный', 'Phosphor', 'Persistence', 'Average 4', 'Average 16', 'Average 64']
COUNTERS = ('records', 'scan_gaps', 'late_stops', 'lost_records')     # Acquisition::Stats, в памяти подряд


class Gone(Exception):
    """Пропала связь с отладчиком, прибор тут ни при чём."""


def gaps(seed, first, last, count):
    """Те же промежутки, что у генератора, мкс: gen::Gaps в command.hpp."""
    x, out = seed, []
    for _ in range(count):
        x ^= x << 13 & 0xFFFFFFFF
        x ^= x >> 17
        x ^= x << 5 & 0xFFFFFFFF
        out.append(first + x % (last - first + 1))
    return out


def real_hz(hz):
    """Частота, которую ШИМ генератора даёт на самом деле: делитель 80 МГц с точностью 1/256."""
    bits = 1
    while bits < 14 and (80_000_000 >> (bits + 1)) >= hz:
        bits += 1
    div = ((80_000_000 << 8) + (hz << bits) // 2) // (hz << bits)
    return 80_000_000 * 256 / div / (1 << bits), bits


class Soak(bench.Bench):
    def __init__(self, ocd, gen, out, sim):
        super().__init__(ocd, gen, out, 60, True)
        self.sim, self.at, self.data = sim, None, {}

    def note(self, **values):
        self.data.update(values)

    # --- счётчики прямо из памяти: info() на миллисекунды занимает прибор и сам мешал бы поиску

    def find_counters(self):
        """Ищем в памяти четыре счётчика подряд. Захват на это время стоит, иначе они бы менялись."""
        self.at = None
        if self.sim:
            return
        if self.info()['running']:
            self.keys('run')
            self.wait_for(lambda i: not i['running'], 5000, 'остановка')
        i = self.info()
        want = [i[k] for k in COUNTERS]
        ram = []
        for a in range(dso.RAM, dso.RAM + dso.RAM_SIZE, 4096):
            ram += self.scope.ocd.read(a, 1024)
        found = [n for n in range(len(ram) - 3) if ram[n:n + 4] == want]
        self.keys('run')
        if want[0] and len(found) == 1:
            self.at = dso.RAM + found[0] * 4

    def counters(self):
        if self.at:
            return dict(zip(COUNTERS, self.scope.ocd.read(self.at, 4)))
        i = self.info()
        return {k: i[k] for k in COUNTERS}

    # --- настройки

    def range(self, uv):
        for _ in range(10):
            now = self.info()['uv_div']
            if now == uv:
                return
            self.keys('down' if now < uv else 'up')
        raise Error(f'нет предела {uv / 1e6} В/дел')

    def root(self, row, keys):
        self.keys(f'menu down*{row} {keys}')
        self.close_menu()

    def ready(self, level=True):
        """Уровень на середину меандра 3,3 В."""
        if level:
            self.signal('square 1000 500')
            self.level()

    def stop(self):
        self.keys('run')
        return self.wait_for(lambda i: not i['running'], 4000, 'остановка')


# --- этапы. Каждый: список случаев (словарей), и функция, которая один случай проверяет.

def grid_error(points, middle):
    """Все переходы через середину против ровной сетки: (период в точках, худшее отклонение в точках, сколько фронтов)."""
    out = []
    for up in (True, False):
        at = [n - 1 + (middle - p) / (q - p) for n, (p, q) in enumerate(zip(points, points[1:]), 1)
              if ((p < middle <= q) if up else (p >= middle > q))]
        if len(at) < 5:
            continue
        k = len(at)
        mx, my = (k - 1) / 2, sum(at) / k
        step = sum((i - mx) * (y - my) for i, y in enumerate(at)) / sum((i - mx) ** 2 for i in range(k))
        out.append((step, max(abs(y - my - (i - mx) * step) for i, y in enumerate(at)), k))
    return max(out, key=lambda t: t[1]) if out else None


def meter_cases(r):
    out = []
    for _ in range(16):
        tb = r.choice(TIMEBASES[1:16])
        hz = min(3_000_000, max(12, int(10 ** r.uniform(math.log10(1.5), 2.2) / (tb * 10 / 1e9))))
        duty = r.choice([500, 500, r.randrange(100, 900, 50)]) if hz < 200_000 else 500
        out.append(dict(tb=tb, hz=hz, duty=duty, uv=r.choice([1, 1, 2, 5, 10]) * 1_000_000, fast20=r.random() < 0.3,
                        pre=r.randrange(1, 10), acquire=r.choice([0, 0, 1, 2, 3]), mode=r.choice(['auto', 'normal'])))
    return out


def meter(b, c):
    """Случайный меандр на случайной развёртке: частота, заполнение, размах, и вся запись по фронтам, нет ли сдвига."""
    b.ready()
    hz, bits = real_hz(c['hz'])
    if c['fast20']:
        b.root(FAST20, 'right')
    if c['acquire']:
        b.root(ACQUIRE, f'right*{c["acquire"]}')
    if c['pre'] != 3:
        b.menu(TRIGGER, (bench.PRETRIGGER, f'right*{(c["pre"] - 3) % 9}'))
    b.range(c['uv'])
    if c['mode'] == 'normal':
        b.keys('trig')
    b.signal(f'square {c["hz"]} {c["duty"]}')
    b.scope.timebase(c['tb'])
    b.scope.wait(700 + c['tb'] * 30 // MS)
    before = b.counters()
    b.scope.wait(500 + c['tb'] * 40 // MS)
    after = b.counters()
    i = b.info()
    b.note(store=i['rec_store'], period=i['rec_period'], points=i['rec_points'], freq=i['freq_mhz'] / 1000, fps=after['records'] - before['records'])
    b.check(after['records'] > before['records'], f'кадров {after["records"] - before["records"]}')
    b.check(after['lost_records'] == before['lost_records'], 'потерь DMA нет')
    per = 120e6 / hz / i['rec_period']                                # точек на период
    periods = i['rec_points'] / per
    swing = (i['max_uv'] - i['min_uv']) / 1e6
    fine = i['rec_store'] in (0, 1) and per > 4                       # форма в записи настоящая
    if i['rec_store'] != 3 and hz < 1_000_000:                       # быстрее вход уже срезает вершины
        b.check(abs(swing - 3.35) < 0.45 + 2 * i['rec_uv_code'] / 1e6, f'размах {swing:.2f} В')
    if fine and periods > 3:
        b.check(abs(i['freq_mhz'] / 1000 / hz - 1) < 0.0015 + 3 / i['rec_points'], f'{i["freq_mhz"] / 1000:.2f} Гц вместо {hz:.2f}')
        b.check(abs(i['duty_permille'] - c['duty']) < 12 + 1500 / per, f'заполнение {i["duty_permille"] / 10} вместо {c["duty"] / 10}')
    elif i['freq_mhz'] and hz < 3e6 and periods > 3:                 # Peak, HD или частота из быстрого захвата
        b.check(abs(i['freq_mhz'] / 1000 / hz - 1) < 0.02, f'{i["freq_mhz"] / 1000:.2f} Гц вместо {hz:.2f}, грубая')
    i = b.stop()
    if i['memory'] and i['rec_triggered'] and i['rec_store'] in (0, 1) and 120e6 / hz / i['rec_period'] > 4:
        v = b.points()
        b.check(len(v) == i['rec_points'], f'точек {len(v)}')
        middle = (min(v) + max(v)) / 2
        g = grid_error(v, middle)
        if g:
            step = 12.5 / (i['rec_period'] / 0.12)                    # дробный делитель сдвигает фронт на такт 80 МГц
            b.note(jitter=round(g[1], 3), edges=g[2])
            b.check(g[1] < 0.85 + 2 * step, f'фронты по сетке, худший сдвиг {g[1]:.2f} точки из {g[2]} фронтов')
        at = i['rec_trig_q16'] / 65536
        near = min((abs(n - at) for n in range(max(1, int(at) - 4), min(len(v), int(at) + 6)) if v[n - 1] < middle <= v[n]), default=99)
        b.check(near < 2, f'триггер на фронте, до него {near:.1f} точки')


def event_cases(r):
    out = []
    for _ in range(5):
        trace = r.choice([0, 0, 1, 2, 3])
        tb = r.choice(TIMEBASES[1:9] if trace == 2 else TIMEBASES[1:15])
        out.append(dict(tb=tb, trace=trace, type=r.choice([0, 0, 1, 2]), pre=r.randrange(1, 10), count=40, seed=r.getrandbits(31) | 1))
    return out


def seen_alone(b, events, start, polls):
    """Какие события не дали записи: по опросам счётчика. Промежутки заведомо длиннее шага опроса."""
    missed, when = [], start
    for n, gap in enumerate(events):
        when += gap / 1e6
        until = when + (events[n + 1] / 1e6 if n + 1 < len(events) else 1.0)
        before = max((k for t, k in polls if t < when - 0.02), default=polls[0][1])
        after = max((k for t, k in polls if t < until - 0.02), default=before)
        if after == before:
            missed.append(n + 1)
    return missed


def stream(b, width, first, last, count, seed, step=0.12):
    """Случайные импульсы: (поймано записей, счётчики, номера пропущенных)."""
    events = gaps(seed, first, last, count)
    before = b.counters()
    polls = [(0.0, before['records'])]
    zero = time.time()
    b.signal(f'random {width} {first} {last} {count} {seed}')
    start = time.time() - zero
    end = sum(events) / 1e6 + 1.0
    if b.sim:                                                          # у симулятора время своё
        b.scope.wait(int(end * 1000))
    while not b.sim and time.time() - zero < end:
        time.sleep(step)
        polls.append((time.time() - zero, b.counters()['records']))
    after = b.counters()
    sent = b.signal('sent')
    if int(sent[0]) != count:
        raise Error(f'генератор выдал {sent[0]} из {count}')
    got = {k: after[k] - before[k] for k in COUNTERS}
    return got, [] if b.sim else seen_alone(b, events, start, polls)


def events(b, c):
    """Одиночные импульсы через случайные 0,45...1,3 с в Normal: каждый обязан дать ровно одну запись."""
    b.ready()
    if c['trace']:
        b.menu(DISPLAY, (bench.TRACE, f'right*{c["trace"]}'))
    changes = [(bench.TYPE, f'right*{c["type"]}')] if c['type'] else []
    if c['pre'] != 3:
        changes.append((bench.PRETRIGGER, f'right*{(c["pre"] - 3) % 9}'))
    if changes:
        b.menu(TRIGGER, *changes)
    b.keys('trig')                                                     # Normal
    b.signal('off')
    b.scope.timebase(c['tb'])
    b.scope.wait(3500)
    i = b.info()
    b.note(watch=i['watch'], period=i['plan_period'])
    b.check(i['watch'] >= 99 or c['tb'] >= 500 * US and i['watch'] >= 95, f'видит {i["watch"]}%')
    width = max(2000, i['plan_period'] * 1000 // 120 * 4)
    slow = c['tb'] * 50 // 1000                                        # на медленных запись сама длинная
    got, missed = stream(b, width, 450_000 + slow, 1_300_000 + slow, c['count'], c['seed'])
    b.note(got=got['records'], missed=missed)
    b.check(got['records'] == c['count'], f'поймано {got["records"]} из {c["count"]}' + (f', нет {missed}' if missed else ''))
    b.check(not got['late_stops'] and not got['lost_records'], f'поздних остановок {got["late_stops"]}, потерь {got["lost_records"]}')


def width_cases(r):
    out = []
    for _ in range(3):
        out.append(dict(n=r.choice([1000, 2000, 5000, 10_000, 20_000, 50_000]), longer=r.random() < 0.5, tb=r.choice(TIMEBASES[1:9]),
                        pre=r.randrange(1, 10), count=30))
    return out


def width(b, c):
    """Триггер по ширине: каждый 40-й импульс другой ширины, поймать надо только его."""
    b.ready()
    widths = [200, 500, 1000, 2000, 5000, 10_000, 20_000, 50_000, 100_000]
    move = widths.index(c['n']) - 5                                    # после сброса 10 мкс
    changes = [(bench.TYPE, 'right*3')]
    if c['longer']:
        changes.append((bench.CONDITION, 'right'))
    if move:
        changes.append((bench.WIDTH, f'{"right" if move > 0 else "left"}*{abs(move)}'))
    if c['pre'] != 3:
        changes.append((bench.PRETRIGGER, f'right*{(c["pre"] - 3) % 9}'))
    b.menu(TRIGGER, *changes)
    b.keys('trig')
    b.signal('off')
    b.scope.timebase(c['tb'])
    b.scope.wait(3000)
    usual, odd = (c['n'] * 7 // 10, c['n'] * 14 // 10) if c['longer'] else (c['n'] * 14 // 10, c['n'] * 7 // 10)
    usual, odd = usual // 100 * 100, odd // 100 * 100
    before = b.counters()
    b.signal(f'pulses {usual} 12000 {40 * c["count"]} {odd} 40')
    b.scope.wait(12 * 40 * c['count'] + 600)
    after = b.counters()
    if (sent := b.signal('sent')[0]) != str(40 * c['count']):
        raise Error(f'генератор выдал {sent}')
    got = after['records'] - before['records']
    b.note(got=got)
    b.check(got == c['count'], f'{"длиннее" if c["longer"] else "короче"} {c["n"]} нс: поймано {got} из {c["count"]}')


def dead_cases(r):
    out = [dict(tb=tb, trace=0, pairs=[r.randrange(8, 400) for _ in range(12)]) for tb in r.sample([1 * US, 10 * US, 20 * US, 100 * US], 2)]
    return out + [dict(tb=r.choice([10 * US, 20 * US, 50 * US]), trace=r.choice([0, 2]), seed=r.getrandbits(31) | 1, first=f, last=l, count=n)
                  for f, l, n in ((5_000, 30_000, 300), (30_000, 90_000, 120), (100_000, 300_000, 40))]


def dead(b, c):
    """Мёртвое время: пары после тишины и случайный поток. Пропуски здесь законны, поэтому копим цифры; срывов быть не должно."""
    b.ready()
    if c['trace']:
        b.menu(DISPLAY, (bench.TRACE, f'right*{c["trace"]}'))
    b.keys('trig')
    b.signal('off')
    b.scope.timebase(c['tb'])
    b.scope.wait(2500)
    start = b.counters()
    if 'pairs' in c:
        pairs = []
        for ms in c['pairs']:
            was = b.counters()['records']
            b.signal(f'pulses 2000 {ms * 1000} 2 0 0')
            b.scope.wait(2 * ms + 1400)
            pairs.append((ms, b.counters()['records'] - was))
        b.note(pairs=pairs)
        none = [ms for ms, n in pairs if not n]
        b.check(not none, 'первое событие поймано всегда' if not none else f'не поймано ни одного при {none} мс')
        far = [ms for ms, n in pairs if n < 2 and (60 < ms < 245 or ms > 330)]
        b.check(len(far) <= 1, f'второе событие вне известных окон потеряно при {far} мс' if far else 'второе ловится')
        b.scope.wait(100)
    else:
        got, _ = stream(b, 2000, c['first'], c['last'], c['count'], c['seed'])
        b.note(share=round(got['records'] / c['count'], 3))
        b.check(got['records'] > 0, f'{c["first"] // 1000}...{c["last"] // 1000} мс: {got["records"]} из {c["count"]}')
    end = b.counters()
    torn = {k: end[k] - start[k] for k in COUNTERS[2:]}
    b.check(not any(torn.values()), f'срывов {torn}')


def speed_cases(r):
    return [dict(signal=s, tb=tb, trace=t) for s in ('sine 1000 900 0', 'square 500000 500')
            for tb, t in ((1 * US, 0), (20 * US, 0), (200 * US, 0), (1 * MS, 0), (20 * US, 1), (20 * US, 2), (20 * US, 3))]


def speed(b, c):
    """Кадров в секунду: сравнить круги между собой и с прошлыми прошивками."""
    b.ready()
    if c['trace']:
        b.menu(DISPLAY, (bench.TRACE, f'right*{c["trace"]}'))
    b.keys('trig')
    b.signal(c['signal'])
    b.scope.timebase(c['tb'])
    b.scope.wait(1800)
    before = b.counters()
    b.scope.wait(2000)
    after = b.counters()
    fps = (after['records'] - before['records']) / 2
    b.note(fps=fps)
    b.check(fps >= 5, f'{fps:.0f} кадров/с')
    b.check(after['late_stops'] - before['late_stops'] <= 1 and after['lost_records'] == before['lost_records'],
            f'поздних остановок {after["late_stops"] - before["late_stops"]}, потерь {after["lost_records"] - before["lost_records"]}')


def files_cases(r):
    return [dict(tb=r.choice([10 * US, 100 * US, 1 * MS]), silence=s, seed=r.getrandbits(31) | 1) for s in (False, True)]


def files(b, c):
    """Запись, сохранённая на приборе, байт в байт та же, что в памяти. Во втором случае перед STOP тишина и событие в Normal."""
    if b.scope.files():
        b.note(skipped='на приборе есть чужие файлы')
        b.check(True, 'пропущено: на приборе есть файлы')
        return
    b.ready()
    b.scope.timebase(c['tb'])
    if c['silence']:
        b.keys('trig')
        b.signal('off')
        b.scope.wait(3000)
        b.signal('pulses 5000 100000 1 0 0')
        b.scope.wait(1200)
        b.signal('pulses 5000 100000 1 0 0')                           # цифры на экране уже есть: это и есть случай со STOP
        b.scope.wait(700)
    else:
        b.scope.wait(800)
    i = b.stop()
    b.check(i['memory'], 'запись в памяти')
    lo = b.points()
    b.scope.key('probe', long=True)                                    # вопрос «что сохранить»
    b.scope.wait(300)
    b.keys('down ok')                                                  # Raw
    for _ in range(20):
        b.scope.wait(300)
        found = b.scope.files()
        if found:
            break
    b.check(len(found) == 1 and found[0][1] == 'gz', f'файлы: {found}')
    if len(found) != 1:
        return
    number, ext, size = found[0]
    data = b.scope.fetch(number, ext)
    path = os.path.join(b.out, 'saved.gz')
    with open(path, 'wb') as f:
        f.write(data)
    raw = dso.Raw(path)                                                # заодно контрольная сумма gzip
    scale = 1 if raw.store == 3 else 16
    want = [v / scale if scale == 16 else v / 16 for v in lo]
    bad = sum(abs(p - q) > 0.51 for p, q in zip(raw.lo, want))
    b.check(len(raw.lo) == len(lo) and not bad, f'точек {len(raw.lo)} и {len(lo)}, разных {bad}, файл {size} байт')
    # Удаляем только свой: файл один, и его номер мы видели.
    b.close_menu()
    b.keys('menu down*4 ok')                                           # Files
    b.scope.wait(300)
    b.keys('ok down ok')                                               # файл, Delete, вопрос
    b.check(b.scope.files() == found, 'первое OK только спрашивает')
    b.keys('ok')
    b.scope.wait(1200)
    b.check(not b.scope.files(), 'файл удалён')
    b.close_menu()


def auto_cases(r):
    out = []
    for _ in range(6):
        hz = int(10 ** r.uniform(1.1, 6.3))
        out.append(dict(signal=f'square {hz} {500 if hz > 100_000 else r.choice([200, 500, 700])}', hz=hz))
    out.append(dict(signal=f'sine {(hz := r.randrange(200, 5000))} {r.randrange(300, 1000)} 0', hz=hz))
    return out


def autoset(b, c):
    """Кнопка AUTO на случайном сигнале: частота верна и на экране 2...5 периодов."""
    b.signal(c['signal'])
    b.scope.wait(200)
    b.keys('auto')
    b.wait_for(lambda i: i['state'] != 'SET', 9000, 'конец автонастройки')
    b.scope.wait(900)
    i = b.info()
    square = c['signal'].startswith('square')
    hz = real_hz(c['hz'])[0] if square else c['hz']
    shown = i['tb_ns'] * 10 * hz / 1e9
    b.note(freq=i['freq_mhz'] / 1000, shown=round(shown, 2), uv=i['uv_div'])
    b.check(abs(i['freq_mhz'] / 1000 / hz - 1) < (0.004 if square else 0.015), f'{i["freq_mhz"] / 1000:.1f} Гц вместо {hz:.1f}')
    b.check(1.95 <= shown <= 5.1, f'периодов {shown:.1f}')


def level_cases(r):
    return [dict(levels=sorted(r.sample(range(100, 1000, 50), 4)))]


def levels(b, c):
    """Постоянное напряжение на разных пределах: одно и то же на каждом и растёт ровно с кодом ЦАП."""
    b.scope.timebase(1 * MS)
    table = {}
    for uv in (1_000_000, 2_000_000, 5_000_000):
        b.range(uv)
        for permille in c['levels']:
            b.signal(f'dc {permille}')
            b.scope.wait(450)
            i = b.info()
            table[f'{uv // 1_000_000}:{permille}'] = (i['max_uv'] + i['min_uv']) / 2e6
    b.note(volts={k: round(v, 3) for k, v in table.items()})
    for permille in c['levels']:
        v = [table[f'{u}:{permille}'] for u in (1, 2, 5)]
        b.check(max(v) - min(v) < 0.12 + 0.07 * max(v), f'{permille}: ' + ' / '.join(f'{x:.2f}' for x in v) + ' В')
    b.range(1_000_000)
    v = [table[f'1:{p}'] for p in c['levels']]
    b.check(all(q > p for p, q in zip(v, v[1:])), 'растёт вместе с уровнем')
    b.signal('square 1000 500')
    b.keys('acdc')                                                     # AC: постоянная часть уходит
    b.scope.wait(12_000)                                               # входной конденсатор заряжается около 10 с
    i = b.info()
    b.check(abs(i['max_uv'] + i['min_uv']) / 2e6 < 0.35, f'AC: середина {(i["max_uv"] + i["min_uv"]) / 2e6:.2f} В')


def boot_cases(r):
    return [dict(tb=r.choice(TIMEBASES[2:14]), normal=r.random() < 0.5) for _ in range(2)]


def boot(b, c):
    """Перезапуск: проверки при включении выбирают то же самое, настройки и калибровка на месте."""
    if b.sim:
        b.check(True, 'в симуляторе перезапуска нет')
        return
    cal = {k: v for k, v in b.info().items() if k.startswith('cal_')}
    b.signal('square 1000 500')
    b.scope.timebase(c['tb'])
    if c['normal']:
        b.keys('trig')
    b.scope.wait(3500)                                                 # настройки пишутся через 2 с
    was = b.info()
    b.scope.ocd.run('reset run')
    time.sleep(1)
    b.scope = dso.Scope(b.scope.ocd)
    b.scope.wait(1000)
    i, board = b.info(), b.scope.info(True)
    b.note(**{k: board.get(k) for k in ('find_x10', 'pack_x10', 'live_period', 'dma_period', 'phase15_now', 'draw_safe', 'cpu20_x100', 'stack_free')})
    b.check(board['live_period'] == 8 and board['dma_period'] == 8 and board['cpu20'] == 1 and board['clock_ok'] == 1,
            f'частота: live {board["live_period"]}, dma {board["dma_period"]}, cpu20 {board["cpu20"]}, просмотр {board["find_x10"] / 10}')
    b.check(board['calibration'] == 1 and all(i[k] == v for k, v in cal.items()), 'калибровка на месте')
    b.check((i['tb_ns'], i['mode'], i['uv_div']) == (was['tb_ns'], was['mode'], was['uv_div']),
            f'настройки: {i["tb_ns"]} нс, {i["mode"]}')
    b.find_counters()


def fuzz_cases(r):
    return [dict(seed=r.getrandbits(31), keys=70, signal=s) for s in
            r.sample(['square 1000 500', 'square 500000 500', 'pulses 2000 7000 0 500 9', 'sine 1000 800 100', 'wave burst 100 100 900', 'off'], 2)]


def fuzz(b, c):
    """Случайные нажатия и настройки Trigger, Display и Acquire. После них прибор жив, отвечает и меряет верно.
    Кнопки Menu и долгих нажатий здесь нет: за ними калибровка, самопроверка и удаление файлов."""
    r = random.Random(c['seed'])
    b.signal(c['signal'])
    done = []
    for n in range(c['keys']):
        if n % 12 == 11:
            page, rows = r.choice([(TRIGGER, 7), (DISPLAY, 7)])
            row = r.randrange(rows)
            b.menu(page, (row, f'right*{r.randrange(1, 5)}'))
            done.append(f'{page}.{row}')
        elif n % 17 == 16:
            b.root(r.choice([ACQUIRE, FAST20]), 'right')
            done.append('acquire')
        else:
            key = r.choice(['acdc', 'up', 'run', 'left', 'ok', 'right', 'left', 'right', 'probe', 'down', 'trig', 'half', 'auto'])
            b.keys(key)
            done.append(key)
        if r.random() < 0.15:
            b.scope.wait(r.randrange(50, 900))
    b.note(keys=' '.join(done))
    i = b.info()                                                       # ответил, значит, главный цикл идёт
    b.check(True, f'жив после {c["keys"]} действий, {i["state"]}')
    b.screen('fuzz')
    if not b.info()['running']:
        b.keys('run')
    b.reset()
    bench.link(b)


def peak_cases(r):
    return [dict(width=r.choice([500, 700, 1000, 2000]), tb=r.choice([2 * MS, 5 * MS, 10 * MS, 20 * MS]), period=r.randrange(1500, 9000))]


def peaks(b, c):
    """Короткие импульсы на медленной развёртке в Peak: вершина видна в каждом кадре."""
    b.ready()
    b.signal(f'pulses {c["width"]} {c["period"]} 0 0 0')
    b.scope.timebase(c['tb'])
    b.root(ACQUIRE, 'right*2')
    b.scope.wait(1200)
    low = []
    for _ in range(8):
        b.scope.wait(max(150, c['tb'] * 20 // MS))
        i = b.info()
        low.append(i['max_uv'] / 1e6)
    b.note(tops=low)
    b.check(i['rec_store'] == 2, f'режим записи {i["rec_store"]}')
    b.check(min(low) > 2.2, f'{c["width"]} нс: вершина от {min(low):.2f} В')


def roll_cases(r):
    return [dict(tb=r.choice([100 * MS, 200 * MS, 500 * MS]), seconds=60)]


def roll(b, c):
    """Лента целую минуту идёт без разрывов."""
    b.signal('sine 1000 900 0')
    b.scope.timebase(c['tb'])
    b.scope.wait(1500)
    before = b.counters()
    b.scope.wait(c['seconds'] * 1000)
    after, i = b.counters(), b.info()
    b.check(i['state'] == 'ROLL', i['state'])
    b.check(after['scan_gaps'] == before['scan_gaps'] and after['lost_records'] == before['lost_records'],
            f'разрывов {after["scan_gaps"] - before["scan_gaps"]} за {c["seconds"]} с')


def vigil_cases(r):
    return [dict(tb=r.choice([1 * US, 10 * US, 50 * US, 200 * US]), trace=r.choice([0, 2]), seed=r.getrandbits(31) | 1, count=16)]


def vigil(b, c):
    """Долгое ожидание: события раз в 5...30 секунд, около пяти минут. Раз в пять минут прибор меряет батарею и вправе одно пропустить."""
    if c['trace'] == 2 and c['tb'] > 50 * US:
        c['trace'] = 0
    b.ready()
    if c['trace']:
        b.menu(DISPLAY, (bench.TRACE, f'right*{c["trace"]}'))
    b.keys('trig')
    b.signal('off')
    b.scope.timebase(c['tb'])
    b.scope.wait(3000)
    got, missed = stream(b, 2000, 5_000_000, 30_000_000, c['count'], c['seed'], 1.0)
    b.note(got=got['records'], missed=missed)
    b.check(c['count'] - 1 <= got['records'] <= c['count'], f'поймано {got["records"]} из {c["count"]}' + (f', нет {missed}' if missed else ''))
    b.check(b.info()['watch'] == 100, f'видит {b.info()["watch"]}%')


def set_cases(r):
    return [dict(name=n.__name__) for n in bench.CHECKS[1:]]


def bench_set(b, c):
    """Весь набор bench.py: сколько раз из скольких проходит каждая проверка."""
    b.name = c['name']
    {n.__name__: n for n in bench.CHECKS}[c['name']](b)


STAGES = {'bench': (set_cases, bench_set), 'meter': (meter_cases, meter), 'events': (event_cases, events), 'width': (width_cases, width),
          'dead': (dead_cases, dead), 'speed': (speed_cases, speed), 'files': (files_cases, files), 'autoset': (auto_cases, autoset),
          'levels': (level_cases, levels), 'boot': (boot_cases, boot), 'fuzz': (fuzz_cases, fuzz), 'peaks': (peak_cases, peaks),
          'roll': (roll_cases, roll), 'vigil': (vigil_cases, vigil)}


# --- ведение

class Runner:
    def __init__(self, a):
        self.a, self.b, self.gen, self.ocd = a, None, None, None
        self.log = open(os.path.join(a.out, 'log.jsonl'), 'a', encoding='utf-8')
        self.start = time.time()
        self.broken = collections.Counter()                          # ошибок скрипта по этапам

    def write(self, **row):
        row['t'] = round(time.time(), 1)
        self.log.write(json.dumps(row, ensure_ascii=False) + '\n')
        self.log.flush()

    def say(self, text):
        print(f'{(time.time() - self.start) / 60:6.1f} мин  {text}', flush=True)

    def connect(self):
        if self.a.sim:
            port = 21000 + os.getpid() % 20000
            self.proc = subprocess.Popen([bench.SIM, '--signal', 'dc', '--remote', str(port), '--shot', os.path.join(self.a.out, 'sim-end.png')])
            self.ocd = dso.OpenOcd(port, False, 0, False)
            self.gen = bench.SimGenerator(self.ocd)
        else:
            if not self.gen:
                self.gen = bench.SerialGenerator(self.a.gen)
                if self.gen.version < 4:
                    raise Error(f'нужна четвёртая версия генератора: pio run -d tools/generator -t upload --upload-port {self.a.gen}')
            self.ocd = dso.OpenOcd(6666, True, self.a.speed, False, self.a.esp32)
        self.b = Soak(self.ocd, self.gen, self.a.out, self.a.sim)

    def drop(self):
        if self.ocd:
            with contextlib.suppress(Exception):
                self.ocd.close()
        if self.gen and not self.a.sim:
            with contextlib.suppress(Exception):
                self.gen.close()
        self.ocd = self.b = self.gen = None

    def reconnect(self, why):
        """Связь пропала. Отладчик мог потерять питание или сеть: ждём до 15 минут."""
        self.say(f'связь пропала: {why}')
        self.write(kind='link', why=str(why))
        for n in range(45):
            self.drop()
            time.sleep(5 if n < 6 else 20)
            try:
                self.connect()
                self.b.reset()
                self.b.find_counters()
                self.say('связь вернулась')
                self.write(kind='link', why='вернулась')
                return
            except (Error, OSError) as e:
                last = e
                if self.dead():
                    self.revive()
        raise Gone(f'связь не вернулась: {last}')

    def dead(self):
        """Отладчик отвечает, а часы прибора стоят."""
        try:
            box = dso.find_box(self.ocd)
            first = self.ocd.read(box + dso.OFFSET['ticks'], 1)[0]
            time.sleep(1)
            return self.ocd.read(box + dso.OFFSET['ticks'], 1)[0] == first
        except (Error, OSError, AttributeError, TypeError):
            return False

    def revive(self):
        """Прибор упал или завис: записать, где, и перезапустить. Прошивку это не трогает."""
        text = io.StringIO()
        with contextlib.redirect_stdout(text), contextlib.suppress(Exception):
            dso.crash(self.ocd)
        self.say('ПРИБОР ВСТАЛ:\n' + text.getvalue())
        self.write(kind='crash', text=text.getvalue())
        with contextlib.suppress(Error, OSError):
            self.ocd.run('reset run')
            time.sleep(3)

    def once(self, check, case):
        """(упавшие пояснения, все пояснения, цифры). Сбой связи поднимается как OSError или Error с «отладчик»."""
        b = self.b
        b.notes, b.bad, b.data, b.name = [], [], {}, check.__name__
        try:
            b.reset()
            first = b.counters()
            check(b, case)
            last = b.counters()
            if last['records'] >= first['records']:                    # не после перезапуска
                b.data['torn'] = [last[k] - first[k] for k in COUNTERS]
        except Error as e:
            text = str(e)
            if text.startswith('отладчик') or 'часы прибора стоят' in text or 'не ответил' in text:
                raise
            b.bad.append(text)
            b.notes.append(text)
        return list(b.bad), list(b.notes), dict(b.data)

    def case(self, stage, check, case, turn):
        for attempt in range(2):
            for link in range(3):
                try:
                    began = time.time()
                    bad, notes, data = self.once(check, dict(case))
                    break
                except (Error, OSError) as e:
                    if self.dead():
                        self.revive()
                    self.reconnect(e)
                except Gone:
                    raise
                except Exception:                                      # ошибка в самом скрипте: прибор ни при чём, остальное проверяем дальше
                    self.broken[stage] += 1
                    text = traceback.format_exc()
                    self.say(f'ОШИБКА СКРИПТА {stage} {json.dumps(case, ensure_ascii=False)}\n{text}')
                    self.write(kind='script', stage=stage, turn=turn, case=case, text=text)
                    return
            else:
                self.write(kind='skip', stage=stage, case=case)
                return
            self.write(kind='case', stage=stage, turn=turn, attempt=attempt, case=case, bad=bad, notes=notes, data=data, took=round(time.time() - began, 1))
            if not bad:
                if attempt:
                    self.say(f'     {stage}: при повторе прошло')
                return
            self.say(f'FAIL {stage} {json.dumps(case, ensure_ascii=False)}\n              НЕ ТАК: {"; ".join(bad)}')
            with contextlib.suppress(Error, OSError):
                shot = f'fail-{turn}-{stage}-{int(time.time() - self.start)}'
                b = self.b
                info = b.info()
                b.scope.shot(os.path.join(self.a.out, shot + '.png'))
                self.write(kind='state', shot=shot, info=info)

    def health(self, turn):
        try:
            board, i = self.b.scope.info(True), self.b.info()
            row = {k: board.get(k) for k in ('stack_free', 'live_period', 'find_x10')}
            row |= {k: i[k] for k in ('battery', 'battery_code', 'charging', *COUNTERS)}
            self.write(kind='health', turn=turn, retries=self.ocd.retries, **row)
            self.say(f'круг {turn} окончен: стек {row["stack_free"]}, батарея {row["battery"]} ({row["battery_code"]}), '
                     f'повторов чтения {self.ocd.retries}, записей {row["records"]}')
        except (Error, OSError) as e:
            self.reconnect(e)

    def run(self):
        a = self.a
        self.connect()
        self.b.name = 'link'
        self.b.reset()
        bench.link(self.b)
        if self.b.bad:
            raise Error('щуп: ' + '; '.join(self.b.bad))
        self.b.find_counters()
        self.say(f'связь есть, {"; ".join(self.b.notes)}; счётчики {"из памяти" if self.b.at else "через info"}')
        self.write(kind='start', seed=a.seed, minutes=a.minutes, sim=a.sim, counters=bool(self.b.at))
        turn = a.part - 1
        order = a.only or list(STAGES)
        while time.time() - self.start < a.minutes * 60:
            turn += 1
            for stage in order:
                cases, check = STAGES[stage]
                r = random.Random(f'{a.seed}-{turn}-{stage}')
                began = time.time()
                for case in cases(r):
                    if time.time() - self.start > a.minutes * 60 or self.broken[stage] >= 3:
                        break
                    self.case(stage, check, case, turn)
                self.say(f'круг {turn}, {stage}: {time.time() - began:.0f} с')
            self.health(turn)
            if a.turns and turn - a.part + 1 >= a.turns:
                break
        with contextlib.suppress(Error, OSError):
            self.b.signal('off')
            self.b.reset()


def report(folder):
    rows = []
    with open(os.path.join(folder, 'log.jsonl'), encoding='utf-8') as f:
        for line in f:
            with contextlib.suppress(json.JSONDecodeError):             # последняя строка могла оборваться
                rows.append(json.loads(line))
    zero = min((r['t'] for r in rows), default=0)
    for r in rows:
        r['t'] -= zero
    cases = [r for r in rows if r['kind'] == 'case']
    print(f'Случаев {sum(not r["attempt"] for r in cases)}, время {max(r["t"] for r in rows) / 60:.0f} мин, обрывов связи '
          f'{sum(r["kind"] == "link" and r["why"] != "вернулась" for r in rows)}, падений прибора {sum(r["kind"] == "crash" for r in rows)}, '
          f'пропущено {sum(r["kind"] == "skip" for r in rows)}, ошибок скрипта {sum(r["kind"] == "script" for r in rows)}\n')
    print('Этап            случаев  упало  из них и при повторе')
    groups = collections.defaultdict(list)
    for r in cases:
        groups[r['stage'] if r['stage'] != 'bench' else 'bench ' + r['case']['name']].append(r)
    for name, g in groups.items():
        first, again = [r for r in g if not r['attempt']], [r for r in g if r['attempt']]
        print(f'{name:16} {len(first):6} {sum(bool(r["bad"]) for r in first):6} {sum(bool(r["bad"]) for r in again):6}')
    print('\nУпавшие:')
    for r in cases:
        if r['bad']:
            print(f'  {r["t"] / 60:5.1f} мин круг {r["turn"]} {r["stage"]}{" повтор" if r["attempt"] else ""} {json.dumps(r["case"], ensure_ascii=False)}: {"; ".join(r["bad"])}')
    pairs = collections.defaultdict(lambda: [0, 0])
    edges = (0, 20, 35, 60, 100, 245, 330, 400)
    streams = collections.defaultdict(list)
    fps = collections.defaultdict(list)
    boots, jitter = [], []
    for r in cases:
        d = r['data']
        for ms, n in d.get('pairs', []):
            low = max(e for e in edges if e <= ms)
            pairs[low][0] += n >= 2
            pairs[low][1] += 1
        if 'share' in d:
            streams[f'{r["case"]["first"] // 1000}...{r["case"]["last"] // 1000} мс, {TRACES[r["case"]["trace"]]}'].append(d['share'])
        if 'fps' in d and r['stage'] == 'speed':
            fps[f'{r["case"]["signal"]}, {r["case"]["tb"] / US:g} мкс, {TRACES[r["case"]["trace"]]}'].append(d['fps'])
        if 'find_x10' in d:
            boots.append((d['find_x10'], d['live_period'], d['phase15_now'], d['pack_x10']))
        if 'jitter' in d:
            jitter.append(d['jitter'])
    print('\nВторое событие после тишины, мс после первого: поймано')
    for low in sorted(pairs):
        print(f'  от {low:3}: {pairs[low][0]} из {pairs[low][1]}')
    print('\nСлучайный поток, доля пойманных:')
    for k, v in sorted(streams.items()):
        print(f'  {k}: {min(v):.0%}...{max(v):.0%}, кругов {len(v)}')
    print('\nКадров в секунду:')
    for k, v in fps.items():
        print(f'  {k}: {min(v):.0f}...{max(v):.0f}')
    if boots:
        print('\nПерезапусков', len(boots), '(просмотр ×10, период, момент чтения, упаковка ×10):', dict(collections.Counter(boots)))
    if jitter:
        print(f'\nФронты всей записи против ровной сетки: записей {len(jitter)}, худший сдвиг {max(jitter):.2f} точки, обычно {statistics.median(jitter):.2f}')
    late = collections.Counter()
    for r in cases:
        late[r['stage'] if r['stage'] != 'bench' else 'bench ' + r['case']['name']] += r['data'].get('torn', [0] * 4)[2]
    print('\nПоздние остановки по этапам, вместе с переключениями настроек:', dict(late.most_common(12)))
    for r in rows:
        if r['kind'] == 'health':
            print(f'круг {r["turn"]}: стек {r["stack_free"]}, батарея {r["battery"]} ({r["battery_code"]}), зарядка {r["charging"]}, поздних остановок '
                  f'{r["late_stops"]}, потерь {r["lost_records"]}, повторов чтения {r["retries"]}')
        elif r['kind'] == 'crash':
            print('ПАДЕНИЕ', r['text'])


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--gen', metavar='ПОРТ', help='порт DevKit, например COM7')
    p.add_argument('--esp32', metavar='АДРЕС', help='отладчик ESP32, обычно dap.local; без него ST-Link')
    p.add_argument('--sim', action='store_true', help='на симуляторе: pio run -e sim')
    p.add_argument('--minutes', type=float, default=120)
    p.add_argument('--turns', type=int, help='не больше стольких кругов')
    p.add_argument('--part', type=int, default=1, help='номер первого круга, когда круги запускают порознь')
    p.add_argument('--only', nargs='+', choices=STAGES, metavar='ЭТАП', help=', '.join(STAGES))
    p.add_argument('--seed', type=int, default=1, help='начало случайных чисел, пишется в log.jsonl')
    p.add_argument('--speed', type=int, default=1000, help='частота SWD, кГц')
    p.add_argument('--out', default=os.path.join(ROOT, '.pio', 'soak'), help='куда писать log.jsonl и снимки')
    p.add_argument('--report', metavar='ПАПКА', help='только сводка записанного')
    a = p.parse_args()
    if a.report:
        report(a.report)
        return
    if not a.sim and not a.gen:
        p.error('не указан порт генератора: --gen COM7')
    os.makedirs(a.out, exist_ok=True)
    run = Runner(a)
    failed = None
    try:
        run.run()
    except (Error, OSError, Gone) as e:
        failed = e
        run.write(kind='stop', why=str(e))
    finally:
        run.drop()
        run.log.close()
    report(a.out)
    if failed:
        sys.exit(f'Ошибка: {failed}')


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    sys.stderr.reconfigure(encoding='utf-8', errors='replace')
    main()
