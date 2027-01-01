"""Проверяет tools/scope.py без платы: симулятор изображает отладчик с прибором."""
import gzip, os, socket, struct, subprocess, sys, tempfile, threading, time, types, zlib

SCOPE = os.path.abspath('tools/scope.py')
SIM = os.path.abspath('.pio/build/sim/program.exe')


def rgb(path):
    """Точки картинки: через Pillow, если он есть, иначе своим разбором."""
    try:
        from PIL import Image
        return Image.open(path).convert('RGB').tobytes()
    except ImportError:
        pass
    raw, at, idat, pal = open(path, 'rb').read(), 8, b'', None
    while at < len(raw):
        n = struct.unpack('>I', raw[at:at + 4])[0]
        body = raw[at + 8:at + 8 + n]
        assert struct.unpack('>I', raw[at + 8 + n:at + 12 + n])[0] == zlib.crc32(raw[at + 4:at + 8 + n]), 'сумма блока PNG'
        if raw[at + 4:at + 8] == b'IDAT':
            idat += body
        if raw[at + 4:at + 8] == b'PLTE':
            pal = [body[i:i + 3] for i in range(0, n, 3)]
        at += n + 12
    d = zlib.decompress(idat)
    w = 321 if pal else 961
    rows = [d[y * w + 1:y * w + w] for y in range(240)]
    return b''.join(b''.join(pal[c] for c in row) if pal else row for row in rows)


def session(port, signal, truth, *actions, cwd=None):
    sim = subprocess.Popen([SIM, '--signal', signal, '--remote', str(port), '--shot', truth])
    time.sleep(0.3)
    try:
        r = subprocess.run([sys.executable, SCOPE, '--port', str(port), *actions],
                           capture_output=True, text=True, encoding='utf-8', timeout=40, cwd=cwd)
        sim.wait(10)
        return r
    finally:
        if sim.poll() is None:
            sim.kill()


def launch(esp32, ocd_dir):
    """Команда, которой scope.py запускает OpenOCD. Сам OpenOCD не нужен."""
    sys.path.insert(0, os.path.dirname(SCOPE))
    import scope
    scope.ESP32_OCD, got = ocd_dir, []
    popen, subprocess.Popen = subprocess.Popen, lambda cmd, **_: got.append(cmd) or types.SimpleNamespace(stderr=[])
    try:
        scope.OpenOcd.start(scope.OpenOcd.__new__(scope.OpenOcd), 6666, 1000, True, esp32)
    except scope.Error as e:
        return str(e)
    finally:
        subprocess.Popen = popen
    return got[0]


with tempfile.TemporaryDirectory() as d:
    assert 'нет OpenOCD для ESP32' in launch('dap.local', d)
    os.makedirs(os.path.join(d, 'package', 'bin'))
    open(os.path.join(d, 'package', 'bin', 'openocd.exe' if os.name == 'nt' else 'openocd'), 'w').close()
    cmd = ' '.join(launch('192.168.1.7', d))
    assert 'interface/elaphurelink.cfg' in cmd and 'addr 192.168.1.7;' in cmd and 'stlink' not in cmd and 'connect_assert_srst' in cmd, cmd
    assert 'не IP-адрес' in launch('a; shutdown', d)

class FakeEsp32:
    """ESP32 с нашей прошивкой, за проводами которой симулятор. Команды и ответы по описанию в esp32/src/dap.hpp.
    faults: на каком по счёту чтении или запросе кусков прибор не ответит."""

    def __init__(self, sim_port, faults=(), name=b'open-dsoPro esp32 test\0'):
        import scope
        self.mem, self.name, self.faults, self.turn = scope.OpenOcd(sim_port, False, 0, False), name, set(faults), 0
        self.ready, self.commands = False, 0
        self.listener = socket.create_server(('127.0.0.1', 0))
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            try:
                s = self.listener.accept()[0]
            except OSError:
                return
            with s, s.makefile('rb') as f:
                if f.read(12) != b'\x8aelp\0\0\0\0\0\0\0\1':
                    continue
                s.sendall(b'\x8aelp' + bytes(5) + b'\1\0\0')
                while head := f.read(1):
                    self.commands += 1
                    if head == b'\0':
                        f.read(1)
                        s.sendall(bytes([0, len(self.name)]) + self.name)
                        continue
                    assert head == b'\x88' and f.read(1) == b'\1'
                    d = f.read(struct.unpack('>H', f.read(2))[0])
                    r = self.execute(d)
                    s.sendall(b'\x88\0' + struct.pack('>H', len(r)) + r)

    def broken(self):
        self.turn += 1
        if self.turn in self.faults:
            self.ready = False                               # после сбоя память недоступна, пока не подключатся заново
        return not self.ready

    def execute(self, d):
        code = d[0]
        if code == 0x02:
            return b'\x02\x01'
        if code in (0x04, 0x10, 0x11, 0x13):
            return bytes([code, 0])
        if code == 0x12:
            self.ready = True
            return b'\x12\0'
        if code == 0x05:
            at, out, done, tar = 3, b'', 0, None
            for done in range(1, d[2] + 1):
                request, at = d[at], at + 1
                if request & 2:
                    out += struct.pack('<I', 0xF0000000)
                    continue
                value, at = struct.unpack_from('<I', d, at)[0], at + 4
                if request == 0x05:
                    tar = value
                elif request == 0x0D:
                    if not self.ready:
                        return bytes([5, done - 1, 7]) + out
                    self.mem.write(tar, value)
                    assert (tar + 4) & 0x3FF or done == d[2] or d[at] == 0x05, 'адрес сам не переходит через 1 КБ'
                    tar += 4
            assert at == len(d)
            return bytes([5, done, 1]) + out
        addr, count = struct.unpack_from('<IH', d, 1)
        if code == 0x80:
            if self.broken():
                return b'\x80\x07\0\0'
            return struct.pack('<2BH', 0x80, 1, count) + struct.pack(f'<{count}I', *self.mem.read(addr, count))
        assert code == 0x81
        if self.broken():
            return b'\x81\0\x07\0'
        out, chunks, last, since = b'', 0, 0, time.time()
        while last != 2 and 4 + len(out) + count * 4 <= 8192 and time.time() - since < 0.1:
            flag, *words = self.mem.read(addr, 1 + count)
            if flag:
                out, chunks, last, since = out + struct.pack(f'<{count}I', *words), chunks + 1, flag, time.time()
                self.mem.write(addr, 0)
        return bytes([0x81, chunks, 1, last]) + out

    def close(self):
        self.listener.close()
        self.mem.close()


def direct(port, d):
    """Прямое подключение к ESP32: то же самое, что через OpenOCD, меньшим числом обменов, и сбои обмена не портят ответов."""
    import dap, scope
    truth = os.path.join(d, 'direct.png')
    sim = subprocess.Popen([SIM, '--signal', 'sine', '--remote', str(port), '--shot', truth])
    time.sleep(0.3)
    esp = ocd = None
    try:
        esp = FakeEsp32(port, faults=(4, 9, 15, 23))
        ocd = dap.Esp32('127.0.0.1', None, scope.Error, esp.port)
        s = scope.Scope(ocd)
        s.timebase(50_000)
        assert s.info()['tb_ns'] == 50_000
        assert s.reset() and s.info()['tb_ns'] == 1_000_000 and s.brief
        s.timebase(250)
        s.timebase(100_000)
        s.key('run')
        s.wait(300)
        i = s.info()
        assert i['tb_ns'] == 100_000 and not i['running'], i
        s.record(os.path.join(d, 'direct.csv'))
        assert ocd.retries, 'ни один сбой не сработал'
        before = esp.commands
        s.shot(os.path.join(d, 'shot.png'))
        assert esp.commands - before < 12, f'снимок за {esp.commands - before} команд'
        ocd.s.close()                                        # связь оборвалась: первая операция об этом скажет, следующая соединится заново
        try:
            s.set('arg', 0)
            raise AssertionError('обрыв не замечен')
        except scope.Error as e:
            assert str(e).startswith('отладчик:')
        assert s.info()['tb_ns'] == 100_000
        ocd.close()
        esp.name = b'wireless-esp8266-dap\0'
        try:
            ocd = dap.Esp32('127.0.0.1', None, scope.Error, esp.port)
            raise AssertionError('чужая прошивка принята за свою')
        except dap.Foreign:
            pass
    finally:
        if ocd:
            ocd.close()
        if esp:
            esp.close()
        try:
            sim.wait(10)
        finally:
            sim.kill()
    assert rgb(os.path.join(d, 'shot.png')) == rgb(truth), 'снимок напрямую отличается от экрана'


with tempfile.TemporaryDirectory() as d:
    direct(20000 + os.getpid() % 20000 + 6, d)

with tempfile.TemporaryDirectory() as d:
    f = lambda n: os.path.join(d, n)
    port = 20000 + os.getpid() % 20000
    r = session(port, 'sine', f('truth.png'), 'tb=50us', 'trig', 'wait300', 'run', 'info',
                f'record={f("a.csv")}', f'flash={f("spi.bin")}', f'shot={f("a.png")}')
    assert r.returncode == 0, r.stderr
    info = dict(x.split(' = ') for x in r.stdout.splitlines() if ' = ' in x)
    assert info['tb_ns'] == '50000' and info['mode'] == 'normal' and info['state'] == 'STOP', info
    assert rgb(f('a.png')) == rgb(f('truth.png')), 'снимок отличается от экрана'
    rows = [list(map(float, x.split(','))) for x in open(f('a.csv')).read().splitlines()[1:]]
    assert len(rows) == int(info['rec_points']) and 1.8 < max(v[2] for v in rows) < 2.3
    spi = open(f('spi.bin'), 'rb').read()
    assert len(spi) == 65536 and all(b == (i * 7 + (i >> 8)) & 255 for i, b in enumerate(spi))
    r = session(port + 1, 'dc', f('truth.png'), 'tb=10us', 'ok*2', 'up*30', 'trig*2', f'shot={f("w.png")}', 'info')
    assert r.returncode == 0 and 'state = WAIT' in r.stdout and 'watch = 100' in r.stdout, r.stdout + r.stderr
    r = session(port + 3, 'sine', f('truth.png'), 'tb=100ms', 'wait500', f'shot={f("s.png")}', 'info')
    assert r.returncode == 0 and 'scan_gaps = 0' in r.stdout, 'снимок испортил медленную запись: ' + r.stdout + r.stderr
    r = session(port + 4, 'slow', f('truth.png'), 'tb=2s', 'wait3000', f'shot={f("r.png")}', 'info')
    assert r.returncode == 0 and 'tb_ns = 2000000000' in r.stdout and 'state = ROLL' in r.stdout, r.stdout + r.stderr
    r = session(port + 2, 'sine', f('truth.png'), 'record=' + f('no.csv'))
    assert r.returncode != 0 and 'STOP' in r.stderr, 'запись на ходу должна быть отклонена'
    # Калибровка: на входе 1 В, а «мультиметр» показывает 0,98 В. Щуп X10 делит на 23.
    r = session(port + 7, 'dc', f('truth.png'), 'cal=4:0.98', 'cal=6:23', 'cal', 'info')
    assert r.returncode == 0 and 'menu = 0' in r.stdout and 'state = CAL' not in r.stdout, r.stdout + r.stderr
    last = [x for x in r.stdout.splitlines() if x.endswith('%')][-6:]
    step, probe = (float(x.split(': ')[1][:-1]) for x in (last[3], last[5]))
    assert abs(step + 2) < 1 and abs(probe - 2) < 1 and last[0].endswith('+0.0%'), r.stdout
    for n, (act, why) in enumerate((('cal=1:1', 'мало'), ('cal=5:1', 'обрезан'), ('zero', 'сигнал'), ('cal=7:1', 'нужно cal='))):
        r = session(port + 8 + n, 'dc', f('truth.png'), act)
        assert r.returncode != 0 and why in r.stderr, act + ': ' + r.stdout + r.stderr
    # Файлы: сохранить на приборе (долгое 1X/10X, затем Both), забрать, вернуть обратно, открыть.
    r = session(port + 5, 'sine', f('truth.png'), 'tb=200us', 'wait300', 'run', 'wait200', f'record={f("live.csv")}', f'shot={f("live.png")}',
                'probe+', 'down*2', 'ok', 'wait6000', 'files', 'get=1', 'info', 'put=dso1.gz', 'files', 'menu', 'down*4', 'ok*3', 'wait300',
                'info', f'record={f("back.csv")}', f'flash={f("after.bin")}', cwd=d)
    assert r.returncode == 0, r.stdout + r.stderr
    assert '1.png' in r.stdout and '1.gz' in r.stdout and '2.gz' in r.stdout and 'file = 2' in r.stdout, r.stdout
    live = open(f('live.csv')).read()
    assert len(live) > 100_000 and open(f('back.csv')).read() == live, 'запись изменилась по дороге'
    subprocess.run([sys.executable, SCOPE, 'csv=dso1.gz'], check=True, cwd=d, capture_output=True)
    assert open(f('dso1.csv')).read() == live, 'csv из файла отличается от record'
    assert gzip.open(f('dso1.gz')).read(5) == b'DSOR\1' and os.path.getsize(f('dso1.gz')) < 16_000
    # PNG с прибора читает посторонняя программа, и на нём то же, что было на экране.
    assert rgb(f('dso1.png')) == rgb(f('live.png')), 'снимок на приборе отличается от экрана'
    assert open(f('after.bin'), 'rb').read() == spi, 'тронуты чужие данные во флеш'
print('ok   scope.py')
