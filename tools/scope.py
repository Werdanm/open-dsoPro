#!/usr/bin/env python3
"""Управление прибором по SWD: кнопки, снимки экрана, состояние, записи. Нужен только Python.

  python tools/scope.py info shot=a.png
  python tools/scope.py tb=10us trig*2 wait1000 shot=wait.png record=a.csv
  python tools/scope.py sweep=out            все развёртки подряд: снимок каждой и таблица
  python tools/scope.py flash=spi.bin        копия внешней SPI-флеш (прошивка пишет в неё калибровку, настройки и файлы)
  python tools/scope.py files get=12 get=all  файлы, сохранённые на приборе: список, номер 12, все
  python tools/scope.py run put=dso12.gz     вернуть запись в прибор (захват должен стоять)
  python tools/scope.py csv=dso12.gz         запись в вольтах в dso12.csv, прибор не нужен
  python tools/scope.py --under-reset dump=stock.bin    копия внутренней flash, прошивка любая

Действия выполняются по порядку. Кнопки: acdc up menu run left ok right auto probe down trig half;
«ok+» долгое нажатие, «up*5» пять раз, «wait500» пауза в мс по часам прибора.
Без платы: program.exe --signal sine --remote 6666, затем scope.py --port 6666 ...
"""
import argparse, csv, gzip, os, re, socket, struct, subprocess, sys, time, zlib

RAM, RAM_SIZE = 0x20000000, 48 * 1024
MAGIC = (0x4F736444, 0x31786F42)
# Порядок полей как в src/core/remote.hpp
FIELDS = ['magic0', 'magic1', 'ticks', 'cmd', 'arg', 'keyMask', 'keyMs', 'full', 'kind', 'x', 'y', 'w', 'h', 'bytes']
OFFSET = {n: i * 4 for i, n in enumerate(FIELDS)}
HEAD, DATA_WORDS = len(FIELDS), 640 // 4
CMD = dict(info=1, shot=2, record=3, flash=4, files=5, get=6, put=7)
TEXT, PIXELS, FILL, SAMPLES, BYTES, END, NEED = range(1, 8)
KINDS = {'png': 1, 'gz': 2}                                    # FileKind в src/core/files.hpp
KEYS = ['acdc', 'up', 'menu', 'run', 'left', 'ok', 'right', 'auto', 'probe', 'down', 'trig', 'half']
UNITS = {'ns': 1, 'us': 1000, 'ms': 1000_000, 's': 1000_000_000}


class Error(Exception):
    pass


class OpenOcd:
    """Текстовый порт OpenOCD: команда и ответ заканчиваются байтом 0x1A."""

    def __init__(self, port, launch, speed, under_reset):
        self.proc = None
        if launch:
            self.start(port, speed, under_reset)
        for _ in range(100):
            try:
                self.s = socket.create_connection(('127.0.0.1', port), 1)
                break
            except OSError:
                if self.proc and self.proc.poll() is not None:
                    raise Error('OpenOCD не подключился к прибору, его сообщения выше')
                time.sleep(0.1)
        else:
            self.close()
            raise Error(f'никто не отвечает на порту {port}')
        self.s.settimeout(30)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def start(self, port, speed, under_reset):
        root = os.path.join(os.path.expanduser('~'), '.platformio', 'packages', 'tool-openocd')
        exe = os.path.join(root, 'bin', 'openocd.exe' if os.name == 'nt' else 'openocd')
        if not os.path.exists(exe):
            raise Error('нет OpenOCD, поставить: pio pkg install -g -t platformio/tool-openocd')
        cmd = [exe, '-d1', '-s', os.path.join(root, 'openocd', 'scripts'), '-s', os.path.join(root, 'scripts'),
               '-c', f'gdb_port disabled; telnet_port disabled; tcl_port {port}',
               '-f', 'interface/stlink.cfg', '-c', 'set CPUTAPID 0', '-f', 'target/stm32f1x.cfg',
               '-c', f'adapter speed {speed}']
        if under_reset:
            cmd += ['-c', 'reset_config srst_only srst_nogate connect_assert_srst', '-c', 'init; reset halt']
        else:
            cmd += ['-c', 'init']
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL)

    def run(self, command):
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
        words = [int(x, 0) for x in self.run(f'read_memory {addr:#x} 32 {count}').split()]
        if len(words) != count:
            raise Error(f'прочитано {len(words)} слов вместо {count}')
        return words

    def write(self, addr, *values):
        self.run(f'write_memory {addr:#x} 32 {{{" ".join(map(str, values))}}}')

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


class Scope:
    def __init__(self, ocd):
        self.ocd = ocd
        self.box = self.find()
        self.set('cmd', 0)
        self.set('full', 0)

    def find(self):
        step = 1024
        ram = []
        for a in range(RAM, RAM + RAM_SIZE, step * 4):
            ram += self.ocd.read(a, step)
        for i in range(len(ram) - HEAD):
            if (ram[i], ram[i + 1]) == MAGIC:
                return RAM + i * 4
        raise Error('в памяти нет ящика: прошита не open-dsoPro или она старая')

    def set(self, field, *values):
        self.ocd.write(self.box + OFFSET[field], *values)

    def ticks(self):
        return self.ocd.read(self.box + OFFSET['ticks'], 1)[0]

    def wait(self, ms):
        start, need, seen, stuck = self.ticks(), ms * 120_000 / 4096, None, time.time()
        while True:
            now = self.ticks()
            if (now - start) & 0xFFFFFFFF >= need:
                return
            if now != seen:
                seen, stuck = now, time.time()
            elif time.time() - stuck > 10:
                raise Error('прошивка не отвечает: часы прибора стоят')
            time.sleep(min(0.05, ms / 4000))

    def key(self, name, times=1, long=False):
        for _ in range(times):
            ms = 750 if long else 80
            self.set('keyMask', 1 << KEYS.index(name), ms)      # keyMs идёт следом за keyMask
            self.wait(ms + 80)

    def ask(self, cmd, arg=0):
        """Куски ответа по одному: (kind, x, y, w, h, данные)."""
        self.set('full', 0)
        self.set('arg', arg)
        self.set('cmd', CMD[cmd])
        first = HEAD - FIELDS.index('full')
        last_time = time.time()
        while True:
            m = self.ocd.read(self.box + OFFSET['full'], first + DATA_WORDS)
            full, kind, x, y, w, h, size = m[:first]
            if not full:
                if time.time() - last_time > 15:
                    raise Error(f'прибор не ответил на {cmd}')
                time.sleep(0.002)
                continue
            data = struct.pack(f'<{DATA_WORDS}I', *m[first:])[:size]
            self.set('full', 0)
            last_time = time.time()
            yield kind, x, y, w, h, data
            if full == 2:
                return

    def info(self, board=False):
        text = b''.join(p[5] for p in self.ask('info', int(board))).decode()
        out = {}
        for line in text.splitlines():
            k, _, v = line.partition('=')
            out[k] = int(v) if re.fullmatch(r'-?\d+', v) else v
        return out

    def shot(self, path):
        screen, seen = [0] * (320 * 240), bytearray(320 * 240)
        for kind, x, y, w, h, data in self.ask('shot'):
            if kind == PIXELS:
                px = struct.unpack(f'<{w * h}H', data)
            elif kind == FILL:
                px = struct.unpack('<H', data) * (w * h)
            else:
                continue
            for r in range(h):
                at = (y + r) * 320 + x
                screen[at:at + w] = px[r * w:(r + 1) * w]
                seen[at:at + w] = b'\1' * w
        if not all(seen) or len(screen) != 320 * 240:
            raise Error('снимок пришёл не целиком')
        rows = b''.join(b'\0' + b''.join(
            bytes((p >> 11 << 3 | p >> 13, (p >> 5 & 63) << 2 | p >> 9 & 3, (p & 31) << 3 | p >> 2 & 7))
            for p in screen[r * 320:r * 320 + 320]) for r in range(240))
        chunk = lambda t, d: struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d))
        with open(path, 'wb') as f:
            f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>2I5B', 320, 240, 8, 2, 0, 0, 0)) +
                    chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))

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
        for _ in range(40):
            now = self.info()['tb_ns']
            if now == ns:
                return
            self.key('left' if now > ns else 'right')
            if self.info()['tb_ns'] == now:
                raise Error('развёртка не меняется: выйди из меню и курсоров')
        raise Error(f'нет развёртки {ns} нс')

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
    if ocd.read(0x4002201C, 1)[0] & 2:                       # FLASH_OBR, бит RDPRT
        raise Error('внутренняя flash защищена от чтения. Защиту не снимать: это сотрёт её целиком')
    words = []
    for a in range(0x08000000, 0x08040000, 4096):
        words += ocd.read(a, 1024)
    data = struct.pack(f'<{len(words)}I', *words)
    with open(path, 'wb') as f:
        f.write(data)
    print(f'{path}: {len(data)} байт, CRC32 {zlib.crc32(data):08x}')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('actions', nargs='+')
    p.add_argument('--port', type=int, help='подключиться к уже запущенному OpenOCD или симулятору')
    p.add_argument('--speed', type=int, default=1000, help='частота SWD, кГц')
    p.add_argument('--under-reset', action='store_true', help='подключаться под сбросом: сток отключает SWD')
    a = p.parse_args()
    ocd = scope = None
    try:
        for act in a.actions:
            name, _, value = act.partition('=')
            if name == 'csv' and value:
                Raw(value).csv(re.sub(r'\.gz$', '', value) + '.csv')
                continue
            ocd = ocd or OpenOcd(a.port or 6666, a.port is None, a.speed, a.under_reset)
            if name == 'dump' and value:
                dump(ocd, value)
                continue
            scope = scope or Scope(ocd)
            m = re.fullmatch(r'([a-z]+)(\+?)(?:\*(\d+))?', act)
            if act == 'info':
                for k, v in {**scope.info(True), **scope.info()}.items():
                    print(f'{k} = {v}')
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
