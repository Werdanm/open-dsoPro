#!/usr/bin/env python3
"""Снимки экрана для README и docs с настоящего прибора. Сигналы выдаёт тот же генератор, что и для bench.py.

  python tools/shots.py --gen COM7 --esp32 dap.local           все снимки, минуты три
  python tools/shots.py --gen COM7 --esp32 dap.local peak save только названные
  python tools/shots.py --sim                                  без железа: проверить сам скрипт

Провода как у bench.py: щуп X1 на GPIO25 (D25), его земля на GND DevKit, прибор от батареи.
Складывает в .pio/shots уже сжатыми. Посмотреть и переписать годные в docs/ под теми же именами.
СБРАСЫВАЕТ НАСТРОЙКИ прибора. Язык до запуска должен быть English. Для files сохраняет две пары файлов и удаляет только их.
Нужны pyserial и Pillow.
"""
import argparse, os, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor

from PIL import Image

import bench
import scope as dso
from bench import ACQUIRE, DISPLAY, FAST20, HOLDOFF, MS, NOISE, PERSIST, REFERENCE, SYSTEM, TRACE, TRIGGER, TYPE, US, WIDTH
from scope import Error

CURVE, THEME, POPUP = 0, 4, 6                                        # строки Menu, Display
LANGUAGE = 0                                                         # строка Menu, System
FILES = 4                                                            # строка Menu


def save(b, name):
    """Снимок в палитре: цветов на экране мало, без потерь выходит в несколько раз меньше."""
    path = os.path.join(b.out, name + '.png')
    b.scope.shot(path)
    im = Image.open(path).convert('RGB')
    colors = len(im.getcolors(1 << 17))
    if colors <= 256:
        im = im.quantize(colors, dither=Image.Dither.NONE)
    im.save(path, optimize=True)
    print(f'{name}: {os.path.getsize(path) / 1024:.1f} КБ', flush=True)


def show(b, signal, tb, volts='', level=True):
    """Сигнал, развёртка, нажатия для вольт (up чувствительнее), уровень на середину."""
    b.signal(signal)
    b.scope.timebase(tb)
    b.keys(volts)
    if level:
        b.scope.wait(10_000 if 'acdc' in volts else 500)             # в AC сигнал садится на ноль секунд десять
        b.keys('half')
    b.scope.wait(1300)                                               # плашка с новым значением гаснет через секунду


def level_to(b, uv):
    """Уровень стрелками с зажатой TRIG."""
    for _ in range(60):
        now = b.info()['level_uv']
        if abs(now - uv) < 60_000:
            break
        b.chord('trig', 'up' if now < uv else 'down')
    else:
        raise Error(f'уровень не дошёл до {uv / 1e6} В')
    b.scope.wait(1300)


def tap(b, name):
    """Нажать и не ждать: окно с новым значением видно секунду, снимок должен успеть."""
    b.hold(name, 80)
    time.sleep(0.12)


def phosphor_am(b):
    show(b, 'wave am4 100 0 1000', 500 * US, 'acdc')                # громкость 400 Гц, синус 8 кГц: периоды видны, муара нет
    b.menu(TRIGGER, (HOLDOFF, 'right*4'))                            # иначе подходящих фронтов много и картинка скачет
    level_to(b, 1_250_000)
    b.menu(DISPLAY, (TRACE, 'right'))
    b.scope.wait(2500)
    save(b, 'phosphor-am')


def persistence_fm(b):
    show(b, 'wave fm 150 0 1000', 20 * US)
    b.menu(TRIGGER, (NOISE, 'right'))                                # High: иначе прибор изредка запускается и на спаде
    b.menu(DISPLAY, (TRACE, 'right*2'))
    b.scope.wait(10_000)
    save(b, 'persistence-fm')


def phosphor_hold(b):
    show(b, 'wave runt 100 0 1000', 20 * US)
    level_to(b, 1_000_000)
    b.menu(DISPLAY, (TRACE, 'right*2'), (PERSIST, 'right*2'))        # гаснуть никогда
    b.scope.wait(5000)
    save(b, 'phosphor-hold')


def pulses(b):
    """Триггер по ширине: сначала пойманный короткий, затем ожидание, когда коротких нет."""
    show(b, 'pulses 20000 200 0 3000 40', 50 * US, 'down')
    b.menu(TRIGGER, (TYPE, 'right*3'))                               # Pulse high, короче 10 мкс
    b.keys('trig')                                                   # Normal
    b.scope.wait(2500)
    save(b, 'trigger-pulse')
    b.signal('pulses 20000 200 0 0 0')
    b.scope.wait(14_000)                                             # ширина последнего обновляется раз в 10 с
    save(b, 'pulse-wait')


def can_miss(b):
    show(b, 'dc 300', 5 * US, level=False)
    b.menu(0)
    b.keys(f'menu down*{FAST20} right')
    b.close_menu()
    level_to(b, 2_000_000)
    b.keys('trig*2')                                                 # Single
    b.scope.wait(5000)                                               # первые две секунды доля занижена
    save(b, 'can-miss')


def reference(b):
    show(b, 'square 20000 300', 10 * US, 'down')
    b.menu(DISPLAY, (REFERENCE, 'right'))
    b.keys('acdc')
    b.scope.wait(10_000)
    b.keys('half')
    b.scope.wait(1300)
    save(b, 'reference')


def cursors(b):
    show(b, 'sine 1000 1000 0', 500 * US, 'acdc')
    b.scope.key('ok', long=True)
    b.scope.wait(1300)
    save(b, 'cursors')
    b.scope.key('ok', long=True)                                     # сброс настроек курсоры не убирает


def peak(b):
    show(b, 'square 1000 500', 50 * MS)
    b.signal('pulses 2000 200000 0 0 0')
    b.keys(f'menu down*{ACQUIRE} right*2')
    b.close_menu()
    b.scope.wait(3000)
    save(b, 'peak')


def looks(b):
    """Меню триггера, светлая тема, крупное и мелкое окно."""
    show(b, 'square 20000 300', 10 * US, 'down')
    b.keys('trig')
    b.scope.wait(1300)
    b.scope.key('trig', long=True)
    b.scope.wait(1300)
    b.keys('down')
    b.scope.wait(500)
    save(b, 'menu')
    b.close_menu()
    b.menu(DISPLAY, (THEME, 'right'))
    b.scope.wait(1300)
    save(b, 'light')
    b.menu(DISPLAY, (THEME, 'right'))


def popups(b):
    show(b, 'sine 1000 1000 0', 500 * US, 'acdc')
    tap(b, 'trig')
    save(b, 'popup-small')
    b.scope.wait(1300)
    b.menu(DISPLAY, (POPUP, 'right'))                                # Large
    b.scope.wait(1300)
    tap(b, 'up')
    save(b, 'popup')
    b.scope.wait(1300)
    tap(b, 'left')
    save(b, 'popup-time')


def average(b):
    show(b, 'sine 1000 75 25', 200 * US, 'acdc up*4')
    save(b, 'average-off')
    b.menu(DISPLAY, (TRACE, 'right*5'))
    b.wait_for(lambda i: i['averaged'] == 64, 15_000, '64 кадра усреднения')
    b.scope.wait(500)
    save(b, 'average-on')


def curves(b):
    show(b, 'square 20000 300', 10 * US, 'down')                     # уровень ставим, пока виден весь период
    b.scope.timebase(250)
    for name in ('splines', 'lines', 'dots'):
        b.scope.wait(1300)
        save(b, 'curve-' + name)
        b.menu(DISPLAY, (CURVE, 'right'))


def blind_area(b):
    show(b, 'sine 1000 1000 0', 1 * MS, 'down*3')
    save(b, 'blind-area')


def russian(b):
    show(b, 'sine 1000 1000 0', 500 * US, 'acdc')
    b.menu(SYSTEM, (LANGUAGE, 'right'))
    try:
        b.keys(f'menu down*{DISPLAY} ok down')
        b.scope.wait(500)
        save(b, 'russian-menu')
        b.close_menu()
        b.signal('off')
        b.scope.timebase(50 * US)
        b.keys('trig*2')                                             # Single
        b.scope.wait(2500)
        save(b, 'russian-wait')
    finally:
        b.menu(SYSTEM, (LANGUAGE, 'right'))


def files(b):
    """Вопрос «что сохранить» и список файлов. Чужих файлов не трогаем: перед каждым удалением первым в списке должен стоять наш."""
    show(b, 'square 20000 300', 10 * US, 'down')
    before, saved = b.scope.files(), []
    b.keys('run')
    b.scope.wait(800)
    try:
        for n in range(2):
            b.scope.key('probe', long=True)
            b.scope.wait(500)
            if not n:
                save(b, 'save')
            b.keys('down*2 ok')                                      # Both
            for _ in range(30):
                b.scope.wait(300)
                saved = [f for f in b.scope.files() if f not in before]
                if len(saved) == 2 * (n + 1):
                    break
            else:
                raise Error('файлы не сохранились')
        b.scope.wait(1300)
        b.keys(f'menu down*{FILES} ok down')
        b.scope.wait(500)
        save(b, 'files')
    finally:
        b.close_menu()
        while saved:
            now = b.scope.files()
            if now[0] not in saved:
                raise Error(f'первым в списке не наш файл, не удаляю. Удалить самому: {saved}')
            b.keys(f'menu down*{FILES} ok')
            b.scope.wait(500)
            b.keys('ok down ok ok')                                  # файл, Delete, вопрос, да
            b.scope.wait(1200)
            b.close_menu()
            if b.scope.files() != now[1:]:
                raise Error(f'файл не удалился. Удалить самому: {saved}')
            saved.remove(now[0])


SHOTS = {'phosphor-am': phosphor_am, 'persistence-fm': persistence_fm, 'phosphor-hold': phosphor_hold, 'pulses': pulses,
         'can-miss': can_miss, 'reference': reference, 'cursors': cursors, 'peak': peak, 'looks': looks, 'popups': popups,
         'average': average, 'curves': curves, 'blind-area': blind_area, 'russian': russian, 'files': files}


def take(b, name):
    for again in (True, False):
        try:
            b.reset()
            SHOTS[name](b)
            return True
        except (Error, OSError) as e:
            print(f'{name}: {e}' + (', ещё раз' if again else ''), flush=True)
            time.sleep(3)                                            # через 2 с прибор сам бросит прерванную передачу
    return False


def simulated(n, name, out):
    port = 21000 + os.getpid() % 20000 + n
    sim = subprocess.Popen([bench.SIM, '--signal', 'dc', '--remote', str(port), '--shot', os.path.join(out, f'end-{name}.png'),
                            '--realtime', str(int(name == 'popups'))],                 # иначе окно погаснет раньше снимка
                           stdout=subprocess.DEVNULL)
    ocd = None
    try:
        ocd = dso.OpenOcd(port, False, 0, False)
        return take(bench.Bench(ocd, bench.SimGenerator(ocd), out, 0, False), name)
    finally:
        if ocd:
            ocd.close()
        try:
            sim.wait(5)
        except subprocess.TimeoutExpired:
            sim.kill()


def real(a, names):
    gen = ocd = None
    try:
        gen = bench.open_generator(a.gen)
        if gen.version < 7 and {'persistence-fm', 'phosphor-am'} & set(names):
            raise Error('persistence-fm и phosphor-am нужна седьмая версия генератора: pio run -d tools/generator -t upload --upload-port ПОРТ')
        ocd = dso.connect(6666, True, a.speed, False, a.esp32)
        b = bench.Bench(ocd, gen, a.out, 0, False)
        good = [take(b, n) for n in names]
        b.signal('off')
        b.reset()
        return all(good)
    finally:
        if ocd:
            ocd.close()
        if gen:
            gen.close()


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('names', nargs='*', metavar='снимок', help=', '.join(SHOTS))
    p.add_argument('--gen', metavar='ГДЕ', help=bench.GEN_HELP)
    p.add_argument('--sim', action='store_true', help='на симуляторе: pio run -e sim')
    p.add_argument('--out', default=os.path.join(bench.ROOT, '.pio', 'shots'), help='куда класть')
    p.add_argument('--speed', type=int, help='частота SWD, кГц: через OpenOCD 1000, прямо через ESP32 до 5000')
    p.add_argument('--esp32', metavar='АДРЕС', help='отладчик ESP32, обычно dap.local')
    a = p.parse_args()
    if unknown := [n for n in a.names if n not in SHOTS]:
        p.error(f'нет снимков: {", ".join(unknown)}')
    if not a.sim and not a.gen:
        p.error('нужен --gen ПОРТ, --gen wifi или --sim')
    names = a.names or list(SHOTS)
    os.makedirs(a.out, exist_ok=True)
    try:
        if a.sim:
            with ThreadPoolExecutor(4) as pool:
                good = all(list(pool.map(lambda n: simulated(*n, a.out), enumerate(names))))
        else:
            good = real(a, names)
    except (Error, OSError) as e:
        sys.exit(f'Ошибка: {e}')
    print(f'Снимки: {a.out}')
    sys.exit(0 if good else 1)


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    main()
