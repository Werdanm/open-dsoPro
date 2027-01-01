#!/usr/bin/env python3
"""Проверка прибора на настоящих сигналах. Сигнал выдаёт ESP32 DevKit с прошивкой tools/generator.

  pio run -d tools/generator -t upload --upload-port COM7      один раз прошить генератор
  python tools/bench.py --gen COM7 --esp32 dap.local           короткий набор, прибор подключён через ESP32
  python tools/bench.py --gen COM7 --esp32 dap.local phosphor  только названное и подробнее
  python tools/bench.py --gen wifi --esp32 dap.local           генератор по Wi-Fi, сеть задаёт tools/generator_wifi.py
  python tools/bench.py --sim                                  без железа: проверить сам скрипт и ядро

Провода: щуп X1 на GPIO25 (D25), его земля на GND той же платы. Прибор питать от батареи,
отладчик от пауэрбанка: его GND нельзя соединять с землёй щупа, даже через компьютер.
СБРАСЫВАЕТ НАСТРОЙКИ прибора (Menu, System, Defaults). Калибровка и файлы остаются.
Нужен pyserial (pip install pyserial), для --sim не нужен.
"""
import argparse, math, os, re, select, socket, statistics, struct, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor

import scope as dso
from scope import Error

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
SIM = os.path.join(ROOT, '.pio', 'build', 'sim', 'program.exe')
FIELD_X, FIELD_Y, W, H, DIV_X, DIV_Y = 10, 20, 300, 200, 30, 25      # поле графика, src/core/view.hpp
MIDDLE_X, MIDDLE_Y = W // 2, H // 2                                  # после сброса здесь триггер и ноль вольт
US, MS = 1000, 1000_000
# Место раздела в Menu и строки в разделе, src/core/menu.cpp
TRIGGER, DISPLAY, SYSTEM = 1, 2, 3
ACQUIRE, FAST20 = 6, 7                                               # эти настройки стоят прямо в Menu
TYPE, CONDITION, WIDTH, NOISE, HOLDOFF, PRETRIGGER = 1, 2, 3, 4, 5, 6
TRACE, PERSIST, REFERENCE = 1, 2, 3


CLOCK = 80_000_000                                                   # такт, из которого генератор делит частоту меандра


def steps_of(hz, duty):
    """На сколько шагов генератор делит период. Тот же расчёт, что в squareBits из command.hpp."""
    bits = 1
    while bits < 14 and ((hz << bits) * 1023 < CLOCK if duty == 500 else CLOCK >> (bits + 1) >= hz):
        bits += 1
    return 2 ** bits


class SerialGenerator:
    def __init__(self, port):
        try:
            import serial
        except ImportError:
            raise Error('нет pyserial, поставить: pip install pyserial')
        self.s = serial.Serial(None, 115200, timeout=0.3)
        self.s.port, self.s.dtr, self.s.rts = port, False, False     # иначе открытие порта держало бы плату в сбросе
        self.s.open()
        for _ in range(10):                                          # после открытия плата может перезапуститься
            self.s.reset_input_buffer()
            self.s.write(b'\nid\n')
            if (m := re.fullmatch(rb'ok dsogen (\d+)', self.s.readline().strip())):
                self.version = int(m[1])                             # с 2: команды wave и train, с 3: меандр до 7 МГц, с 5: до 10 и freq, с 6: ровные фронты ниже 500 кГц, с 7: wave fm и am4, с 8: data и table, с 9: pwm, с 10: Wi-Fi
                break
        else:
            raise Error(f'{port}: генератор не отвечает. Прошит ли он: pio run -d tools/generator -t upload --upload-port {port}')
        self.s.timeout = 3

    def ask(self, line, wait=3):
        self.s.timeout = wait
        self.s.write(line.encode() + b'\n')
        return self.s.readline().decode(errors='replace').strip()

    def close(self):
        self.s.close()


GEN_PORT = 3377                                                      # kPort в tools/generator/src/radio.hpp


def find_on_wifi(wait=3):
    """Адреса генераторов, ответивших на широковещательный запрос."""
    mine = {i[4][0] for i in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET)} | {''}
    sockets, found = [], []
    try:
        for ip in mine:                                              # в каждую сеть отдельно: иначе запрос ушёл бы только в одну, хоть в VPN
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            sockets.append(s)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
            try:
                s.bind((ip, 0))
            except OSError:
                sockets.pop().close()
        end = time.time() + wait
        while not found and time.time() < end:                       # запрос может пропасть, поэтому повторяем
            for s in sockets:
                try:
                    s.sendto(b'dsogen?', ('255.255.255.255', GEN_PORT))
                except OSError:                                      # из этой сети не уходит
                    pass
            until = time.time() + 0.5
            while (left := until - time.time()) > 0:
                for s in select.select(sockets, [], [], left)[0]:
                    try:
                        data, (ip, _) = s.recvfrom(64)
                    except OSError:
                        continue
                    if data.startswith(b'ok dsogen') and ip not in found:
                        found.append(ip)
    finally:
        for s in sockets:
            s.close()
    return found


class NetGenerator:
    """Тот же генератор по Wi-Fi. Обрыв связи поднимается как OSError, так же, как выдернутый кабель."""

    def __init__(self, where):
        if where == 'wifi':
            found = find_on_wifi()
            if len(found) != 1:
                raise Error(f'генераторов по Wi-Fi несколько: {", ".join(found)}. Указать адрес: --gen {found[0]}' if found else
                            'генератор по Wi-Fi не найден. Подключить его к сети: python tools/generator_wifi.py')
            where = found[0]
        self.where = where
        try:
            self.s = socket.create_connection((where, GEN_PORT), 5)
        except OSError as e:
            raise ConnectionError(f'{where}: генератор не отвечает по Wi-Fi: {e}')
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.rest = b''
        try:
            m = re.fullmatch(r'ok dsogen (\d+)', self.ask('id'))
        except OSError:
            self.close()
            raise
        if not m:
            self.close()
            raise Error(f'{where}: это не генератор')
        self.version = int(m[1])

    def ask(self, line, wait=5):
        self.s.settimeout(wait)
        try:
            self.s.sendall(line.encode() + b'\n')
            while b'\n' not in self.rest:
                if not (more := self.s.recv(4096)):
                    raise ConnectionError('связь закрыта, возможно, генератор занял другой скрипт')
                self.rest += more
        except OSError as e:                                         # опоздавший ответ спутался бы со следующим, поэтому дальше не говорим
            self.close()
            raise ConnectionError(f'{self.where}: генератор по Wi-Fi: {e}')
        answer, self.rest = self.rest.split(b'\n', 1)
        return answer.decode(errors='replace').strip()

    def close(self):
        self.s.close()


def usb_ports():
    try:
        from serial.tools import list_ports
    except ImportError:
        raise Error('нет pyserial, поставить: pip install pyserial')
    return [p.device for p in list_ports.comports() if p.vid in (0x10C4, 0x1A86, 0x0403)]    # CP210x, CH340, FTDI: мосты на DevKit


def usb_port():
    usb = usb_ports()
    if len(usb) != 1:
        raise Error(f'{"не вижу платы генератора на USB" if not usb else "плат несколько: " + ", ".join(usb)}. Указать порт: --gen COM7')
    return usb[0]


def open_generator(where):
    """Порт (COM7, /dev/ttyUSB0), «wifi» или адрес платы."""
    return SerialGenerator(where) if re.match(r'com\d+$|/dev/|\\\\', where, re.I) else NetGenerator(where)


GEN_HELP = 'генератор: порт DevKit, например COM7, или wifi, или его адрес'


class SimGenerator:
    """Симулятор сам себе генератор, команды идут через порт отладчика."""

    def __init__(self, ocd):
        self.ocd = ocd

    def ask(self, line):
        return self.ocd.run('gen ' + line)

    def close(self):
        pass


class Bench:
    def __init__(self, ocd, gen, out, events, full):
        self.scope, self.gen, self.out, self.events = dso.Scope(ocd), gen, out, events
        self.notes, self.bad, self.name = [], [], ''
        self.hz = 1000                                               # частота последнего меандра или синуса
        self.full = full                                             # все случаи, а не только те, где важно железо

    def signal(self, line):
        answer = self.gen.ask(line)
        if not answer.startswith('ok'):
            raise Error(f'генератор на «{line}» ответил «{answer}»')
        if m := re.match(r'(?:square|sine) (\d+)', line):
            self.hz = int(m[1])
        return answer.split()[1:]

    def check(self, good, text):
        self.notes.append(text)
        if not good:
            self.bad.append(text)

    # --- прибор

    def info(self):
        return self.scope.info()

    def keys(self, text):
        for k, n in re.findall(r'([a-z]+)(?:\*(\d+))?', text):
            self.scope.key(k, int(n or 1))

    def hold(self, name, ms, *more):
        """Зажать кнопку, а с ней, если названы, и другие. Новая команда сменяет прежнюю без отпускания."""
        self.scope.press(sum(1 << dso.KEYS.index(k) for k in (name, *more)), ms)

    def chord(self, name, key, times=1, first=0):
        """Нажать key с зажатой name; first: сколько мс до этого держать её одну."""
        for _ in range(times):
            if first:
                self.hold(name, 5000)                                # с запасом: симулятор за время ожидания уходит вперёд
                self.scope.wait(first)
            self.hold(name, 80, key)
            self.scope.wait(300 if first else 160)                   # после удержания отпускание засчитывается через 100 мс

    def menu(self, page, *changes):
        """changes: (строка раздела, кнопки). Меню всегда открывается с первой строки."""
        self.close_menu()
        self.keys(f'menu down*{page} ok')
        at = 0
        for row, keys in changes:
            self.keys(f'down*{row - at}' if row > at else '')
            self.keys(keys)
            at = row
        self.close_menu()

    def close_menu(self):
        for _ in range(4):
            if not self.info()['menu']:
                return
            self.keys('menu')
        raise Error('меню не закрывается')

    def initial(self):
        i = self.info()
        if (i['tb_ns'], i['uv_div'], i['mode'], i['level_uv'], i['x10'], i['reference'], i['menu']) != (MS, MS, 'auto', 0, 0, 0, 0):
            raise Error('настройки не сбросились. Выполни на приборе Menu, System, Defaults и повтори')

    def reset(self, by_menu=False):
        """Всё в исходное: 1 мс/дел, 1 В/дел, Auto, DC, X1, без люминофора и опорной кривой.
        Одной командой, а если прошивка её не знает или by_menu, то через меню, как человек."""
        if not by_menu and self.scope.reset():
            self.initial()
            return
        for _ in range(5):
            self.menu(SYSTEM, (3, 'ok'))
            self.initial()
            # Крестовину сброс в версиях до 31.12.2026 оставлял на прежнем. На уровне стрелка сменила бы тип триггера, поэтому, если она
            # крутит не развёртку, переключаем и сбрасываем ещё раз.
            self.keys('left')
            if self.info()['tb_ns'] != MS:
                self.keys('right')
                self.initial()
                return
            self.keys('ok')
        raise Error('крестовина не меняет развёртку')

    def wait_for(self, good, ms, what):
        start = self.scope.ticks()
        while not good(i := self.info()):
            if ((self.scope.ticks() - start) & 0xFFFFFFFF) * 4096 / 120_000 > ms:
                raise Error(f'не дождался: {what}')
            self.scope.wait(100)
        return i

    def settle(self, good, least, most):
        """Подождать least мс и дальше, пока прибор не успокоится, но не дольше most. Это не проверка: не дождались, идём дальше."""
        start = self.scope.ticks()
        self.scope.wait(least, start)
        while not good(self.info()) and ((self.scope.ticks() - start) & 0xFFFFFFFF) * 4096 / 120_000 < most:
            self.scope.wait(30)

    def level(self):
        """Уровень на середину. Сигнал при этом должен идти."""
        # Кнопка берёт середину из измерений, поэтому ждём, пока они станут от нынешнего сигнала. После сброса прежних уже нет.
        self.settle(lambda i: i['valid'] and abs(i['freq_mhz'] / 1000 / self.hz - 1) < 0.02, 100, 500)
        self.keys('half')
        uv = self.info()['level_uv']
        if not 1.0e6 < uv < 2.2e6:
            raise Error(f'уровень встал на {uv / 1e6:.2f} В вместо примерно 1,6 В')

    def points(self):
        """Остановленная запись, коды АЦП × 16."""
        out = []
        for kind, x, y, w, h, data in self.scope.ask('record'):
            if kind == dso.SAMPLES:
                out += struct.unpack(f'<{w * h}H', data)[::h]
        return out

    def screen(self, tag):
        px = self.scope.pixels()
        dso.write_png(os.path.join(self.out, f'{self.name}-{tag}.png'), px)
        return Screen(px)


class Screen:
    """Поле графика. Кривые узнаём по цвету тёмной темы: живая жёлтая, опорная зелёная."""

    def __init__(self, px):
        self.px = px

    def rgb(self, x, y):
        p = self.px[(FIELD_Y + y) * 320 + FIELD_X + x]
        return (p >> 11) << 3, (p >> 5 & 63) << 2, (p & 31) << 3

    def trace(self, x, y):
        r, g, b = self.rgb(x, y)
        return max(0, min(r, g) - b) if abs(r - g) < r / 4 else 0    # уровень и метки оранжевые, их не берём

    def ref(self, x, y):
        r, g, b = self.rgb(x, y)
        return max(0, g - max(r, b) - 8)

    def curve(self, kind):
        """Средняя строка кривой в каждом столбце, None = кривой нет."""
        out = []
        for x in range(W):
            v = [kind(x, y) for y in range(H)]
            v = [n if n > 20 or kind == self.ref else 0 for n in v]
            out.append(sum(y * n for y, n in enumerate(v)) / sum(v) if sum(v) else None)
        return out

    def ink(self, x, rows):
        """Сколько света в столбце x (с соседями: фронт может лечь на границу), худшая из строк rows."""
        return min(max(self.trace(i, y) for i in range(x - 2, x + 3)) for y in rows)

    def floor(self, columns):
        """Яркость линии нуля, средняя по столбцам. Уровень каждого пикселя послесвечения набирается случайно и гуляет на ступень-другую,
        сколько кадров ни копи, поэтому по одному столбцу судить нельзя."""
        return statistics.mean(max(self.trace(x, y) for y in range(MIDDLE_Y - 6, MIDDLE_Y + 7)) for x in columns)


def compare(a, b):
    """Половина и 95% расхождений меньше стольких пикселей; доля столбцов b, где есть с чем сравнить."""
    d = sorted(abs(p - q) for p, q in zip(a, b) if p is not None and q is not None)
    need = sum(p is not None for p in a)
    if len(d) < 20:
        return 999, 999, 0
    return statistics.median(d), d[len(d) * 95 // 100], len(d) / need


def fit(curve, periods):
    """Синус с известным числом периодов на экран: (амплитуда, среднеквадратичное отклонение), пиксели."""
    pts = [((1, math.sin(2 * math.pi * periods * x / W), math.cos(2 * math.pi * periods * x / W)), y)
           for x, y in enumerate(curve) if y is not None]
    if len(pts) < W * 3 // 4:
        raise Error('на экране нет целой кривой')
    m = [[sum(f[i] * f[j] for f, _ in pts) for j in range(3)] + [sum(f[i] * y for f, y in pts)] for i in range(3)]
    for i in range(3):
        for j in range(3):
            if i != j:
                k = m[j][i] / m[i][i]
                m[j] = [q - k * p for p, q in zip(m[i], m[j])]
    c = [m[i][3] / m[i][i] for i in range(3)]
    rest = [y - sum(p * q for p, q in zip(c, f)) for f, y in pts]
    return math.hypot(c[1], c[2]), math.sqrt(sum(r * r for r in rest) / len(rest))


# --- проверки. Каждая начинает со сброса, поэтому их можно запускать в любом порядке и порознь.

def link(b):
    """Щуп на месте, генератор и прибор видят друг друга."""
    b.signal('square 1000 300')
    b.scope.timebase(500 * US)
    b.scope.wait(700)
    i = b.info()
    volts = (i['max_uv'] - i['min_uv']) / 1e6
    b.check(abs(i['freq_mhz'] / 1e6 - 1) < 0.003, f'{i["freq_mhz"] / 1000:.2f} Гц вместо 1000')
    b.check(abs(i['duty_permille'] - 300) < 15, f'заполнение {i["duty_permille"] / 10:.1f}% вместо 30')
    b.check(2.5 < volts < 4.2, f'размах {volts:.2f} В, ожидалось около 3,3')


def phosphor(b):
    """Редкий короткий импульс среди обычных виден в послесвечении, бледнее частого, и гаснет, когда пропал."""
    b.signal('square 1000 500')
    b.level()
    # Каждый 19-й: кадры идут через ровное число импульсов, и с круглым шагом редкий мог бы не попасть ни в один.
    b.signal('pulses 4000 200 0 2000 19')
    b.scope.timebase(1 * US)
    b.menu(DISPLAY, (TRACE, 'right*2'), (PERSIST, 'right*2'))        # Persistence, гаснуть никогда
    b.keys('trig')                                                   # Normal
    b.scope.wait(3000)
    s = b.screen('hold')
    usual, rare = MIDDLE_X + 4 * DIV_X, MIDDLE_X + 2 * DIV_X         # спады через 4 и 2 мкс после фронта
    rows = range(40, 80)                                             # середина перепада, без текста и нуля
    main, seen = s.ink(usual, rows), s.ink(rare, rows)
    empty = max(s.ink(x, rows) for x in (MIDDLE_X - 60, rare - 25, rare + 25))
    b.check(main > 20, f'обычный спад: яркость {main}')
    b.check(seen > 20, f'редкий: {seen}')
    b.check(empty == 0, f'между ними {"пусто" if not empty else f"мусор яркостью {empty}"}')
    # Сами спады одинаково бледные, поэтому яркость сравниваем на линии нуля: между спадами там только редкий импульс.
    after = range(rare + 14, rare + 34)
    main, seen = s.floor(range(usual + 8, usual + 24)), s.floor(after)
    b.check(20 < seen < main * 0.8, f'на линии нуля редкий {seen:.0f}, все вместе {main:.0f}')
    b.signal('pulses 4000 200 0 0 0')
    b.menu(DISPLAY, (PERSIST, 'right'))                              # по кругу на 0,5 с
    b.scope.wait(4000)
    s = b.screen('faded')
    left = s.ink(rare, rows)
    left = max(left, s.floor(after))
    b.check(left == 0, 'после пропажи погас' if not left else f'после пропажи НЕ погас: {left:.1f}')
    b.check(s.ink(usual, rows) > 20, 'обычный остался' if s.ink(usual, rows) > 20 else 'обычный тоже пропал')


def average(b):
    """Average 64 убирает шум и не уменьшает сам сигнал."""
    b.signal('sine 1000 750 250')
    b.scope.timebase(200 * US)
    b.level()
    b.scope.wait(500)
    periods = 2                                                      # 1 кГц, экран 2 мс
    swing, noise = fit((s := b.screen('single')).curve(s.trace), periods)
    b.menu(DISPLAY, (TRACE, 'right*5'))                              # Phosphor, Persistence, 4, 16, 64
    b.wait_for(lambda i: i['averaged'] == 64, 15_000, '64 кадра усреднения')
    swing64, noise64 = fit((s := b.screen('average64')).curve(s.trace), periods)
    # В таблице генератора 32 разных шума, поэтому предел не 8 раз, а около 4,6.
    b.check(noise64 < noise / 3, f'шум {noise:.2f} -> {noise64:.2f} пикс., в {noise / max(noise64, 0.01):.1f} раза меньше')
    b.check(abs(swing64 / swing - 1) < 0.05, f'размах сигнала {swing64 / swing * 100:.0f}% прежнего')


def reference(b):
    """Опорная кривая совпадает с запомненной, не пропадает без сигнала и держит свой масштаб."""
    b.signal('sine 1000 900 0')
    b.scope.timebase(200 * US)
    b.level()
    b.menu(TRIGGER, (NOISE, 'right'))                                # High: дрожание триггера проверяет slope
    b.scope.wait(500)
    was = (s := b.screen('live')).curve(s.trace)
    b.menu(DISPLAY, (REFERENCE, 'right'))
    if not b.info()['reference']:
        raise Error('опорная кривая не включилась')
    b.signal('off')
    b.scope.wait(800)
    half, most, share = compare(was, (s := b.screen('kept')).curve(s.ref))
    b.check(half < 1.5 and most < 3 and share > 0.85, f'без сигнала: расхождение {half:.1f}, 95% до {most:.1f} пикс., видна в {share * 100:.0f}% столбцов')
    b.keys('right down')                                             # 500 мкс/дел, 2 В/дел
    b.scope.wait(800)
    want = [None] * W
    for x in range(W):
        at = MIDDLE_X + (x - MIDDLE_X) * 500 / 200
        if 2 <= at < W - 2 and was[round(at)] is not None:
            want[x] = MIDDLE_Y + (was[round(at)] - MIDDLE_Y) / 2
    half, most, share = compare(want, (s := b.screen('scaled')).curve(s.ref))
    b.check(half < 2 and most < 4 and share > 0.8, f'на 500 мкс и 2 В/дел: {half:.1f}, 95% до {most:.1f}, {share * 100:.0f}%')
    b.keys('left up')
    b.signal('sine 1000 900 0')
    b.scope.wait(800)
    half, most, share = compare(was, (s := b.screen('back')).curve(s.trace))
    b.check(half < 1.5 and most < 3 and share > 0.95, f'тот же сигнал снова: {half:.1f}, 95% до {most:.1f}')


def counted(b, pulses, need, what):
    """В Normal: тишина не запускает, каждое событие даёт ровно одну запись."""
    b.signal('off')
    b.scope.wait(300)
    before = b.info()
    b.scope.wait(1000)
    quiet = b.info()['records'] - before['records']
    b.check(quiet == 0, f'{what}: в тишине {quiet}')
    before = b.info()
    total = int(pulses.split()[3])
    b.signal(pulses)
    while (state := b.signal('sent'))[1] != '0':
        b.scope.wait(200)
    if int(state[0]) != total:
        raise Error(f'генератор выдал {state[0]} импульсов вместо {total}')
    b.scope.wait(300)
    i = b.info()
    got, torn = i['records'] - before['records'], sum(i[k] - before[k] for k in ('scan_gaps', 'late_stops', 'lost_records'))
    b.check(got == need, f'поймано {got} из {need}')
    b.check(torn == 0, f'сбоев захвата {torn}')


def trigger(b):
    """Одиночные импульсы: ни одного пропуска и ни одного лишнего. По фронту и по ширине."""
    b.signal('square 1000 500')
    b.level()
    b.scope.timebase(10 * US)
    b.keys('trig')                                                   # Normal
    n = b.events
    counted(b, f'pulses 2000 80000 {n} 0 0', n, 'фронт, 2 мкс')
    b.menu(TRIGGER, (TYPE, 'right*3'), (WIDTH, 'left*3'))            # PulseHigh, короче 1 мкс
    counted(b, f'pulses 5000 2000 {n * 40} 500 40', n, 'короче 1 мкс среди 5 мкс')
    b.screen('rare')                                                 # на экране последний пойманный короткий импульс


def pretrigger(b):
    """Триггер стоит в памяти на заданном месте, каждый кадр на одном и том же, и захваты не срываются."""
    b.signal('square 1000 500')
    b.level()

    def steady(what, percent, stop=False):
        b.scope.wait(500)                                            # сразу после смены развёртки бывает пропуск
        before, places = b.info(), []
        for _ in range(8):
            b.scope.wait(60)
            i = b.info()
            if i['rec_triggered']:
                places.append(i['rec_trig_q16'] / 655.36 / i['rec_points'])
        # Экран помещается в запись целиком, триггер на нём посередине: на край экрана процент не заходит.
        half = i['tb_ns'] * 5 * 0.12 / i['rec_period'] * 100 / i['rec_points']
        want = min(max(percent, half), 100 - half)
        torn = i['late_stops'] - before['late_stops']
        if len(places) < 6 or i['records'] == before['records']:
            b.check(False, f'{what}: кадров с триггером {len(places)} из 8')
            return
        lo, hi = min(places), max(places)
        b.check(want - 0.5 < lo and hi < want + 0.5, f'{what}: {lo:.1f}...{hi:.1f}% вместо {want:.1f}')
        b.check(torn == 0, f'поздних остановок {torn}')
        if stop:                                                     # место в отчёте прибора сверяем с самим сигналом
            b.keys('run')
            i = b.wait_for(lambda i: not i['running'], 2000, 'остановка')
            v, at = b.points(), i['rec_trig_q16'] >> 16
            middle = (min(v) + max(v)) / 2
            b.check(max(v[at - 20:at - 5]) < middle < min(v[at + 5:at + 20]), 'фронт в записи там же')
            b.keys('run')

    b.keys(f'menu down*{FAST20} right')                              # 20MSa/s: On, действует до 20 мкс/дел
    b.close_menu()
    # Место в памяти на всех развёртках проверяют тесты симулятора. Прибору остаётся то, что зависит от скорости остановки.
    for percent in (30, 60) if b.full else (30,):                    # 30 стоит после сброса
        if percent == 60:
            b.menu(TRIGGER, (PRETRIGGER, 'right*3'))
        b.signal('square 20000 500')
        b.scope.timebase(20 * US)                                    # 20 млн/с, кусками
        steady(f'{percent}%, Auto 20 мкс', percent)
        b.signal('square 3000 500')
        b.scope.timebase(50 * US)                                    # 15 млн/с, без пауз
        steady('Auto 50 мкс', percent, stop=True)
        if not b.full:
            break
        b.keys('trig')
        steady('Normal 50 мкс', percent)
        b.keys('trig*2')                                             # через Single снова Auto
        b.signal('square 1000 500')
        b.scope.timebase(500 * US)                                   # с упаковкой
        steady('Auto 500 мкс', percent)
    if not b.full:
        b.menu(TRIGGER, (PRETRIGGER, 'right*3'))
    b.signal('square 20000 500')
    b.scope.timebase(20 * US)
    b.menu(DISPLAY, (TRACE, 'right*2'))                              # послесвечение, маленькое кольцо: запас на остановку самый тесный
    steady('послесвечение 20 мкс', 60)
    b.signal('square 3000 500')
    b.scope.timebase(50 * US)                                        # здесь ради карты яркости 6 млн/с вместо 15
    steady('послесвечение 50 мкс', 60)


def kept(b):
    """Один импульс в Normal: после STOP он возвращается, хотя прибор уже ждал следующий."""
    b.signal('square 1000 500')
    b.level()
    b.keys('trig')                                                   # Normal
    for tb, width in ((10 * US, 5000), (50 * US, 50_000), (MS, 500_000)) if b.full else ((10 * US, 5000), (MS, 500_000)):
        b.signal('off')
        b.scope.timebase(tb)
        # Через 1 с гаснет окно развёртки, а доля наблюдения доходит до 100%: оба раза ожидание прерывается.
        b.settle(lambda i: i['watch'] == 100, 1500, 3000)
        before = b.info()['records']
        b.signal(f'pulses {width} 100000 1 0 0')
        b.scope.wait(700)
        i = b.info()
        b.check(i['records'] == before + 1 and not i['memory'], f'{tb // US} мкс/дел: записей {i["records"] - before}, ждёт дальше')
        b.keys('run')
        i = b.wait_for(lambda i: not i['running'], 3000, 'остановка')
        good = i['memory'] and i['rec_triggered'] and i['max_uv'] > 2.2e6
        screens = i['rec_points'] * i['rec_period'] / (tb * 10 * 0.12)
        b.check(0.99 < screens < 3, f'в записи {screens:.1f} экрана')         # окно этой развёртки, а не прежней
        v = b.points()
        middle = (min(v) + max(v)) / 2
        seen = sum(p > middle for p in v) * i['rec_period'] / 120             # ширина в мкс у каждой развёртки своя: старое событие не сойдёт за новое
        b.check(abs(seen - width / 1000) < width / 1000 * 0.05 + i['rec_period'] / 60, f'ширина {seen:.1f} мкс вместо {width / 1000:.0f}')
        b.check(good, f'после STOP точек {i["rec_points"]}, вершина {i["max_uv"] / 1e6:.2f} В, копирование {i["keep_us"]} мкс')
        b.keys('run')


def peak(b):
    """Импульс 1 мкс на 10 мс/дел: Peak его показывает."""
    b.signal('square 1000 500')
    b.level()
    b.signal('pulses 1000 3000 0 0 0')
    b.scope.timebase(10 * MS)
    b.keys(f'menu down*{ACQUIRE} right*2')                           # Acquire: Auto, Normal, Peak
    b.close_menu()
    b.scope.wait(1200)
    i = b.info()
    b.check(i['rec_store'] == 2, 'режим Peak' if i['rec_store'] == 2 else 'режим Peak не включился')
    b.check(i['max_uv'] > 2.2e6, f'вершина {i["max_uv"] / 1e6:.2f} В')
    b.screen('peak')


def rms(b):
    """Rms на экране сходится с размахом и с расчётом по точкам той же записи: постоянное напряжение, синус в DC и AC, слабый синус."""
    # Вольты не сверяем: ЦАП генератора сам неточный. Сверяем отношения внутри одного захвата, тогда не мешает и плохой контакт щупа.
    def read(what):
        b.scope.wait(700)
        i = b.info()
        if 'rms_uv' not in i:
            raise Error('прошивка не сообщает Rms, нужна новее')
        full, mean, swing = i['rms_uv'] / 1e6, i['avg_uv'] / 1e6, (i['max_uv'] - i['min_uv']) / 1e6
        b.notes.append(f'{what}: Rms {full:.3f}, Avg {mean:.3f}, Vpp {swing:.2f} В')
        return full, mean, swing

    def sine(what):
        full, mean, swing = read(what)
        part = math.sqrt(max(full * full - mean * mean, 0)) * 2 * math.sqrt(2) / max(swing, 0.01)
        b.check(0.92 < part < 1.06, f'размах по Rms {part * 100:.0f}% от Vpp')

    def by_points(what, times):
        worst = 0
        for _ in range(times):
            b.keys('run')                                            # STOP
            i = b.wait_for(lambda i: not i['running'] and i['memory'], 2000, 'остановка')
            b.scope.wait(300)
            i = b.info()
            at, half = i['rec_trig_q16'] >> 16, 5 * 500 * 120 // i['rec_period']      # полэкрана: 5 клеток по 500 мкс, 120 тактов в мкс
            v = b.points()[max(at - half, 0):at + half]
            right = math.sqrt(sum((q / 16 - i['rec_ground']) ** 2 for q in v) / len(v)) * i['rec_uv_code']
            worst = max(worst, abs(i['rms_uv'] / right - 1))
            b.keys('run')
            b.scope.wait(400)
        b.check(worst < 0.02, f'{what}: Rms {i["rms_uv"] / 1e3:.1f} мВ, от расчёта по точкам не дальше {worst * 100:.1f}%')

    b.scope.timebase(500 * US)                                       # пять периодов синуса
    b.signal('dc 500')
    full, mean, _ = read('постоянное')
    b.check(mean > 1 and abs(full / mean - 1) < 0.02, f'Rms / Avg {full / max(mean, 0.01):.3f} вместо 1')
    b.signal('sine 1000 900 0')
    b.level()
    sine('синус DC')
    b.keys('acdc')
    b.wait_for(lambda i: abs(i.get('avg_uv', 0)) < 100_000, 20_000, 'заряд входного конденсатора')   # несколько секунд
    sine('синус AC')
    by_points('синус AC', 2)
    b.signal('sine 1000 30 0')
    b.scope.wait(700)
    by_points('слабый', 5)


def autoset(b):
    """AUTO находит сигнал: верная частота, от двух до пяти периодов на экране, сигнал не мельче полутора клеток."""
    # У пологого синуса на двух периодах одно показание гуляет на 0,2% (одно отклонение): это шум, а не ошибка.
    signals = [('sine 1000 900 0', 1000, 0.012), ('square 300000 100', 300_000, 0.003)]
    if b.full:
        signals += [('square 10 500', 10, 0.003), ('square 50000 300', 50_000, 0.003), ('square 200000 50', 200_000, 0.003),
                    ('square 300000 900', 300_000, 0.003)]
    for line, hz, most in signals:
        b.signal(line)
        b.scope.wait(200)
        b.keys('auto')
        b.wait_for(lambda i: i['state'] != 'SET', 8000, 'конец автонастройки')
        b.scope.wait(700)
        i = b.info()
        shown = i['tb_ns'] * 10 * hz / 1e9
        b.check(abs(i['freq_mhz'] / 1000 / hz - 1) < most, f'{i["freq_mhz"] / 1000:.1f} Гц вместо {hz}')
        b.check(1.99 <= shown <= 5.01, f'периодов {shown:.0f}')
        b.check((i['max_uv'] - i['min_uv']) / i['uv_div'] > 1.5, f'высота {(i["max_uv"] - i["min_uv"]) / i["uv_div"]:.1f} клетки')


def slope(b):
    """На пологом синусе с обычным Noise rej. триггер по подъёму не срабатывает на спаде."""
    b.signal('sine 1000 900 0')
    b.scope.timebase(200 * US)
    b.level()
    b.keys('ok*2 up*5')                                              # крестовина двигает уровень
    wrong = total = 0
    shots = 20 if b.full else 10
    for n in range(shots):
        # Захват повторяется через одну и ту же длину записи. На постоянной частоте он всякий раз начинал бы искать
        # в одной фазе синуса, и спад мог бы ни разу не попасть под поиск.
        hz = 1000 + 37 * n
        b.signal(f'sine {hz} 900 0')
        if n % 2 or not b.full:                                      # ошибка зависит от кода уровня: проходим десять
            b.keys('down')
        b.scope.wait(150)
        b.keys('run')                                                # STOP
        i = b.wait_for(lambda i: not i['running'], 2000, 'остановка')
        if i['memory'] and i['rec_triggered']:
            at, step = i['rec_trig_q16'] >> 16, 120_000_000 // hz // i['rec_period'] // 10     # десятая периода
            v = b.points()
            total += 1
            wrong += sum(v[at + step - 20:at + step + 20]) < sum(v[at - step - 20:at - step + 20])
        b.keys('run')
    b.check(total >= shots * 3 // 4, f'записей с триггером {total}')
    b.check(wrong == 0, f'на спаде {wrong}' + (': шум входа больше, чем рассчитан Noise rej. = Medium' if wrong else ''))


def tape(b):
    """Лента на самой высокой своей выборке идёт без разрывов: процессор успевает за DMA."""
    b.signal('sine 1000 900 0')
    b.scope.timebase(100 * MS)
    b.scope.wait(500)                                                # сразу после смены развёртки бывает пропуск
    gaps = b.info()['scan_gaps']
    b.scope.wait(2500)
    i = b.info()
    b.check(i['state'] == 'ROLL', f'состояние {i["state"]}')
    b.check(i['scan_gaps'] == gaps, f'разрывов {i["scan_gaps"] - gaps}')
    b.check(abs(i['freq_mhz'] / 1e6 - 1) < 0.02, f'{i["freq_mhz"] / 1000:.1f} Гц вместо 1000')


def edges(b):
    """Триггер по ширине на частых фронтах: самый тяжёлый случай для поиска, он разбирает каждый фронт."""
    b.signal('square 300000 900')                                    # паузы 330 нс
    b.level()
    b.scope.timebase(1 * US)
    b.menu(TRIGGER, (TYPE, 'right*4'), (WIDTH, 'left*4'))            # PulseLow, короче 500 нс
    b.keys('trig')                                                   # Normal
    b.scope.wait(300)
    before = b.info()
    b.scope.wait(1500)
    i = b.info()
    got = i['records'] - before['records']
    b.check(i['mode'] == 'normal' and got > 5, f'кадров {got} за 1,5 с')
    b.check(i['lost_records'] == before['lost_records'], f'потеряно записей {i["lost_records"] - before["lost_records"]}')
    b.screen('pauses')


def flows(b, what, need, ms=1000):
    """Кадры идут, и ни одна запись не сорвана. Успевает ли поиск, зависит от настоящей скорости процессора."""
    before = b.info()
    b.scope.wait(ms)
    i = b.info()
    got, late = i['records'] - before['records'], i['late_stops'] - before['late_stops']
    lost = i['lost_records'] - before['lost_records']
    b.check(got >= need and not late and not lost,
            f'{what}: кадров {got} (нужно {need}), поздних остановок {late}, пропусков {i["scan_gaps"] - before["scan_gaps"]}' +
            (f', потеряно записей {lost}' if lost else ''))


def holdoff(b):
    """Удержание и импульсы каждые 10 мкс: после любых нажатий кадры идут, прибор не застревает в WAIT.
    В симуляторе поиск быстрее, исходный сбой она ловит только на приборе. Там его ловит тест holdoffSurvivesBusySignal."""
    b.signal('square 1000 500')
    b.level()
    b.signal('train 60x2000/8000 25x3000/7000 10x4000/6000 4x6000/4000 1x8000/2000')
    b.scope.timebase(10 * US)
    b.menu(TRIGGER, (TYPE, 'right*3'), (CONDITION, 'right'), (WIDTH, 'left'), (HOLDOFF, 'right*6'))   # PulseHigh, длиннее 5 мкс, 5 мс
    b.keys('trig')                                                   # Normal
    # Застревал он через раз: важно, в какой миг сигнала попало нажатие. Паузы поэтому разные.
    for n in range(12 if b.full else 6):
        b.keys(('left right', 'right left', 'probe*2')[n % 3])
        b.scope.wait(300 + 37 * n)
        flows(b, f'5 мс, нажатие {n + 1}', 8, 700)
    b.screen('holdoff')
    b.menu(TRIGGER, (HOLDOFF, 'right*2'))
    b.scope.wait(500)
    flows(b, '20 мс', 10)


def busy(b):
    """Фронты чаще, чем успевает поиск: он обязан пропускать просмотр, а не терять запись."""
    b.signal('square 1000 500')
    b.level()
    b.menu(TRIGGER, (HOLDOFF, 'right'))                              # 100 мкс
    b.keys('trig')                                                   # Normal
    for hz in (500_000, 1_000_000):
        b.signal(f'square {hz} 500')
        for tb, need in ((500 * US, 10), (2 * MS, 8), (10 * MS, 3)) if b.full else ((2 * MS, 8),):
            b.scope.timebase(tb)
            b.scope.wait(500)
            flows(b, f'фронт {hz // 1000} кГц, {tb / MS:g} мс/дел', need)
    b.menu(TRIGGER, (TYPE, 'right*3'), (CONDITION, 'right'), (WIDTH, 'left'))   # PulseHigh, длиннее 5 мкс
    b.signal('train 1x8000/4000 494x1000/1000')                      # нужный раз в 1 мс, вокруг меандр 500 кГц
    for tb in (200 * US, 500 * US) if b.full else (500 * US,):
        b.scope.timebase(tb)
        b.scope.wait(500)
        flows(b, f'8 мкс среди 500 кГц, {tb // US} мкс/дел', 5)
    # Single: событие приходит раньше, чем накоплена предзапись, а сразу за ним частые фронты.
    b.menu(TRIGGER, (PRETRIGGER, 'right*6'))                         # 90%
    b.signal('train 1x8000/6000 162x1500/1500')
    b.scope.timebase(10 * US)
    b.keys('trig')                                                   # Single
    before, caught, shots = b.info(), 0, 12 if b.full else 6
    for n in range(shots):
        if not b.info()['running']:
            b.keys('run')
        b.scope.wait(400 + 7 * n)
        i = b.info()
        caught += not i['running'] and i['rec_triggered']
    b.check(caught == shots, f'Single поймал {caught} из {shots}')
    b.check(i['late_stops'] == before['late_stops'], f'поздних остановок {i["late_stops"] - before["late_stops"]}')


def held(b):
    """Стрелки с зажатой кнопкой. Судим по захвату: что поменялось в самой записи, а не по надписям."""
    b.signal('square 1000 500')
    b.level()
    b.scope.timebase(500 * US)
    scale = lambda i: (i['tb_ns'], i['uv_div'], i['x10'], i['menu'])
    was = scale(b.info())

    def expect(good, what):
        """Ждём до двух секунд: новая настройка видна только в следующей записи."""
        start = b.scope.ticks()
        while not (ok := good(b.info())) and ((b.scope.ticks() - start) & 0xFFFFFFFF) * 4096 / 120_000 < 2000:
            b.scope.wait(100)
        b.check(ok, what)

    b.chord('menu', 'right', 3)                                      # после сброса тема Trace: Average 4
    expect(lambda i: 0 < i['averaged'] <= 4, 'MENU: Average 4')
    b.chord('menu', 'up')
    expect(lambda i: i['averaged'] > 4, 'Average 16')
    b.chord('menu', 'left', 3)
    expect(lambda i: i['averaged'] == 0, 'Trace: Normal')
    b.chord('probe', 'right', 3)                                     # Peak на этой развёртке складывать нечего
    expect(lambda i: i['rec_store'] == 3, 'X1/X10: HD')              # Store::Hd
    b.chord('menu', 'left', 3, first=300)
    expect(lambda i: i['rec_store'] != 3, 'MENU: снова Auto')
    b.chord('probe', 'up')
    expect(lambda i: i['reference'], 'опорная есть')
    b.chord('probe', 'down')
    expect(lambda i: not i['reference'], 'убрана')
    b.check(scale(b.info()) == was, 'масштаб, щуп и меню не тронуты')

    b.signal('square 3000 500')
    b.scope.timebase(50 * US)
    b.keys('trig')                                                   # Normal: тема стала Pretrigger
    b.chord('menu', 'right', 3)
    expect(lambda i: i['rec_triggered'] and abs(i['rec_trig_q16'] / 655.36 / i['rec_points'] - 60) < 0.5, 'MENU: Pretrigger 60%')

    def going(yes, what):
        b.scope.wait(700)                                            # Normal сначала покажет запасённое событие
        n = b.info()['records']
        b.scope.wait(600)
        n = b.info()['records'] - n
        b.check((n > 3) == yes, f'{what}: записей {n}')

    b.chord('trig', 'right', 3)                                      # импульс 167 мкс, условие короче 10 мкс
    going(False, 'TRIG: импульс < 10 мкс')
    b.chord('menu', 'up')
    going(True, 'MENU: > 10 мкс')
    b.scope.timebase(500 * US)                                       # шаг ширины в столбец, здесь 16,7 мкс
    b.chord('menu', 'left', 12)
    going(False, '> 200 мкс')
    level = b.info()['level_uv']
    b.chord('trig', 'up', first=300)
    b.check(b.info()['level_uv'] > level, 'TRIG: уровень выше')
    b.hold('trig', 5000)
    b.scope.wait(400)
    b.hold('trig', 80, 'run')
    expect(lambda i: i['mode'] == 'single' and i['running'], 'TRIG и RUN: Single')
    b.scope.wait(300)                                                # TRIG отпущена: вторую кнопку внахлёст прибор не считает

    b.hold('menu', 5000)                                             # раньше здесь открывалась самопроверка
    b.scope.wait(1200)
    b.check(not b.info()['menu'], 'долгое MENU: пока зажата, меню нет')
    b.wait_for(lambda i: i['menu'], 7000, 'меню после отпускания')
    b.close_menu()
    b.hold('menu', 5000)
    b.scope.wait(400)
    b.screen('hint')                                                 # снимок берётся, пока кнопка зажата
    b.wait_for(lambda i: i['menu'], 7000, 'меню после снимка')
    b.close_menu()


def deadtime(b):
    """Мёртвое время в Normal: сколько прибор не ищет, пока рисует кадр. Зависит от настоящей скорости рисования."""
    b.signal('square 1000 500')
    b.level()
    b.keys('trig')                                                   # Normal
    b.signal('off')
    b.scope.timebase(20 * US)
    b.scope.wait(600)
    before = b.info()
    # Пары после тишины: тогда рисуется весь экран, это самый долгий кадр.
    lost, gaps = [], range(100, 170, 5 if b.full else 10)
    for ms in gaps:
        b.scope.wait(1500)
        was = b.info()['records']
        b.signal(f'pulses 2000 {ms * 1000} 2 0 0')
        b.scope.wait(100 + ms + 150)
        if b.info()['records'] - was != 2:
            lost.append(ms)
    b.check(len(lost) <= 1, f'второй импульс через {gaps[0]}...{gaps[-1]} мс потерян {len(lost)} раз из {len(gaps)}' +
            (f' ({", ".join(map(str, lost))} мс)' if lost else ''))
    # Сразу после первого события рисуется только кривая, цифры ждут 250 мс.
    b.scope.wait(1500)
    lost = 0
    for ms in (40, 45, 50, 60):
        was = b.info()['records']
        b.signal(f'pulses 2000 {ms * 1000} 2 0 0')
        b.scope.wait(2000)
        lost += b.info()['records'] - was != 2
    b.check(lost <= 1, f'через 40...60 мс потерян {lost} раз из 4')
    # Ровная серия не должна попадать на эти цифры. Второе событие попадает всегда, поэтому обычно 7; каждое второе терялось бы при 4.
    was = b.info()['records']
    b.signal('pulses 2000 270000 8 0 0')
    b.scope.wait(100 + 8 * 270 + 300)
    got = b.info()['records'] - was
    b.check(got >= 6, f'каждые 270 мс: {got} из 8 (нужно 6)')
    # Частые события: рисуются только строки луча. Прибор, который каждый раз рисует весь экран, ловит 14 из 60.
    for ms, need in (40, 45), (10, 34):
        was = b.info()['records']
        b.signal(f'pulses 2000 {ms * 1000} 60 0 0')
        b.scope.wait(100 + 60 * ms + 200)
        got = b.info()['records'] - was
        b.check(got >= need, f'каждые {ms} мс: {got} из 60 (нужно {need})')
    i = b.info()
    torn = sum(i[k] - before[k] for k in ('scan_gaps', 'late_stops', 'lost_records'))
    b.check(torn == 0, f'сбоев захвата {torn}')


STACK_LEFT = 256                                                     # столько байт стека должно остаться нетронутыми


def memory(b):
    """Стек на самых глубоких цепочках вызовов: сохранить и открыть Raw и PNG. Чужие файлы на приборе не трогает."""
    key = lambda f: f[:2]
    if not hasattr(b, 'had'):                                        # повтор после сбоя связи считает от первого списка
        b.had = {key(f) for f in b.scope.files()}
    mine = lambda: [key(f) for f in b.scope.files() if key(f) not in b.had]

    def clean():
        for f in mine():
            b.scope.remove(*f)

    def stack(what):
        left = b.scope.info(board=True).get('stack_free')            # симулятор о стеке не знает: там сверяем только сами действия
        if left is None:
            b.notes.append(what)
        else:
            b.check(left >= STACK_LEFT, f'{what}: стек {left}')

    def save(what):
        b.keys('run')
        b.wait_for(lambda i: not i['running'] and i['memory'], 4000, 'остановка с записью')
        b.scope.key('probe', long=True)
        b.scope.wait(300)
        b.keys('down*2 ok')                                          # PNG+Raw
        for _ in range(30):
            b.scope.wait(300)
            if len(found := mine()) == 2:
                break
        b.check(sorted(e for _, e in found) == ['gz', 'png'] and len({n for n, _ in found}) == 1, f'{what}: сохранено {found}')
        stack(what)

    def open_file(row):
        """row: 0 = новейший Raw, 1 = PNG той же записи."""
        b.close_menu()
        b.keys('menu down*4 ok')
        b.scope.wait(300)
        b.keys(('down ' if row else '') + 'ok ok')
        b.scope.wait(2500)

    def picture(what, running):
        open_file(1)
        stack(what)
        b.keys('run')                                                # поверх картинки любая кнопка только закрывает её
        b.scope.wait(200)
        b.check(b.info()['running'] == running, f'{what}: картинка была на экране')

    clean()
    try:
        stack('до проверки')
        b.signal('square 50 500')
        b.scope.timebase(20 * MS)                                    # медленно: захват идёт и пока читаем файл
        b.scope.wait(1500)
        save('сохранить')
        open_file(0)
        b.check(b.info()['file'] == mine()[0][0], 'Raw открыт')
        stack('открыть Raw')
        picture('открыть PNG', 0)
        b.close_menu()
        b.keys('run')
        b.wait_for(lambda i: i['running'], 2000, 'пуск')
        picture('открыть PNG во время захвата', 1)
        b.close_menu()
        clean()
        b.signal('square 20000 500')
        b.scope.timebase(20 * US)
        b.menu(DISPLAY, (TRACE, 'right'))                                # Phosphor: рисование с самым глубоким стеком
        b.scope.wait(1000)
        save('сохранить с Phosphor')
        b.close_menu()
    finally:
        clean()
    b.check(not mine(), 'свои файлы удалены')


# На приборе только то, чего нет в симуляторе: скорость процессора, остановка DMA, шум, вход. Рисование и расчёты там те же самые.
# Остальное на приборе запускается по имени.
DEVICE = [link, trigger, edges, holdoff, busy, pretrigger, kept, deadtime, tape, peak, autoset, slope, held, memory]
CHECKS = [*DEVICE, phosphor, average, reference, rms]


def run(b, check):
    """True, если прошла. Печатает одной строкой, чтобы параллельные проверки не перемешались."""
    b.name, b.notes, b.bad, start = check.__name__, [], [], time.time()
    for again in (True, False):
        try:
            b.reset()
            check(b)
        except (Error, OSError) as e:
            if again and str(e).startswith('отладчик:'):             # сбой связи о приборе ничего не говорит
                time.sleep(3)                                        # через 2 с прибор сам бросит прерванную передачу
                b.notes, b.bad = [f'повтор после сбоя связи ({e})'], []
                continue
            b.bad.append(str(e))
            b.notes.append(str(e))
        break
    print(f'{"FAIL" if b.bad else "ok  "} {b.name:10} {time.time() - start:4.0f} с  {"; ".join(b.notes)}' +
          (f'\n       НЕ ТАК: {"; ".join(b.bad)}' if b.bad else ''), flush=True)
    return not b.bad


def simulated(n, check, out, events):
    port = 21000 + os.getpid() % 20000 + n
    sim = subprocess.Popen([SIM, '--signal', 'dc', '--remote', str(port), '--shot', os.path.join(out, f'{check.__name__}-end.png')])
    ocd = None
    try:
        ocd = dso.OpenOcd(port, False, 0, False)
        return run(Bench(ocd, SimGenerator(ocd), out, events or 60, True), check)
    except (Error, OSError) as e:
        print(f'FAIL {check.__name__}: {e}')
        return False
    finally:
        if ocd:
            ocd.close()
        try:
            sim.wait(5)
        except subprocess.TimeoutExpired:
            sim.kill()


def real(a, checks):
    if not a.gen:
        raise Error('не указан генератор: --gen COM7 или --gen wifi. Список портов: pio device list')
    gen = ocd = None
    start, passed = time.time(), 0
    try:
        gen = open_generator(a.gen)
        ocd = dso.connect(a.port or 6666, a.port is None, a.speed, False, a.esp32)
        b = Bench(ocd, gen, a.out, a.events or (60 if a.checks else 30), bool(a.checks))
        if link not in checks:
            checks = [link, *checks]                                 # без связи остальное ничего не значит
        for check in checks:
            if time.time() - start > a.limit:
                print(f'---- {check.__name__:10} не запускалась: вышло время, --limit {a.limit}')
                continue
            good = run(b, check)
            passed += good
            if check is link and not good:
                raise Error('дальше проверять нечего. Щуп X1 на GPIO25 (D25), его земля на GND DevKit?')
        b.signal('off')
        b.reset(by_menu=True)                                        # хоть раз за прогон тем же путём, что и человек
        print(f'{time.time() - start:.0f} с, повторов чтения по SWD: {ocd.retries}')
        return passed == len(checks)
    finally:
        if ocd:
            ocd.close()
        if gen:
            gen.close()


def main():
    names = {c.__name__: c for c in CHECKS}
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('checks', nargs='*', metavar='проверка', help=', '.join(names))
    p.add_argument('--gen', metavar='ГДЕ', help=GEN_HELP)
    p.add_argument('--sim', action='store_true', help='на симуляторе: pio run -e sim')
    p.add_argument('--out', default=os.path.join(ROOT, '.pio', 'bench'), help='куда класть снимки экрана')
    p.add_argument('--events', type=int, help='импульсов на каждую проверку триггера: 30, а в --sim и по имени 60')
    p.add_argument('--limit', type=int, default=340, help='после стольких секунд новых проверок не начинать')
    p.add_argument('--port', type=int, help='порт уже запущенного OpenOCD')
    p.add_argument('--speed', type=int, help='частота SWD, кГц: через OpenOCD 1000, прямо через ESP32 до 5000')
    p.add_argument('--esp32', metavar='АДРЕС', help='отладчик ESP32, обычно dap.local')
    a = p.parse_args()
    if unknown := [n for n in a.checks if n not in names]:
        p.error(f'нет проверок: {", ".join(unknown)}')
    checks = [names[n] for n in a.checks] or (CHECKS if a.sim else DEVICE)
    if a.sim and not a.checks:                                       # известная ошибка: при шуме симулятора, 0,7 кода, она иногда падает
        checks = [c for c in CHECKS if c is not slope]
        print('slope на симуляторе запускается только по имени')
    os.makedirs(a.out, exist_ok=True)
    try:
        if a.sim:
            with ThreadPoolExecutor(4) as pool:                      # проверки независимы: каждой свой прибор
                good = all(list(pool.map(lambda c: simulated(*c, a.out, a.events), enumerate(checks))))
        else:
            good = real(a, checks)
    except (Error, OSError) as e:
        sys.exit(f'Ошибка: {e}')
    print(f'Снимки экрана: {a.out}')
    sys.exit(0 if good else 1)


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    sys.stderr.reconfigure(encoding='utf-8', errors='replace')
    main()
