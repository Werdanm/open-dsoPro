#!/usr/bin/env python3
"""Управление прибором по SWD: кнопки, снимки экрана, состояние, записи. Нужен только Python.

  python tools/scope.py info shot=a.png
  python tools/scope.py tb=10us trig*2 wait1000 shot=wait.png record=a.csv
  python tools/scope.py sweep=out            все развёртки подряд: снимок каждой и таблица
  python tools/scope.py curve                описание экрана и число столбцов кривой, как их получает страница web/
  python tools/scope.py flash=spi.bin        копия внешней SPI-флеш (прошивка пишет в неё калибровку, настройки и файлы)
  python tools/scope.py files get=12 get=all  файлы, сохранённые на приборе: список, номер 12, все
  python tools/scope.py run put=dso12.gz     вернуть запись в прибор (захват должен стоять)
  python tools/scope.py csv=dso12.gz         запись в вольтах в dso12.csv, прибор не нужен
  python tools/scope.py --under-reset dump=stock.bin    копия внутренней flash, прошивка любая
  python tools/scope.py --under-reset spi=spi.bin       копия SPI-флеш, прошивка любая, защита не мешает, ничего не стирает
  python tools/scope.py --under-reset unlock=spi.bin    снять защиту от чтения. СОТРЁТ прежнюю прошивку, копия SPI-флеш обязательна
  python tools/scope.py --under-reset program           прошить поверх стока; прежнюю прошивку сначала сохранит
  python tools/scope.py program=stock.bin               вернуть сохранённую
  python tools/scope.py crash                прибор завис или упал: где именно. Питание не выключать
  python tools/scope.py cal                  поправки вольт; cal=5:0.404 на входе 0,404 В по мультиметру: подстроить ступень 5 и записать.
                                             1...5 ступени от 10 до 0,1 В/дел, щуп в X1; 6 сам щуп, в X10
  python tools/scope.py zero                 подстроить ноль и записать, щуп отключить
  python tools/scope.py phase                проверить момент чтения АЦП, вход замкнуть
  python tools/scope.py --esp32 dap.local program       любое действие без ST-Link, по Wi-Fi через ESP32

Действия выполняются по порядку. Кнопки: acdc up menu run left ok right auto probe down trig half;
«ok+» долгое нажатие, «up*5» пять раз, «wait500» пауза в мс по часам прибора.
Без платы: program.exe --signal sine --remote 6666, затем scope.py --port 6666 ...
"""
import argparse, csv, glob, gzip, os, re, socket, struct, subprocess, sys, tempfile, threading, time, zlib

import dap

RAM, RAM_SIZE = 0x20000000, 48 * 1024
MAGIC = (0x4F736444, 0x31786F42)
# Порядок полей как в src/core/remote.hpp
FIELDS = ['magic0', 'magic1', 'ticks', 'cmd', 'arg', 'keyMask', 'keyMs', 'stage', 'full', 'kind', 'x', 'y', 'w', 'h', 'bytes']
OFFSET = {n: i * 4 for i, n in enumerate(FIELDS)}
HEAD, DATA_WORDS = len(FIELDS), 640 // 4
CMD = dict(info=1, shot=2, record=3, flash=4, files=5, get=6, put=7, curve=8, delete=9, reset=10, calibrate=11)
TEXT, OLD_PIXELS, OLD_FILL, SAMPLES, BYTES, END, NEED, PICTURE = range(1, 9)
KINDS = {'png': 1, 'gz': 2}                                    # FileKind в src/core/files.hpp
KEYS = ['acdc', 'up', 'menu', 'run', 'left', 'ok', 'right', 'auto', 'probe', 'down', 'trig', 'half']
STAGES = ['не начался', 'настройка ножек', 'включение экрана', 'проверка DMA', 'проверка чтения на 20 млн/с', 'замер скорости поиска',
          'самопроверка', 'первый кадр', 'обычная работа']           # board::Stage
CRASH = ['magic', 'number', 'cfsr', 'hfsr', 'mmfar', 'bfar', 'sp', 'r0', 'r1', 'r2', 'r3', 'r12', 'lr', 'pc', 'xpsr']
CFSR = {0: 'исполнение данных как кода', 1: 'обращение к запрещённому адресу', 8: 'переход по несуществующему адресу',
        9: 'обращение к несуществующему адресу', 10: 'обращение к несуществующему адресу (запись, место приблизительное)',
        12: 'стек вышел за память', 16: 'неизвестная команда', 17: 'переход по чётному адресу', 18: 'неверный возврат из прерывания',
        24: 'невыровненный адрес', 25: 'деление на ноль'}
ELF = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '.pio', 'build', 'dsopro', 'firmware.elf')
# OpenOCD, который умеет ESP32 с wireless-esp8266-dap: обычный по Wi-Fi с ней не работает
ESP32_OCD = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'local', 'openocd-esp32'))
FLASH, FLASH_SIZE = 0x08000000, 256 * 1024
# Развёртки прибора, kTimebaseNs в src/core/scales.hpp
TIMEBASES = [100, 250, 500] + [n * 10 ** p for p in range(3, 11) for n in (1, 2, 5)]
UNITS = {'ns': 1, 'us': 1000, 'ms': 1000_000, 's': 1000_000_000}


class Error(Exception):
    pass


PROTECTED = ('внутренняя flash защищена от чтения: этим чтением прежнюю прошивку не сохранить, а снятие защиты её сотрёт.\n'
             'Снять копию под защитой умеет отдельный инструмент stock-backup/ (используется как есть).\n'
             'Порядок действий в docs/ru/flashing.md, «Перед первой прошивкой»')
# Программа для RAM: r2 байт из SPI1 (r0) в память (r1), затем остановка.
#   loop: movs r3,#255; str r3,[r0,#12]; wait: ldr r3,[r0,#8]; lsls r3,#31; bpl wait
#         ldr r3,[r0,#12]; strb r3,[r1]; adds r1,#1; subs r2,#1; bne loop; bkpt
SPI_READER = [0x60C323FF, 0x07DB6883, 0x68C3D5FC, 0x3101700B, 0xD1F53A01, 0xBF00BE00]


class Elf:
    """Прошивка: содержимое flash и имена функций."""

    def __init__(self, path):
        with open(path, 'rb') as f:
            d = f.read()
        if d[:4] != b'\x7fELF' or struct.unpack_from('<H', d, 18)[0] != 40:
            raise Error(f'{path}: это не прошивка ARM')
        phoff, shoff = struct.unpack_from('<2I', d, 28)
        phsize, phnum, shsize, shnum = struct.unpack_from('<4H', d, 42)
        image, self.symbols = bytearray(b'\xff' * FLASH_SIZE), {}
        end = 0
        for i in range(phnum):
            kind, off, _, at, size = struct.unpack_from('<5I', d, phoff + i * phsize)
            if kind == 1 and size:
                at -= FLASH
                image[at:at + size] = d[off:off + size]
                end = max(end, at + size)
        self.image = bytes(image[:end + -end % 4])
        sections = [struct.unpack_from('<10I', d, shoff + i * shsize) for i in range(shnum)]
        for s in sections:
            if s[1] == 2:
                names = sections[s[6]][4]
                for at in range(s[4], s[4] + s[5], 16):
                    n, value, _, kind, _, index = struct.unpack_from('<3I2BH', d, at)
                    if index and (kind & 15) < 3:
                        self.symbols[d[names + n:d.index(b'\0', names + n)].decode()] = value
        self.code = sorted((v & ~1, n) for n, v in self.symbols.items() if FLASH <= v < FLASH + end and n[:1] != '$')

    def name(self, pc):
        at, n = max((c for c in self.code if c[0] <= pc), default=(pc, '?'))
        parts, i = [], 3 if n.startswith('_ZN') else 0            # _ZN3dso3App4tickEv -> dso::App::tick
        i += n[i:i + 1] in ('K', 'V')
        while i and (m := re.match(r'\d+', n[i:])):
            i += len(m[0])
            parts.append(n[i:i + int(m[0])])
            i += int(m[0])
        n = '::'.join(p for p in parts if p != '_GLOBAL__N_1') or n
        return f'{pc:#010x} {n}+{pc - at:#x}'


class OpenOcd:
    """Текстовый порт OpenOCD: команда и ответ заканчиваются байтом 0x1A."""

    def __init__(self, port, launch, speed, under_reset, esp32=None):
        self.proc, self.retries = None, 0
        if launch:
            self.start(port, speed, under_reset, esp32)
        for _ in range(100):
            try:
                self.s = socket.create_connection(('127.0.0.1', port), 1)
                break
            except OSError:
                if self.proc and self.proc.poll() is not None:
                    raise Error('OpenOCD не подключился к прибору, его сообщения выше. '
                                'Если в приборе сток, нужен --under-reset и провод к NRST' +
                                (f'. ESP32 ищу по адресу {esp32}: она должна быть в той же сети' if esp32 else ''))
                time.sleep(0.1)
        else:
            self.close()
            raise Error(f'никто не отвечает на порту {port}')
        self.s.settimeout(30)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    @property
    def patience(self):
        return 10 if self.proc else 60                       # чужой порт: там может быть эмулятор, он медленный

    def start(self, port, speed, under_reset, esp32):
        root = os.path.join(os.path.expanduser('~'), '.platformio', 'packages', 'tool-openocd')
        name = 'openocd.exe' if os.name == 'nt' else 'openocd'
        exe, probe = os.path.join(root, 'bin', name), ['-f', 'interface/stlink.cfg']
        if esp32:
            if not re.fullmatch(r'[\w.-]+', esp32):
                raise Error(f'{esp32}: это не имя и не IP-адрес ESP32')
            found = glob.glob(os.path.join(glob.escape(ESP32_OCD), '**', 'bin', name), recursive=True)
            if not found:
                raise Error('нет OpenOCD для ESP32: скачать elaphurelink-openocd со страницы\n'
                            f'https://github.com/windowsair/openocd-elaphurelink/releases и распаковать в {ESP32_OCD}')
            exe = found[0]
            root = os.path.join(os.path.dirname(os.path.dirname(exe)), 'share', 'openocd')
            probe = ['-f', 'interface/elaphurelink.cfg', '-c', f'cmsis-dap elaphurelink addr {esp32}; transport select swd']
        elif not os.path.exists(exe):
            raise Error('нет OpenOCD, поставить: pio pkg install -g -t platformio/tool-openocd')
        cmd = [exe, '-d1', '-s', os.path.join(root, 'openocd', 'scripts'), '-s', os.path.join(root, 'scripts'),
               '-c', f'gdb_port disabled; telnet_port disabled; tcl_port {port}',
               *probe, '-c', 'set CPUTAPID 0', '-f', 'target/stm32f1x.cfg',
               '-c', f'adapter speed {speed or 1000}']
        if under_reset:
            cmd += ['-c', 'reset_config srst_only srst_nogate connect_assert_srst', '-c', 'init; reset halt']
        else:
            cmd += ['-c', 'init']
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE if esp32 else None)
        if esp32:
            threading.Thread(target=self.messages, args=(self.proc.stderr,), daemon=True).start()

    @staticmethod
    def messages(pipe):
        """OpenOCD для ESP32 печатает ответ на каждую команду, начиная его с 0 или 1. Их не показываем, остальное да."""
        for line in pipe:
            if not re.match(rb'[01](\s|$)', line):
                sys.stderr.write(line.decode(errors='replace'))
                sys.stderr.flush()

    def run(self, command, limit=30):
        self.s.settimeout(limit)
        self.s.sendall(('set c [catch {' + command + '} r]; format "%d %s" $c $r').encode() + b'\x1a')
        out = b''
        while not out.endswith(b'\x1a'):
            part = self.s.recv(65536)
            if not part:
                raise Error('отладчик закрыл соединение')
            out += part
        text = out[:-1].decode(errors='replace')
        if not text.startswith('0'):
            raise Error(f'отладчик: {text[1:].strip()}')
        return text[1:].strip()

    def read(self, addr, count):
        for left in (2, 1, 0):                               # по Wi-Fi срывается одно чтение из ста, повтор ничего не портит
            try:
                words = [int(x, 0) for x in self.run(f'read_memory {addr:#x} 32 {count}').split()]
                break
            except Error as e:
                if not left or 'failed to read memory' not in str(e):
                    raise
                self.retries += 1
                time.sleep(0.02)
        if len(words) != count:
            raise Error(f'прочитано {len(words)} слов вместо {count}')
        return words

    def write(self, addr, *values):
        self.run(f'write_memory {addr:#x} 32 {{{" ".join(map(str, values))}}}')

    def stream(self, ops, flag, count):
        """То же, что dap.Esp32.stream: записать ops и отдавать куски по count слов, лежащие за словом flag."""
        for addr, values in ops:
            self.write(addr, *values)
        moved = time.time()
        while True:
            full, *words = self.read(flag, 1 + count)
            if not full:
                if time.time() - moved > 15:
                    raise Error('прибор не ответил')
                time.sleep(0.002)
                continue
            self.write(flag, 0)
            moved = time.time()
            yield words
            if full == 2:
                return

    def close(self):
        if getattr(self, 's', None):
            if self.proc:
                try:
                    self.s.sendall(b'shutdown\x1a')
                except OSError:
                    pass
            self.s.close()
        if self.proc:
            try:
                self.proc.wait(3)
            except subprocess.TimeoutExpired:
                self.proc.kill()


def connect(port, launch, speed, under_reset, esp32=None):
    """Через ESP32 с нашей прошивкой напрямую: так в несколько раз быстрее. Во всех остальных случаях через OpenOCD."""
    if esp32 and launch and not under_reset:
        try:
            return dap.Esp32(esp32, speed, Error)
        except dap.Foreign:
            pass
    return OpenOcd(port, launch, speed, under_reset, esp32)


def write_png(path, screen):
    rows = b''.join(b'\0' + b''.join(
        bytes((p >> 11 << 3 | p >> 13, (p >> 5 & 63) << 2 | p >> 9 & 3, (p & 31) << 3 | p >> 2 & 7))
        for p in screen[r * 320:r * 320 + 320]) for r in range(240))
    chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>2I5B', 320, 240, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))


def unpack(data):
    """Снимок из потока Kind::Picture, формат описан в src/core/remote.hpp."""
    screen, seen, at = [0] * (320 * 240), bytearray(320 * 240), 0
    try:
        while at < len(data):
            x, y, w, h = struct.unpack_from('<HBHB', data, at)
            at += 6
            if not w or not h or x + w > 320 or y + h > 240:
                raise Error('снимок испорчен по дороге')
            px = []
            while len(px) < w * h:
                n, color = struct.unpack_from('<BH', data, at)
                at += 3
                px += [color] * (n or w * h - len(px))
            if len(px) != w * h:
                raise Error('снимок испорчен по дороге')
            for r in range(h):
                to = (y + r) * 320 + x
                screen[to:to + w] = px[r * w:(r + 1) * w]
                seen[to:to + w] = b'\1' * w
    except struct.error:
        raise Error('снимок пришёл не целиком')
    if not all(seen):
        raise Error('снимок пришёл не целиком')
    return screen


def find_box(ocd):
    for _ in range(6):                                       # сразу после включения ящика ещё нет
        step, ram = 1024, []
        for a in range(RAM, RAM + RAM_SIZE, step * 4):
            ram += ocd.read(a, step)
        for i in range(len(ram) - HEAD):
            if (ram[i], ram[i + 1]) == MAGIC:
                return RAM + i * 4
        time.sleep(0.5)
    raise Error('в памяти нет ящика: прошита не open-dsoPro, она старая или упала раньше, чем начала работать')


class Scope:
    def __init__(self, ocd):
        self.ocd = ocd
        self.brief = False                                   # прошивка не теряет короткие нажатия, даже пока рисует: это узнаёт reset
        self.box = find_box(ocd)
        for _ in range(600):                                 # запуск с проверками занимает секунду-две
            if self.ocd.read(self.box + OFFSET['stage'], 1)[0] >= len(STAGES) - 1 or not self.booting():
                break
            time.sleep(0.05)
        else:
            raise Error('прибор не закончил запуск. Где застрял, покажет scope.py crash')
        self.set('cmd', 0)
        self.set('full', 0)

    def booting(self):
        """У симулятора шагов запуска нет, у открытой самопроверки часы идут: ждать не надо."""
        first = self.ticks()
        time.sleep(0.02)
        return self.ticks() == first

    def set(self, field, *values):
        self.ocd.write(self.box + OFFSET[field], *values)

    def ticks(self):
        return self.ocd.read(self.box + OFFSET['ticks'], 1)[0]

    def wait(self, ms, start=None):
        """start: с какого значения ticks считать, обычно с нынешнего."""
        start = self.ticks() if start is None else start
        need, seen, stuck = ms * 120_000 / 4096, None, time.time()
        while True:
            now = self.ticks()
            if (now - start) & 0xFFFFFFFF >= need:
                return
            if now != seen:
                seen, stuck = now, time.time()
            elif time.time() - stuck > self.ocd.patience:
                raise Error('прошивка не отвечает: часы прибора стоят. Где именно, покажет scope.py crash')
            time.sleep(min(0.05, ms / 4000))

    def key(self, name, times=1, long=False):
        for _ in range(times):
            ms = 950 if long else 40 if self.brief else 80      # меню TRIG открывается после 800 мс
            start = self.press(1 << KEYS.index(name), ms)
            self.wait(ms + (200 if long else ms), start)        # отпускание после удержания засчитывается через 100 мс

    def press(self, mask, ms):
        """Нажать и дождаться, пока прибор примет нажатие: занятый рисованием, он делает это не сразу. Возвращает ticks этого мига."""
        self.set('keyMask', mask, ms)                           # keyMs идёт следом за keyMask
        at, last = OFFSET['keyMs'] // 4 - OFFSET['ticks'] // 4, time.time()
        while (head := self.ocd.read(self.box + OFFSET['ticks'], at + 1))[at]:
            if time.time() - last > self.ocd.patience:
                raise Error('прибор не принимает нажатия. Где он стоит, покажет scope.py crash')
            time.sleep(0.005)
        return head[0]

    def reset(self):
        """Все настройки в исходное, как Menu, System, Defaults. False: прошивка старая и команды не знает."""
        text = b''.join(p[5] for p in self.ask('reset') if p[0] == TEXT).decode()
        if 'error=' in text:
            raise Error('в секторе настроек чужие данные, сбросить их можно только на приборе: Menu, System, Defaults')
        self.brief = 'reset=1' in text
        return self.brief

    def ask(self, cmd, arg=0):
        """Куски ответа по одному: (kind, x, y, w, h, данные)."""
        at = lambda field: self.box + OFFSET[field]
        ops = [(at('full'), [0]), (at('arg'), [arg]), (at('cmd'), [CMD[cmd]])]
        first = HEAD - FIELDS.index('full') - 1
        for m in self.ocd.stream(ops, at('full'), first + DATA_WORDS):
            kind, x, y, w, h, size = m[:first]
            yield kind, x, y, w, h, struct.pack(f'<{DATA_WORDS}I', *m[first:])[:size]

    def info(self, board=False):
        text = b''.join(p[5] for p in self.ask('info', int(board))).decode()
        out = {}
        for line in text.splitlines():
            k, _, v = line.partition('=')
            out[k] = int(v) if re.fullmatch(r'-?\d+', v) else v
        return out

    def calibrate(self, arg=0, data=()):
        """Cmd::Calibrate, см. src/core/remote.hpp. Возвращает ответ словарём."""
        if data:
            self.ocd.write(self.box + HEAD * 4, *(v & 0xFFFFFFFF for v in data))
        text = b''.join(p[5] for p in self.ask('calibrate', arg) if p[0] == TEXT).decode()
        out = {k: int(v) if re.fullmatch(r'-?\d+', v) else v for k, _, v in (line.partition('=') for line in text.splitlines())}
        if not out:
            raise Error('прошивка в приборе старая и этой команды не знает')
        if 'error' in out:
            raise Error({'foreign': 'в секторе калибровки чужие данные, стереть их разрешают на приборе: System, Zero adjust',
                         'range': 'поправка больше 20%'}.get(out['error'], 'поправки не записались во флеш, действуют до выключения'))
        return out

    def cal(self, what=''):
        names = ['10 и 5 В/дел', '2 В/дел', '1 В/дел', '0,5 и 0,2 В/дел', '0,1 и 0,05 В/дел', 'щуп X10']
        if what:
            m = re.fullmatch(r'([1-6]):(\d+(?:\.\d+)?)', what)
            if not m or not float(m[2]):
                raise Error('нужно cal=СТУПЕНЬ:ВОЛЬТЫ, например cal=5:0.404')
            row, volts = int(m[1]) - 1, float(m[2])
            gain, got, seen, last = 3 if row == 5 else row, [], 0, time.time()
            r = self.calibrate(8 + gain)
            try:
                while len(got) < 6:                                          # первый замер мог начаться на прежней ступени
                    r = self.calibrate()
                    if r['gain'] != gain or time.time() - last > 10:
                        raise Error('замер прерван: на приборе нажали кнопку, или он не меряет')
                    if r['seen'] != seen:
                        seen, last = r['seen'], time.time()
                        if seen:
                            got.append((r['mean_q8'] / 256, r['min'], r['max']))
                    self.wait(20)
            finally:
                self.calibrate(1)
            got = got[1:]
            codes = sum(g[0] for g in got) / len(got)
            if min(g[1] for g in got) == 0 or max(g[2] for g in got) == 255:
                raise Error('сигнал обрезан: напряжение велико для этой ступени')
            if max(g[2] - g[1] for g in got) > 24 or max(g[0] for g in got) - min(g[0] for g in got) > 2:
                raise Error('напряжение меняется или сильно пульсирует')
            if codes < 40:
                raise Error(f'напряжение мало для этой ступени: {codes:.1f} шага АЦП, нужно хотя бы 40')
            trims = [r[f'v{i}'] for i in range(5)] + [r['probe']]
            uv = r[f'u{gain}'] * (r['x10'] * (1 + trims[gain] / 1000) if row == 5 else 1)
            new = round((volts * 1e6 / (codes * uv) - 1) * 1000)
            if abs(new) > 200:
                raise Error(f'расхождение {new / 10:+.1f}%, больше 20%: проверь напряжение и положение щупа')
            print(f'{names[row]}: {trims[row] / 10:+.1f}% -> {new / 10:+.1f}%, {codes:.2f} шага АЦП')
            trims[row] = new
            r = self.calibrate(2, trims)
            if [r[f'v{i}'] for i in range(5)] + [r['probe']] != trims:
                raise Error('поправки прочитались не такими, как записаны')
        else:
            r = self.calibrate()
        for name, v in zip(names, [r[f'v{i}'] for i in range(5)] + [r['probe']]):
            print(f'{name}: {v / 10:+.1f}%')

    def zero(self):
        r, last = self.calibrate(3), time.time()
        while r['zero'] == 'busy' and time.time() - last < 20:
            self.wait(100)
            r = self.calibrate()
        if r['zero'] != 'done':
            raise Error({'signal': 'на входе есть сигнал: отключи щуп', 'flash': 'ноль не записался во флеш'}.get(r['zero'], 'подстройка нуля прервана'))
        print('ноль подстроен и записан')

    def pixels(self):
        """Экран прибора: 320×240 точек RGB565 по строкам."""
        data = b''
        for kind, *_, part in self.ask('shot'):
            if kind in (OLD_PIXELS, OLD_FILL):
                raise Error('прошивка в приборе старая и отдаёт снимки несжатыми: прошить свежую')
            if kind == PICTURE:
                data += part
        return unpack(data)

    def shot(self, path):
        write_png(path, self.pixels())

    def record(self, path):
        i = self.info()
        if i['running'] or not i['memory']:
            raise Error('запись можно забрать только после STOP: добавь run перед record')
        lo, hi = [], []
        for kind, x, y, w, h, data in self.ask('record'):
            if kind != SAMPLES:
                continue
            if x != len(lo):
                raise Error('потерян кусок записи')
            v = struct.unpack(f'<{w * h}H', data)
            lo += v[::h]
            hi += v[h - 1::h]
        if len(lo) != i['rec_points']:
            raise Error(f'точек {len(lo)} вместо {i["rec_points"]}')
        volts = lambda q4: (q4 / 16 - i['rec_ground']) * i['rec_uv_code'] / 1e6
        with open(path, 'w', newline='') as f:
            out = csv.writer(f)
            out.writerow(['time_s', 'min_v', 'max_v'])
            for n, (a, b) in enumerate(zip(lo, hi)):
                t = (n - i['rec_trig_q16'] / 65536) * i['rec_period'] / 120e6
                out.writerow([f'{t:.9f}', f'{volts(a):.4f}', f'{volts(b):.4f}'])
        print(f'{path}: {len(lo)} точек, {120 / i["rec_period"]:.4g} млн/с')

    def flash(self, path):
        data, size = b'', 0
        for kind, x, y, w, h, part in self.ask('flash'):
            if kind == BYTES:
                if x != len(data):
                    raise Error('потерян кусок флеш')
                data, size = data + part, y
        if not data or len(data) != size:
            raise Error('флеш не прочитана: микросхема не ответила')
        return data

    def files(self):
        """[(номер, расширение, размер)], новые первыми."""
        text = b''.join(p[5] for p in self.ask('files') if p[0] == TEXT).decode()
        return [(int(m[1]), m[2], int(m[3])) for m in re.finditer(r'(\d+)\.(\w+)=(\d+)', text)]

    def remove(self, number, ext):
        """Удалить один файл. Сумма из списка не даст удалить другой, появившийся под тем же номером."""
        text = b''.join(p[5] for p in self.ask('files') if p[0] == TEXT).decode()
        m = re.search(rf'^{number}\.{ext}\.crc=(\d+)$', text, re.M)
        if not m:
            raise Error(f'на приборе нет файла {number}.{ext}')
        self.ocd.write(self.box + HEAD * 4, int(m[1]))
        reply = b''.join(p[5] for p in self.ask('delete', number << 2 | KINDS[ext])).decode()
        if 'deleted=1' not in reply:
            raise Error(f'файл {number}.{ext} не удалён: {reply.strip()}')

    def fetch(self, number, ext):
        data, size = b'', -1
        for kind, x, y, w, h, part in self.ask('get', number << 2 | KINDS[ext]):
            if kind == BYTES:
                if x != len(data):
                    raise Error('потерян кусок файла')
                data, size = data + part, y
        if len(data) != size:
            raise Error(f'файл {number}.{ext} не прочитан')
        return data

    def get(self, what):
        found = [f for f in self.files() if what in ('all', str(f[0]))]
        if not found:
            raise Error(f'на приборе нет файлов: {what}')
        for number, ext, size in found:
            path = f'dso{number}.{ext}'
            new_file(path)
            data = self.fetch(number, ext)
            with open(path, 'wb') as f:
                f.write(data)
            print(f'{path}: {size} байт')

    def put(self, path):
        raw = Raw(path).payload
        # Прибор ищет повторы не дальше 512 байт, обычный gzip он не распакует. Поэтому сжимаем заново.
        z = zlib.compressobj(9, zlib.DEFLATED, -15, 9, zlib.Z_RLE)
        data = b'\x1f\x8b\x08' + bytes(6) + b'\xff' + z.compress(raw) + z.flush() + struct.pack('<2I', zlib.crc32(raw), len(raw))
        reply = b''
        self.set('full', 0)
        self.set('arg', len(data))
        self.set('cmd', CMD['put'])
        last_time = time.time()
        while True:
            head = self.ocd.read(self.box + OFFSET['full'], HEAD - FIELDS.index('full'))
            full, kind, x, y, w, h, size = head
            if not full:
                if time.time() - last_time > 15:
                    raise Error('прибор перестал принимать файл')
                time.sleep(0.002)
                continue
            last_time = time.time()
            if kind == NEED:
                part = data[x:x + w]
                part += bytes(-len(part) % 4)
                self.ocd.write(self.box + HEAD * 4, *struct.unpack(f'<{len(part) // 4}I', part))
            elif kind == TEXT:
                words = self.ocd.read(self.box + HEAD * 4, DATA_WORDS)
                reply = struct.pack(f'<{DATA_WORDS}I', *words)[:size]
            self.set('full', 0)
            if full == 2:
                break
        m = re.search(rb'number=(\d+)', reply)
        if not m:
            if b'running' in reply:
                raise Error('файл можно отдать только после STOP: добавь run перед put')
            raise Error('прибор не принял файл: ' + reply.decode().strip())
        number = int(m[1])
        if self.fetch(number, 'gz') != data:
            raise Error(f'файл {number} на приборе отличается от отправленного')
        print(f'{path}: на приборе это файл {number}')

    def timebase(self, ns):
        if ns not in TIMEBASES:
            raise Error(f'нет развёртки {ns} нс')
        now = self.info()['tb_ns']
        for _ in range(5):                                   # сразу всеми нажатиями, по итогу проверяем и, если надо, дожимаем
            if now == ns:
                return
            steps = TIMEBASES.index(ns) - TIMEBASES.index(now)
            self.key('right' if steps > 0 else 'left', abs(steps))
            was, now = now, self.info()['tb_ns']
            if now == was:
                raise Error('развёртка не меняется: выйди из меню и курсоров')
        raise Error(f'развёртка {ns} нс не установилась')

    def sweep(self, folder):
        os.makedirs(folder, exist_ok=True)
        rows, before = [], None
        while (now := self.info()['tb_ns']) != before:      # до самой быстрой
            before = now
            self.key('left')
        before = None
        while True:
            tb = self.info()['tb_ns']
            if tb == before:
                break
            before = tb
            self.wait(max(700, min(12_000, tb * 25 / 1e6)))
            i = self.info()                                  # до снимка: он перезапускает захват
            unit = next(u for u in ('s', 'ms', 'us', 'ns') if tb >= UNITS[u])
            name = f'{len(rows):02d}_{tb // UNITS[unit]}{unit}.png'
            self.shot(os.path.join(folder, name))
            rows.append({'shot': name, **i})
            print(f'{name}: {120 / i["plan_period"]:.4g} млн/с, записей {i["records"]}, '
                  f'пропусков {i["scan_gaps"]}, потерь {i["lost_records"]}, {i["freq_mhz"] / 1000:.3f} Гц')
            self.key('right')
        with open(os.path.join(folder, 'sweep.csv'), 'w', newline='') as f:
            out = csv.DictWriter(f, rows[0].keys())
            out.writeheader()
            out.writerows(rows)


class Raw:
    """Сырая запись из .gz. Формат: docs/raw-format.md."""

    def __init__(self, path):
        try:
            with gzip.open(path) as f:
                self.payload = d = f.read()
        except (OSError, EOFError, zlib.error) as e:
            raise Error(f'{path}: {e}')
        if len(d) < 64 or d[:5] != b'DSOR\x01':
            raise Error(f'{path}: это не запись open-dsoPro')
        self.store, self.flags = d[5], d[6]
        n, self.period, self.base, self.clock = struct.unpack_from('<4I', d, 8)
        self.trig = struct.unpack_from('<q', d, 24)[0] / 65536
        self.lost, self.uv, self.ground = struct.unpack_from('<Iih', d, 32)
        body, two = d[64:], self.store in (2, 3)
        if len(body) != n * (1 + two):
            raise Error(f'{path}: длина не сходится')
        self.lo, last = [], 0
        for i in range(n):
            if self.store == 3:                                  # HD: код × 16
                last = (last + (body[i] | body[n + i] << 8)) & 0xFFFF
                self.lo.append(last / 16)
            else:
                last = (last + body[i]) & 255
                self.lo.append(last)
        self.hi = [a + b for a, b in zip(self.lo, body[n:])] if self.store == 2 else self.lo

    def csv(self, path):
        new_file(path)
        with open(path, 'w', newline='') as f:
            out = csv.writer(f)
            out.writerow(['time_s', 'min_v', 'max_v'])
            for i, (a, b) in enumerate(zip(self.lo, self.hi)):
                out.writerow([f'{(i - self.trig) * self.period / self.clock:.9f}',
                              f'{(a - self.ground) * self.uv / 1e6:.4f}', f'{(b - self.ground) * self.uv / 1e6:.4f}'])
        print(f'{path}: {len(self.lo)} точек, {self.clock / self.period / 1e6:.4g} млн/с')


def new_file(path):
    if os.path.exists(path):
        raise Error(f'{path} уже есть, копию не перезаписываю')


def dump(ocd, path):
    new_file(path)
    data = flash_all(ocd)
    with open(path, 'wb') as f:
        f.write(data)
    print(f'{path}: {len(data)} байт, CRC32 {zlib.crc32(data):08x}')


def protected(ocd):
    return bool(ocd.read(0x4002201C, 1)[0] & 2)              # FLASH_OBR, бит RDPRT


def spi_dump(ocd, path):
    """Копия SPI-флеш без помощи прошивки. Работает из RAM: внутренняя flash не нужна и не меняется."""
    new_file(path)
    code, buf, block, spi = RAM, RAM + 0x1000, 0x8000, 0x40013000
    ocd.run('reset halt')                                    # всё выключено, частота 8 МГц
    ocd.write(0x40021018, 1 | 1 << 2 | 1 << 4 | 1 << 12)     # питание AFIO, портов A и C, SPI1
    ocd.write(0x40011010, 1 << 4)                            # PC4 = CS флеш, пока не выбрана
    ocd.write(0x40011000, 0x44434444)
    ocd.write(0x40010800, 0xB4B44444)                        # PA5 SCK, PA6 MISO, PA7 MOSI
    ocd.write(spi, 0x344)                                    # ведущий, 4 МГц
    ocd.write(code, *SPI_READER)

    def ask(command, size):
        ocd.write(0x40011014, 1 << 4)
        for b in command:
            ocd.write(spi + 12, b)
            ocd.read(spi + 12, 1)
        if size:
            ocd.run(f'reg r0 {spi:#x}; reg r1 {buf:#x}; reg r2 {size}; reg xpsr 0x1000000; reg primask 1; '
                    f'resume {code:#x}; wait_halt 5000')
        ocd.write(0x40011010, 1 << 4)
        words = ocd.read(buf, (size + 3) // 4) if size and size <= 4096 else \
            [w for a in range(buf, buf + size, 4096) for w in ocd.read(a, 1024)]
        return struct.pack(f'<{len(words)}I', *words)[:size]

    ask([0xAB], 0)                                           # разбудить, если спит
    maker, _, power = ask([0x9F], 3)
    if maker in (0, 0xFF) or not 16 <= power <= 24:
        raise Error('SPI-флеш не отвечает')
    if ask([0x05], 1)[0] & 1:
        raise Error('SPI-флеш занята записью, повтори')

    def whole():
        return b''.join(ask([3, a >> 16, a >> 8 & 255, a & 255], block) for a in range(0, 1 << power, block))
    data = whole()
    if data != whole():
        raise Error('два чтения не совпали, копия не сохранена. Попробуй --speed 400')
    with open(path, 'wb') as f:
        f.write(data)
    print(f'{path}: {len(data)} байт, CRC32 {zlib.crc32(data):08x}, прочитано дважды')
    warn_key(data)
    try:
        print('номер чипа:', struct.pack('<3I', *ocd.read(0x1FFFF7E8, 3)).hex())
    except Error as e:
        print('! номер чипа не прочитался:', e)
    print('Выключи и включи прибор: после отладчика защищённая прошивка сама не продолжит работу')


def warn_key(data):
    empty = len(data) > 0x191000 and not data[0x190000:0x191000].strip(b'\xff')
    if empty:
        print('! ключ активации стока (0x190000) пуст: на сток с этой копией не вернуться')
    return empty


def unlock(ocd, path):
    """Снять защиту от чтения. Контроллер при этом сам стирает всю внутреннюю flash."""
    if not protected(ocd):
        print('защиты от чтения нет, снимать нечего')
        return
    with open(path, 'rb') as f:
        data = f.read()
    if len(data) < 1 << 21 or not data.strip(b'\xff') or warn_key(data):
        raise Error(f'{path}: это не полная копия SPI-флеш с ключом. Сначала spi=файл.bin')
    ocd.run('reset halt')
    try:
        ocd.run('flash probe 0; stm32f1x unlock 0', 60)
    except Error as e:                                       # стирание долгое, отладчик мог не дождаться: судим по итогу
        print(f'! {e}')
    time.sleep(2)
    ocd.run('reset halt')
    if protected(ocd):
        raise Error('защита ещё стоит. Выключи и включи прибор и повтори unlock: если она уже снята, команда это скажет')
    print('защита снята, внутренняя flash стёрта. Теперь program')


def flash_all(ocd):
    if protected(ocd):
        raise Error(PROTECTED)
    words = []
    for a in range(FLASH, FLASH + FLASH_SIZE, 4096):
        words += ocd.read(a, 1024)
    return struct.pack(f'<{len(words)}I', *words)


def program(ocd, path):
    """Прошить и сверить. Чужую прошивку сначала сохранить: второй копии может не быть."""
    if path.lower().endswith('.elf'):
        if not os.path.exists(path):
            raise Error(f'нет {path}, сначала собрать: pio run -e dsopro')
        image = Elf(path).image
    else:
        with open(path, 'rb') as f:
            image = f.read()
    stack, start = struct.unpack_from('<2I', image.ljust(8, b'\0'))
    if len(image) > FLASH_SIZE or not RAM < stack <= RAM + RAM_SIZE or not start & 1 or not FLASH <= start < FLASH + len(image):
        raise Error(f'{path}: это не образ внутренней flash')
    ocd.run('halt')
    before = flash_all(ocd)
    if struct.pack('<2I', *MAGIC) not in before and before.strip(b'\xff'):
        copy = f'before-{zlib.crc32(before):08x}.bin'
        if not os.path.exists(copy):
            with open(copy, 'wb') as f:
                f.write(before)
        with open(copy, 'rb') as f:
            if f.read() != before:
                raise Error(f'{copy}: копия прежней прошивки не сошлась, не прошиваю')
        print(f'прежняя прошивка сохранена: {copy}')
    with tempfile.TemporaryDirectory() as d:
        name = os.path.join(d, 'image.bin').replace(os.sep, '/')
        with open(name, 'wb') as f:
            f.write(image)
        ocd.run('reset halt')
        ocd.run(f'flash write_image erase {{{name}}} {FLASH:#x} bin', 180)
    after = flash_all(ocd)                                   # сверяем сами, а не верим отладчику
    if after[:len(image)] != image:
        raise Error('записалось не то. Питание не выключать, повторить program')
    ocd.run('reset run')
    print(f'{path}: прошито и сверено, {len(image)} байт')


def crash(ocd):
    """Где остановилась прошивка. Прибор не останавливает и ничего в нём не меняет."""
    elf = Elf(ELF) if os.path.exists(ELF) else None
    if elf:
        same = lambda at: ocd.read(FLASH + at, 256) == list(struct.unpack_from('<256I', elf.image, at))
        if not all(same(at) for at in (0, len(elf.image) // 8 * 4, len(elf.image) - 1024)):
            print('! в приборе не та сборка, что в .pio/build/dsopro: имена функций не показываю')
            elf = None
    name = (lambda a: elf.name(a & ~1)) if elf else (lambda a: f'{a:#010x}')
    box = find_box(ocd)
    at = lambda field: box + OFFSET[field]
    stage = ocd.read(at('stage'), 1)[0]
    print('дошёл до шага:', STAGES[stage] if stage < len(STAGES) else stage)
    c = ocd.read(box + HEAD * 4, len(CRASH) + 16)
    r = dict(zip(CRASH, c))
    if r['magic'] == 0x48535243:
        kind = {2: 'NMI', 3: 'сбой процессора'}.get(r['number'], f'неожиданное прерывание {r["number"] - 16}')
        print('УПАЛ:', kind)
        for bit, text in CFSR.items():
            if r['cfsr'] >> bit & 1:
                print('  причина:', text)
        if r['cfsr'] & 0x8000:
            print(f'  адрес обращения: {r["bfar"]:#010x}')
        print('  место:  ', name(r['pc']))
        print('  вызвано:', name(r['lr']))
        for a in c[len(CRASH):]:
            if a:
                print('          ', name(a))
        print('  ' + ' '.join(f'{k}={r[k]:#x}' for k in ('r0', 'r1', 'r2', 'r3', 'r12', 'sp', 'cfsr', 'hfsr')))
        return
    first = ocd.read(at('ticks'), 1)[0]
    time.sleep(0.5)
    if ocd.read(at('ticks'), 1)[0] != first:
        print('не упал и работает: часы идут')
        return
    print('не упал, но главный цикл стоит. Где сейчас процессор:')
    for _ in range(8):                                       # DWT_PCSR: место в программе, читается на ходу
        pc = ocd.read(0xE000101C, 1)[0]
        print('  ', name(pc) if FLASH <= pc < FLASH + FLASH_SIZE else f'{pc:#010x} (процессор остановлен или не отвечает)')
        time.sleep(0.05)


def phase(scope):
    """Самопроверка с подбором момента чтения АЦП: в какой такт после фронта данные ещё верны."""
    if scope.info()['menu']:
        raise Error('на экране меню: выйди из него и повтори')
    # Menu, System, Self-test. Идём снизу: если нажатие потеряется, курсор встанет на Version, а не на Defaults.
    for name, times in (('menu', 1), ('down', 3), ('ok', 1), ('up', 2), ('ok', 1)):
        scope.key(name, times)
    scope.wait(6000)
    scope.key('ok')
    scope.wait(300)
    scope.key('menu', 2)                                     # после самопроверки открыто то же меню
    i = scope.info(True)
    if 'phase_bad' not in i:
        raise Error('самопроверка не открылась: выйди из меню и повтори')
    if i['phase_bad'] == 'no':
        raise Error('ноль не прошёл через середину шкалы: замкни вход, сделай Zero adjust и повтори')
    print('10 млн/с:')
    phases(i['phase_bad'], i['phase_now'], 'поменять kReadPhase в src/target/hal_gd32.cpp и прошить заново')
    print('15 млн/с:')
    used = i['dma_period'] == 8
    if not used:
        print('  проверка при включении не прошла, прибор остаётся на 10 млн/с')
    phases(i['phase15_bad'], i['phase15_now'] if used else 0, 'проверка при включении выбрала неудачно, поправить fastReadInit в src/target/hal_gd32.cpp')


def phases(counts, now, advice):
    """bad[0] это чтение через такт после фронта. Моменты идут по кругу: за последним снова первый."""
    bad = [int(x) for x in str(counts).split(',')]
    for p, n in enumerate(bad, 1):
        print(f'  {p:2d} тактов после фронта, {p * 1000 / 120:5.1f} нс: {"верно" if not n else f"ошибок {n}"}{"   <- сейчас" if p == now else ""}')
    if all(bad):
        raise Error('ошибки при любом моменте: на входе сигнал или большой шум. Замкни вход')
    size = len(bad) + 1
    good = [not bad[0] and not bad[-1]] + [not n for n in bad]       # момент 0 таймер не умеет, судим по соседям

    def room(p):                                                     # тактов до ближайшего негодного
        return next((d for d in range(size) if not good[(p + d) % size] or not good[p - d]), size)

    if not now:
        return
    if not any(bad):
        print('ошибок нет ни при каком моменте: смену данных поймать не удалось, запас неизвестен.')
        return
    best = max(range(1, size), key=room)
    if room(now) >= 2 or room(now) == room(best) > 0:
        print(f'нынешнее значение {now} годится, запас до края {room(now) - 1} такт.')
    else:
        print(f'лучше {best}: {advice}')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('actions', nargs='+')
    p.add_argument('--port', type=int, help='подключиться к уже запущенному OpenOCD или симулятору')
    p.add_argument('--speed', type=int, help='частота SWD, кГц: через OpenOCD 1000, прямо через ESP32 до 5000')
    p.add_argument('--under-reset', action='store_true', help='подключаться под сбросом: сток отключает SWD')
    p.add_argument('--esp32', metavar='АДРЕС', help='вместо ST-Link: имя или IP-адрес ESP32, обычно dap.local')
    a = p.parse_args()
    # Останавливать процессор и писать внутреннюю flash умеет только OpenOCD. Связь одна на все действия: ESP32 работает с одной программой.
    deep = any(x.partition('=')[0] in ('dump', 'spi', 'unlock', 'program', 'crash') for x in a.actions)
    ocd = scope = None
    try:
        for act in a.actions:
            name, _, value = act.partition('=')
            if name == 'csv' and value:
                Raw(value).csv(re.sub(r'\.gz$', '', value) + '.csv')
                continue
            ocd = ocd or (OpenOcd if deep else connect)(a.port or 6666, a.port is None, a.speed, a.under_reset, a.esp32)
            if name == 'dump' and value:
                dump(ocd, value)
                continue
            if name in ('spi', 'unlock') and value:
                (spi_dump if name == 'spi' else unlock)(ocd, value)
                continue
            if name == 'program':
                program(ocd, value or ELF)
                continue
            if act == 'crash':
                crash(ocd)
                continue
            scope = scope or Scope(ocd)
            m = re.fullmatch(r'([a-z]+)(\+?)(?:\*(\d+))?', act)
            if act == 'curve':                                # то, из чего рисует экран страница в браузере
                parts = list(scope.ask('curve'))
                sys.stdout.write(b''.join(p[5] for p in parts if p[0] == 1).decode('latin-1'))
                print('columns =', sum(p[3] for p in parts if p[0] == 9 and p[2] == 0))
            elif act == 'info':
                for k, v in {**scope.info(True), **scope.info()}.items():
                    print(f'{k} = {v}')
            elif act == 'phase':
                phase(scope)
            elif name == 'cal' and (value or act == 'cal'):
                scope.cal(value)
            elif act == 'zero':
                scope.zero()
            elif act == 'files':
                for number, ext, size in scope.files():
                    print(f'{number}.{ext}  {size}')
            elif name in ('shot', 'record', 'sweep', 'get', 'put') and value:
                getattr(scope, name)(value)
            elif name == 'flash' and value:
                new_file(value)
                first, second = scope.flash(value), scope.flash(value)
                if first != second:
                    raise Error('два чтения флеш не совпали, копия не сохранена')
                with open(value, 'wb') as f:
                    f.write(first)
                print(f'{value}: {len(first)} байт, CRC32 {zlib.crc32(first):08x}, прочитано дважды')
                warn_key(first)
            elif name == 'tb' and (t := re.fullmatch(r'(\d+)(ns|us|ms|s)', value)):
                scope.timebase(int(t[1]) * UNITS[t[2]])
            elif w := re.fullmatch(r'wait(\d+)', act):
                scope.wait(int(w[1]))
            elif m and m[1] in KEYS:
                scope.key(m[1], int(m[3] or 1), bool(m[2]))
            else:
                raise Error(f'не понимаю действие: {act}')
    except (Error, OSError) as e:
        sys.exit(f'Ошибка: {e}')
    finally:
        if ocd:
            ocd.close()


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    sys.stderr.reconfigure(encoding='utf-8')
    main()
