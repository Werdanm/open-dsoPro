#!/usr/bin/env python3
"""Проверяет tools/demo.py без платы: каждую сцену и каждый параметр, сигнал сверяет с тем, что измерил прибор в симуляторе.

  python tools/check_demo.py              нужен pio run -s -e sim
  python tools/check_demo.py --shots      вместо этого снимки сцен с настройками из описаний, в .pio/demo
"""
import argparse, os, re, subprocess, sys
from concurrent.futures import ThreadPoolExecutor

import bench
import demo
import scope as dso
from bench import ACQUIRE, DISPLAY, FAST20, HOLDOFF, MS, NOISE, PERSIST, REFERENCE, TRACE, TRIGGER, TYPE, US
from shots import level_to

CURVE = 0
bad = []


def check(good, text):
    if not good:
        bad.append(text)
        print('FAIL', text, flush=True)


class Fake:
    """Вместо генератора: запоминает команды."""

    def __init__(self):
        self.lines = []

    def ask(self, line):
        self.lines.append(line)
        return 'ok 1000000 500' if line == 'freq' else 'ok'


def cycles(table):
    """Сколько раз кривая проходит середину снизу вверх за один круг таблицы. Полоса в середине не даёт считать дрожь."""
    mid, n, high = (min(table) + max(table)) / 2, 0, None
    for i, v in enumerate(table + table):                            # первый круг только узнаёт, где кривая была
        now = True if v > mid + 8 else False if v < mid - 8 else high
        n += i >= len(table) and high is False and now is True
        high = now
    return n


def sums():
    for name in demo.SHAPES:
        points = demo.sampled(lambda x: demo.shape(name, x), 1024)
        check(max(points) <= 1.05 and min(points) >= -1.05, f'{name} выходит за -1...1')
    for name in demo.CARRIERS:
        points = demo.sampled(lambda x: demo.shape(name, x), 1024)
        check(max(points) > 0.98 and min(points) < -0.98 and abs(sum(points)) < 3, f'{name} не от -1 до 1 вокруг нуля')
    base = {'amp': 3000, 'mid': 1630, 'noise': 0, 'mod': 'синус', 'shape': 'синус'}
    for fc, fm in ((8000, 400), (9600, 150), (20_000, 100), (1000, 5), (20_000, 5000)):
        k, m, rate = demo.grid(fc, fm, 0)
        got = k * rate / 4096, m * rate / 4096
        check(abs(got[0] / fc - 1) < 0.01 and abs(got[1] / fm - 1) < 0.01, f'сетка {fc}/{fm}: вышло {got}')
    for shape in demo.CARRIERS:
        for mod in demo.CARRIERS:
            v = base | {'shape': shape, 'mod': mod, 'fc': 9600, 'fm': 150, 'dev': 1900}
            out = demo.fm(v)
            k = demo.grid(9600, 150, 11_500)[0]
            check(cycles(list(out.table)) == k, f'ЧМ {shape}/{mod}: {cycles(list(out.table))} периодов вместо {k}')
    quiet = demo.am(base | {'fc': 8000, 'fm': 400, 'depth': 1000}).table
    check(max(quiet) - min(quiet) > 235, 'АМ 100%: размах мал')
    for args in ({'fc': 20_000, 'fm': 5}, {'fc': 100, 'fm': 100}):
        try:
            demo.am(base | {'depth': 500} | args)
            check(False, f'АМ {args} должна быть отклонена')
        except demo.Unable:
            pass
    # Те же команды набраны руками в signals.py и там проверены.
    check(demo.uart({'text': 'OK', 'baud': 115_200}).command ==
          'train 1x2000000/8700 1x34700/17400 1x8700/8700 1x8700/8700 1x17400/8700 1x8700/17400 1x8700/8700', 'UART OK')


def keys():
    fake = Fake()
    pl = demo.Player(fake)
    typed = ''
    for k in ('down', 'right', 'd', 'a', 'left', 'r', 'next', 'back', 'back', '1', '2', 'enter'):
        typed = demo.pressed(pl, k, typed)
    check(pl.n == 11 and typed == '', 'переход по номеру')
    demo.pressed(pl, 'up', '')
    demo.pressed(pl, 'right', '')
    check('3,3 В' in pl.error, 'у меандра размах не меняется, и сказано почему')
    check(demo.pressed(pl, 'q', '') is None, 'выход')
    pl.open(7)
    check(fake.lines[-1] == 'off', 'одиночный импульс вышел без Enter')
    pl.turn(True, False)
    check(fake.lines[-1] == 'off', 'одиночный импульс вышел при смене ширины')
    demo.pressed(pl, 'enter', '')
    check(fake.lines[-1].startswith('pulses'), 'Enter не выдал импульс')
    for n in range(len(demo.SCENES)):
        pl.open(n)
        for width in (60, 110):
            lines = [re.sub(r'\x1b\[[\d;]*m', '', s) for s in demo.screen(pl, width=width).split('\n')]
            check(max(map(len, lines)) <= max(width, 95), f'сцена {n + 1}: строка длиннее окна')
            check(width < 110 or len(lines) <= 34, f'сцена {n + 1}: {len(lines)} строк, на экран не войдёт')


def simulated(n, out, work):
    """work(b) в своём симуляторе."""
    port = 42000 + os.getpid() % 18000 + n                            # не те же порты, что у bench.py: в run_tests.sh они идут вместе
    sim = subprocess.Popen([bench.SIM, '--signal', 'dc', '--remote', str(port), '--shot', os.path.join(out, f'end-{n}.png')],
                           stdout=subprocess.DEVNULL)
    ocd = None
    try:
        ocd = dso.OpenOcd(port, False, 0, False)
        b = bench.Bench(ocd, bench.SimGenerator(ocd), out, 0, False)
        b.reset()
        work(b)
    except (dso.Error, demo.Unable, OSError) as e:
        check(False, f'{getattr(work, "__name__", work)}: {e}')
    finally:
        if ocd:
            ocd.close()
        try:
            sim.wait(5)
        except subprocess.TimeoutExpired:
            sim.kill()


def every_param(kinds):
    """Каждый параметр до упора в обе стороны: генератор обязан принять всё, что demo.py решил послать."""
    def work(b):
        for kind in kinds:
            pl = demo.Player(b.gen)
            pl.open(next(i for i, s in enumerate(demo.SCENES) if s.kind == kind))
            for i, p in enumerate(pl.params):
                for up in (True, False):
                    pl.reset()
                    pl.at = i
                    for _ in range(len(p.options) or 60):
                        pl.turn(up, False)
                        if pl.error:
                            break
                    pl.turn(up, True)
                    check(p.low <= pl.values.get(p.key, p.start) <= p.high if not p.options and p.high else True, f'{kind}: {p.label} за границей')
    work.__name__ = 'параметры ' + ' '.join(kinds)
    return work


def measured(b):
    """Частоту и размах из demo.py прибор должен показать такими же. Допуск из-за шума, заложенного в симулятор:
    на 1 В/дел он прибавляет к размаху около 0,15 В, а частота пологого сигнала гуляет, поэтому медиана трёх."""
    pl = demo.Player(b.gen)
    for shape in demo.CARRIERS:
        for hz, amp in ((200, 3000), (1000, 2000), (7000, 3000), (20_000, 2000)):
            pl.values |= {'shape': shape, 'hz': hz, 'amp': amp}
            pl.play()
            b.scope.timebase(next(t for t in (1 * MS, 200 * US, 50 * US, 20 * US) if t * hz <= 0.41e9))
            b.level()
            b.scope.wait(700)
            seen = []
            for _ in range(3):
                seen.append(b.info())
                b.scope.wait(300)
            got = sorted(i['freq_mhz'] / 1000 for i in seen)[1]
            vpp = sorted((i['max_uv'] - i['min_uv']) / 1000 for i in seen)[1]
            check(abs(got / hz - 1) < 0.02, f'{shape} {hz} Гц: прибор показал {got}')
            check(abs(vpp - amp) < 250, f'{shape} {hz} Гц {amp} мВ: прибор показал {vpp:.0f}')


# Настройки из описаний сцен, чтобы посмотреть глазами, что обещанное видно.
def scene_shots(n):
    def work(b):
        pl = demo.Player(b.gen)
        pl.open(n - 1)

        def look(tag, ms=1500):
            b.scope.wait(ms)
            b.scope.shot(os.path.join(b.out, f'{n:02}-{tag}.png'))

        def set_(key, value):
            pl.values |= {key: value}
            pl.play()
        if n == 1:
            b.keys('auto')
            look('auto', 3000)
        elif n == 2:
            b.scope.timebase(2 * MS)
            b.keys('acdc')
            b.scope.wait(10_000)
            b.menu(TRIGGER, (HOLDOFF, 'right*6'))                    # 5 мс
            level_to(b, 1_250_000)
            for i in range(5):
                look(f'normal{i}', 333)
            b.menu(DISPLAY, (TRACE, 'right'))
            look('phosphor', 2500)
            set_('shape', 'меандр')
            look('carrier-square', 2500)
            set_('mod', 'меандр')
            look('mod-square', 2500)
            pl.reset()
            b.scope.timebase(50 * US)
            look('zoom', 2500)
        elif n == 3:
            b.scope.timebase(20 * US)
            b.level()
            b.menu(TRIGGER, (NOISE, 'right'))
            b.menu(DISPLAY, (TRACE, 'right*2'))
            look('fan', 8000)
            set_('mod', 'меандр')
            look('mod-square', 12_000)
        elif n == 4:
            b.scope.timebase(200 * US)
            b.level()
            b.menu(TRIGGER, (NOISE, 'right'))
            look('normal')
            b.menu(DISPLAY, (TRACE, 'right*5'))
            look('average', 8000)
        elif n == 5:
            b.scope.timebase(200 * US)
            b.level()
            look('rise')
            b.menu(TRIGGER, (TYPE, 'right'))
            look('fall')
            b.menu(TRIGGER, (TYPE, 'right'))
            for i in range(3):
                look(f'both{i}', 333)
        elif n == 6:
            b.scope.timebase(10 * US)
            b.level()
            b.keys('trig')
            look('rise')
            b.menu(TRIGGER, (TYPE, 'right*3'))
            look('caught')
            b.menu(TRIGGER, (TYPE, 'left*3'))
            b.menu(DISPLAY, (TRACE, 'right*2'), (PERSIST, 'right*2'))
            look('persistence', 10_000)
        elif n == 7:
            b.scope.timebase(1 * MS)
            level_to(b, 2_400_000)
            for i in range(6):
                look(f'jumps{i}', 333)
            b.menu(TRIGGER, (HOLDOFF, 'right*6'))                    # 5 мс
            for i in range(6):
                look(f'holdoff{i}', 333)
        elif n == 8:
            b.scope.timebase(2 * US)
            level_to(b, 1_600_000)
            b.keys('trig*2')
            look('wait', 2500)
            pl.play()
            look('caught')
        elif n == 9:
            level_to(b, 1_600_000)
            b.scope.timebase(10 * MS)
            look('normal', 3000)
            b.keys(f'menu down*{ACQUIRE} right*2')
            b.close_menu()
            look('peak', 3000)
            set_('width', 100)
            look('peak-100ns', 3000)
        elif n == 10:
            b.scope.timebase(100 * US)
            b.level()
            b.menu(DISPLAY, (REFERENCE, 'right'))
            set_('shape', 'синус')
            set_('amp', 800)
            look('changed')
        elif n == 11:
            b.scope.timebase(100 * MS)
            look('roll', 4000)
        elif n == 12:
            b.keys('auto')
            b.scope.wait(2000)
            b.scope.timebase(100)
            look('splines')
            b.menu(DISPLAY, (CURVE, 'right*2'))
            look('dots')
        elif n == 13:
            b.scope.timebase(100)
            b.level()
            look('off')
            b.keys(f'menu down*{FAST20} right')
            b.close_menu()
            look('on')
            pl.turn(True, True)
            look('8.1')
        elif n == 14:
            b.scope.timebase(250)
            level_to(b, 1_000_000)
            b.keys('trig')
            look('off')
            level_to(b, 3_900_000)
            look('waiting', 5000)
            b.keys(f'menu down*{FAST20} right')
            b.close_menu()
            look('on', 5000)
        elif n == 15:
            b.scope.timebase(50 * US)
            level_to(b, 1_600_000)
            b.menu(TRIGGER, (TYPE, 'right'))
            b.menu(TRIGGER, (HOLDOFF, 'right*4'))                    # 1 мс
            b.keys('trig')
            for i in range(5):
                look(f'ok{i}', 333)
    work.__name__ = f'сцена {n}'
    return work


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--shots', nargs='*', type=int, metavar='СЦЕНА', help='снять в симуляторе все сцены или только названные')
    a = p.parse_args()
    out = os.path.join(bench.ROOT, '.pio', 'demo')
    os.makedirs(out, exist_ok=True)
    sums()
    keys()
    works = [every_param(k) for k in (('wave', 'square', 'uart'), ('am',), ('fm',), ('burst', 'train', 'pulses', 'single'))] + [measured]
    if a.shots is not None:
        works = [scene_shots(n) for n in a.shots or range(1, 16)]
    with ThreadPoolExecutor(4) as pool:
        list(pool.map(lambda w: simulated(w[0], out, w[1]), enumerate(works)))
    print('FAIL demo.py' if bad else 'demo.py: всё сошлось')
    sys.exit(bool(bad))


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    main()
